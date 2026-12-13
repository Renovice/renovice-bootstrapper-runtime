#include "../../renovice/cache_manifest_merge_core.hpp"
#include "../../renovice/content_overlay_core.hpp"
#include "../../renovice/content_packages_core.hpp"
#include "../../renovice/packages_merge_core.hpp"
#include "../../renovice/products_manifest_merge_core.hpp"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
using namespace renovice::content_overlay;

int failures = 0;

void expect(bool condition, const char* label)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << label << std::endl;
		++failures;
	}
}

std::vector<std::uint8_t> make_synthetic_toc()
{
	std::vector<std::uint8_t> buf;
	TocHeader hdr{ kTocMagic, kTocVersion };
	buf.resize(sizeof(TocHeader));
	std::memcpy(buf.data(), &hdr, sizeof(TocHeader));

	auto push_entry = [&](const TocDiskEntry& e)
	{
		const std::size_t off = buf.size();
		buf.resize(off + sizeof(TocDiskEntry));
		std::memcpy(buf.data() + off, &e, sizeof(TocDiskEntry));
	};

	// Dir 1: /Lotus/
	{
		TocDiskEntry d{};
		d.cache_offset = -1;
		d.parent_dir = 0;
		std::memcpy(d.name, "Lotus", 6);
		push_entry(d);
	}
	// Dir 2: /Lotus/Characters/
	{
		TocDiskEntry d{};
		d.cache_offset = -1;
		d.parent_dir = 1;
		std::memcpy(d.name, "Characters", 11);
		push_entry(d);
	}
	// File 1: /Lotus/Characters/EmberBodyMat (stock offset 1024, comp 300, raw 512)
	{
		TocDiskEntry f{};
		f.cache_offset = 1024;
		f.timestamp = 0x01DA123456789ABCull;
		f.comp_len = 300;
		f.raw_len = 512;
		f.parent_dir = 2;
		std::memcpy(f.name, "EmberBodyMat", 13);
		push_entry(f);
	}
	// Deleted file: /Lotus/Characters/OldMat (timestamp == 0)
	{
		TocDiskEntry f{};
		f.cache_offset = 2048;
		f.timestamp = 0;
		f.comp_len = 128;
		f.raw_len = 128;
		f.parent_dir = 2;
		std::memcpy(f.name, "OldMat", 7);
		push_entry(f);
	}
	// Dir 3: /EE/
	{
		TocDiskEntry d{};
		d.cache_offset = -1;
		d.parent_dir = 0;
		std::memcpy(d.name, "EE", 3);
		push_entry(d);
	}
	// File 2: /EE/Shaders.hlsl
	{
		TocDiskEntry f{};
		f.cache_offset = 4096;
		f.timestamp = 0x01DA999999999999ull;
		f.comp_len = 640;
		f.raw_len = 1024;
		f.parent_dir = 3;
		std::memcpy(f.name, "Shaders.hlsl", 13);
		push_entry(f);
	}
	return buf;
}

// Re-parses a virtual TOC using the exact Evolution Engine CacheToc_ParseBuffer
// invariants (magic, v20, NUL names, parent_dir bounds, cache bounds, live uniqueness).
bool validate_toc_engine_invariants(
	std::span<const std::uint8_t> toc,
	std::uint64_t cache_size,
	std::unordered_map<std::string, TocDiskEntry>& live_out)
{
	live_out.clear();
	if (toc.size() < sizeof(TocHeader)) return false;
	TocHeader hdr{};
	std::memcpy(&hdr, toc.data(), sizeof(TocHeader));
	if (hdr.magic != kTocMagic || hdr.version != kTocVersion) return false;
	if (((toc.size() - sizeof(TocHeader)) % sizeof(TocDiskEntry)) != 0) return false;

	const std::size_t count = (toc.size() - sizeof(TocHeader)) / sizeof(TocDiskEntry);
	std::vector<std::string> dirs;
	dirs.emplace_back("/");
	std::set<std::string> live_unique;

	for (std::size_t i = 0; i != count; ++i)
	{
		TocDiskEntry e{};
		std::memcpy(&e, toc.data() + sizeof(TocHeader) + i * sizeof(TocDiskEntry), sizeof(TocDiskEntry));
		const void* nul = std::memchr(e.name, 0, kTocNameCapacity);
		if (nul == nullptr) return false;
		const std::string name(e.name, static_cast<std::size_t>(static_cast<const char*>(nul) - e.name));
		if (e.parent_dir < 0 || static_cast<std::size_t>(e.parent_dir) >= dirs.size()) return false;
		const std::string& parent = dirs[static_cast<std::size_t>(e.parent_dir)];

		if (e.cache_offset == -1)
		{
			std::string dir_full = parent + name + "/";
			if (dir_full.front() != '/' || dir_full.back() != '/'
				|| dir_full.find("//") != std::string::npos
				|| dir_full.find(':') != std::string::npos)
			{
				return false;
			}
			dirs.push_back(std::move(dir_full));
		}
		else
		{
			if (e.cache_offset < 0 || e.comp_len < 0) return false;
			const std::uint64_t end_off = static_cast<std::uint64_t>(e.cache_offset)
				+ static_cast<std::uint64_t>(static_cast<std::uint32_t>(e.comp_len));
			if (end_off > cache_size) return false;
			if (e.timestamp != 0)
			{
				const std::string full = parent + name;
				if (!live_unique.insert(full).second) return false; // duplicate live entry!
				live_out[full] = e;
			}
		}
	}
	return true;
}

void test_path_parsing()
{
	std::string arch;
	CacheFileKind kind = CacheFileKind::None;

	expect(parse_cache_windows_path(L"Cache.Windows\\H.Misc.toc", arch, kind)
		&& arch == "h.misc" && kind == CacheFileKind::Toc, "relative H.Misc.toc");
	expect(parse_cache_windows_path(
		L"\\\\?\\C:\\Program Files (x86)\\Steam\\steamapps\\common\\Warframe\\Cache.Windows\\B.ShaderPermutationDx12.cache",
		arch, kind) && arch == "b.shaderpermutationdx12" && kind == CacheFileKind::Cache,
		"extended-length B.ShaderPermutationDx12.cache");
	expect(parse_cache_windows_path(L"C:/Warframe/Cache.Windows/F.Texture.cache", arch, kind)
		&& arch == "f.texture" && kind == CacheFileKind::Cache, "forward-slash F.Texture.cache");
	expect(!parse_cache_windows_path(L"C:\\Warframe\\OpenWF\\Content\\H.Misc.toc", arch, kind),
		"reject non-Cache.Windows path");
	expect(!parse_cache_windows_path(L"Cache.Windows\\H.Misc.bin", arch, kind),
		"reject non-toc/cache extension");
	expect(!parse_cache_windows_path(L"Cache.Windows\\Sub\\H.Misc.toc", arch, kind),
		"reject nested subdirectory inside Cache.Windows");

	expect(is_openwf_cdn_bucket_name("0"), "CDN bucket 0 ignored");
	expect(is_openwf_cdn_bucket_name("7"), "CDN bucket 7 ignored");
	expect(is_openwf_cdn_bucket_name("8"), "CDN bucket 8 ignored");
	expect(is_openwf_cdn_bucket_name("9"), "CDN bucket 9 ignored");
	expect(is_openwf_cdn_bucket_name("A"), "CDN bucket A ignored");
	expect(is_openwf_cdn_bucket_name("0_en"), "CDN bucket 0_en ignored");
	expect(!is_openwf_cdn_bucket_name("H.Misc"), "H.Misc admitted");
	expect(!is_openwf_cdn_bucket_name("B.ShaderPermutationDx12"), "B.ShaderPermutationDx12 admitted");

	std::string canonical;
	expect(normalize_virtual_asset_path("Lotus\\Custom\\Belt\\ComfyBelt_skel.fbx", canonical)
		&& canonical == "/Lotus/Custom/Belt/ComfyBelt_skel.fbx", "normalize valid asset path");
	expect(!normalize_virtual_asset_path("Lotus/../Evil/x", canonical), "reject traversal");
	expect(!normalize_virtual_asset_path("C:/Lotus/x", canonical), "reject colon");
	expect(!normalize_virtual_asset_path("Lotus/" + std::string(64, 'a'), canonical),
		"reject >=64 char filename");
}

void test_toc_patch_and_append_and_read()
{
	const auto stock_toc = make_synthetic_toc();
	const std::uint64_t stock_cache_size = 70000ull; // intentionally non-aligned

	const std::vector<std::uint8_t> payload_replaced_mat(1234, 0xA5);
	const std::vector<std::uint8_t> payload_new_belt(5000, 0x5A);
	const std::vector<std::uint8_t> payload_new_shader(256, 0xCC);
	const std::vector<std::vector<std::uint8_t>> store = {
		payload_replaced_mat, // id 0
		payload_new_belt,     // id 1
		payload_new_shader,   // id 2
	};

	const std::vector<OverlayRequest> reqs = {
		// Duplicate target in Content (AddNew) should be overridden by ContentReplacements (ReplaceExisting)
		{ "Lotus/Characters/EmberBodyMat", OverlayMode::AddNew, 256u, 2u },
		{ "Lotus/Characters/EmberBodyMat", OverlayMode::ReplaceExisting, 1234u, 0u },
		// Typo in ContentReplacements must fail closed & be skipped
		{ "Lotus/Characters/NonExistentTypoMat", OverlayMode::ReplaceExisting, 256u, 2u },
		// Brand-new nested custom asset in OpenWF/Content
		{ "Lotus/Custom/Belt/ComfyBelt_skel.fbx", OverlayMode::AddNew, 5000u, 1u },
		// Brand-new custom shader under existing /EE/ dir
		{ "EE/CustomShader_p.hlsl", OverlayMode::AddNew, 256u, 2u },
	};

	const auto built = build_virtual_archive_image(stock_toc, stock_cache_size, reqs);
	expect(built.ok, "build_virtual_archive_image succeeded");
	expect(built.image.replaced_count == 1, "replaced_count == 1");
	expect(built.image.added_count == 2, "added_count == 2");
	expect(built.image.added_dir_count == 2, "added_dir_count == 2 (Custom + Belt; /Lotus and /EE reused)");
	expect(built.image.skipped_missing_replacements.size() == 1
		&& built.image.skipped_missing_replacements[0] == "/Lotus/Characters/NonExistentTypoMat",
		"typo in ContentReplacements skipped cleanly");
	expect(built.image.virtual_base_offset == 131072ull, "virtual base aligned up to 64 KiB");
	expect(built.image.virtual_cache_size > built.image.virtual_base_offset, "virtual cache size grew");

	std::unordered_map<std::string, TocDiskEntry> live;
	expect(validate_toc_engine_invariants(built.image.virtual_toc, built.image.virtual_cache_size, live),
		"patched virtual TOC passes all CacheToc_ParseBuffer invariants");

	// Replaced stock entry keeps original timestamp & name, redirects to uncompressed virtual span.
	expect(live.count("/Lotus/Characters/EmberBodyMat") == 1, "replaced EmberBodyMat present");
	const auto& ember = live.at("/Lotus/Characters/EmberBodyMat");
	expect(ember.timestamp == 0x01DA123456789ABCull, "replaced entry preserved stock timestamp");
	expect(ember.comp_len == 1234 && ember.raw_len == 1234, "replaced entry comp_len == raw_len == 1234");
	expect(static_cast<std::uint64_t>(ember.cache_offset) >= built.image.virtual_base_offset,
		"replaced entry points into virtual region");

	// Untouched stock entry remains at original stock offset.
	expect(live.count("/EE/Shaders.hlsl") == 1 && live.at("/EE/Shaders.hlsl").cache_offset == 4096,
		"untouched stock entry unchanged");

	// Brand-new custom entries are live & uncompressed.
	expect(live.count("/Lotus/Custom/Belt/ComfyBelt_skel.fbx") == 1, "new belt entry present");
	const auto& belt = live.at("/Lotus/Custom/Belt/ComfyBelt_skel.fbx");
	expect(belt.comp_len == 5000 && belt.raw_len == 5000 && belt.timestamp != 0,
		"new belt entry valid live uncompressed");
	expect(live.count("/EE/CustomShader_p.hlsl") == 1, "new shader entry present");

	// Verify virtual region read: exact match on belt payload + partial read + alignment zero gap + EOF clamp.
	auto fetch = [&](std::size_t id) -> std::span<const std::uint8_t>
	{
		return std::span<const std::uint8_t>(store[id].data(), store[id].size());
	};

	std::vector<std::uint8_t> read_buf(5000, 0xEE);
	const std::size_t got_belt = read_virtual_cache_region(
		built.image.spans, built.image.virtual_cache_size,
		static_cast<std::uint64_t>(belt.cache_offset), read_buf.data(), read_buf.size(), fetch);
	expect(got_belt == 5000 && read_buf == payload_new_belt, "full virtual span read exact");

	// Partial read across end of ember (1234 bytes) into 4 KiB zero padding.
	std::vector<std::uint8_t> gap_buf(100, 0xFF);
	const std::size_t got_gap = read_virtual_cache_region(
		built.image.spans, built.image.virtual_cache_size,
		static_cast<std::uint64_t>(ember.cache_offset) + 1200, gap_buf.data(), gap_buf.size(), fetch);
	expect(got_gap == 100, "partial span + padding read returned 100 bytes");
	bool gap_ok = true;
	for (std::size_t i = 0; i < 34; ++i) if (gap_buf[i] != 0xA5) gap_ok = false;
	for (std::size_t i = 34; i < 100; ++i) if (gap_buf[i] != 0x00) gap_ok = false;
	expect(gap_ok, "span tail bytes + alignment gap zeros exact");

	// EOF clamp test.
	std::vector<std::uint8_t> eof_buf(512, 0xEE);
	const std::size_t got_eof = read_virtual_cache_region(
		built.image.spans, built.image.virtual_cache_size,
		built.image.virtual_cache_size - 16, eof_buf.data(), eof_buf.size(), fetch);
	expect(got_eof == 16, "EOF read clamped to exact remaining 16 bytes");
}

void test_pluto_scripts_aliases()
{
	std::string alt;
	expect(swap_pluto_scripts_prefix("OpenWF/Scripts/Godmode.pluto", alt)
		&& alt == "OpenWF/PlutoScripts/Godmode.pluto", "Scripts -> PlutoScripts");
	expect(swap_pluto_scripts_prefix("OpenWF\\PlutoScripts\\samples\\Noclip.pluto", alt)
		&& alt == "OpenWF/Scripts/samples/Noclip.pluto", "PlutoScripts -> Scripts");
	expect(!swap_pluto_scripts_prefix("OpenWF/LuaScripts/Addons/x.lua_B", alt),
		"LuaScripts untouched by PlutoScripts alias");
	expect(strip_pluto_scripts_prefix("OpenWF/PlutoScripts/samples/Noclip.pluto") == "samples/Noclip.pluto",
		"strip PlutoScripts prefix");
	expect(strip_pluto_scripts_prefix("OpenWF/Scripts/Godmode.pluto") == "Godmode.pluto",
		"strip legacy Scripts prefix");
}

std::vector<std::uint8_t> make_synthetic_packages_bin()
{
	using namespace renovice::packages_merge;
	std::vector<std::uint8_t> buf;
	// 16-byte EE resource header
	for (int i = 0; i < 16; ++i) buf.push_back(static_cast<std::uint8_t>(0xA0 + i));
	append_u32_le(buf, kPackagesHeaderSize); // 20
	append_u32_le(buf, kPackagesVersion);    // 46
	append_u32_le(buf, kPackagesFlags);      // 1
	const std::uint32_t seed = 0x1FF98BAAu;
	append_u32_le(buf, seed);

	std::uint64_t lcg = static_cast<std::uint64_t>(seed) * kLcgMul + kLcgAdd;
	const std::size_t skip1 = static_cast<std::size_t>((lcg >> 32) & 0xFFu);
	for (std::size_t i = 0; i < skip1; ++i) buf.push_back(static_cast<std::uint8_t>((i * 7 + 3) & 0xFF));

	// Manifest: 1 entry
	append_u32_le(buf, 1u);
	const std::string m0 = "/EE/Types/Engine/Layer";
	append_u32_le(buf, static_cast<std::uint32_t>(m0.size()));
	buf.insert(buf.end(), m0.begin(), m0.end());
	buf.push_back(0x01);
	buf.push_back(0x00);

	// dir_count = 2
	append_u32_le(buf, 2u);

	lcg = lcg * kLcgMul + kLcgAdd;
	const std::size_t skip2 = static_cast<std::size_t>((lcg >> 32) & 0x3FFu);
	for (std::size_t i = 0; i < skip2; ++i) buf.push_back(static_cast<std::uint8_t>((i * 13 + 5) & 0xFF));

	// 3 stock entities:
	//  0: /Lotus/Fx/BaseEmitter      (hasText=1, isComp=0 -> bits 1, 0)
	//  1: /Lotus/Fx/NoTextFx         (hasText=0           -> bit  0)
	//  2: /Lotus/Skins/BaseBelt      (hasText=1, isComp=0 -> bits 1, 0)
	// Total bits = 5 -> 0b00001001 = 0x09 (with intentional non-zero spare high bits 0xE0 to test masking!)
	append_u32_le(buf, 1u);
	buf.push_back(static_cast<std::uint8_t>(0x09u | 0xE0u));

	lcg = lcg * kLcgMul + kLcgAdd;
	const std::size_t skip3 = static_cast<std::size_t>((lcg >> 32) & 0x3FFu);
	for (std::size_t i = 0; i < skip3; ++i) buf.push_back(static_cast<std::uint8_t>((i * 17 + 1) & 0xFF));

	// comSize: dict_size=8 + ULEB(t0) + ULEB(t2)
	const std::string t0 = "EmitRate=10\n";
	const std::string t2 = "Slot=Belt\n";
	std::vector<std::uint8_t> com_size;
	append_u32_le(com_size, 8u);
	append_uleb128(com_size, t0.size() + 1);
	append_uleb128(com_size, t2.size() + 1);
	append_u32_le(buf, static_cast<std::uint32_t>(com_size.size()));
	buf.insert(buf.end(), com_size.begin(), com_size.end());

	lcg = lcg * kLcgMul + kLcgAdd;
	const std::size_t skip4 = static_cast<std::size_t>((lcg >> 32) & 0x3FFu);
	for (std::size_t i = 0; i < skip4; ++i) buf.push_back(static_cast<std::uint8_t>((i * 29 + 9) & 0xFF));

	// comZ: 8-byte dummy dict (with ZSTD dict magic 0xEC30A437) + t0+'\0' + t2+'\0'
	std::vector<std::uint8_t> com_z = { 0x37, 0xA4, 0x30, 0xEC, 0x11, 0x22, 0x33, 0x44 };
	com_z.insert(com_z.end(), t0.begin(), t0.end());
	com_z.push_back(0u);
	com_z.insert(com_z.end(), t2.begin(), t2.end());
	com_z.push_back(0u);
	append_u32_le(buf, static_cast<std::uint32_t>(com_z.size()));
	buf.insert(buf.end(), com_z.begin(), com_z.end());

	// entity_count = 3
	append_u32_le(buf, 3u);

	const std::uint64_t lcg5 = lcg * kLcgTailMul - kLcgTailSub;
	const std::size_t skip5 = static_cast<std::size_t>((lcg5 >> 32) & 0x0Fu);
	for (std::size_t i = 0; i < skip5; ++i) buf.push_back(static_cast<std::uint8_t>((i * 31 + 2) & 0xFF));

	auto append_str = [&](const std::string& s)
	{
		append_u32_le(buf, static_cast<std::uint32_t>(s.size()));
		buf.insert(buf.end(), s.begin(), s.end());
	};

	// Dir 0: /Lotus/Fx/ (2 entities)
	append_str("/Lotus/Fx/");
	buf.push_back(0x01);
	append_u32_le(buf, 2u);
	append_str("BaseEmitter");
	buf.push_back(0x09); buf.push_back(0x20); buf.push_back(0x02);
	append_str("/EE/Types/Effects/Emitter");
	append_str("NoTextFx");
	buf.push_back(0x81); buf.push_back(0x00); buf.push_back(0x01);
	append_str("BaseEmitter");

	// Dir 1: /Lotus/Skins/ (1 entity)
	append_str("/Lotus/Skins/");
	buf.push_back(0x01);
	append_u32_le(buf, 1u);
	append_str("BaseBelt");
	buf.push_back(0x01); buf.push_back(0x02); buf.push_back(0x01);
	append_str("/EE/Types/Game/AvatarAttachment");

	return buf;
}

void test_packages_merge_core()
{
	using namespace renovice::packages_merge;

	// 1. Path normalization
	std::string tp;
	expect(normalize_custom_type_path("Lotus/Custom/Belt/ComfyBelt.type", tp)
		&& tp == "/Lotus/Custom/Belt/ComfyBelt", "normalize direct Lotus .type");
	expect(normalize_custom_type_path("H.Misc\\Lotus\\Fx\\Custom\\MySpark.TYPE", tp)
		&& tp == "/Lotus/Fx/Custom/MySpark", "normalize H.Misc-prefixed .type");
	expect(!normalize_custom_type_path("RootOnly.type", tp), "reject root-level .type without dir");
	expect(!normalize_custom_type_path("Lotus/Custom/Belt/Mesh.fbx", tp), "reject non-.type extension");
	expect(!normalize_custom_type_path("Lotus/../Evil/X.type", tp), "reject traversal in .type path");

	// 2. .type text parsing (with ---, without ---, BOM, CRLF, Flags, DirMarker, empty body)
	CustomTypeSpec s_belt, s_child, s_fx, s_alias, s_bad;
	std::string err;

	expect(parse_custom_type_file(
		"Lotus/Custom/Belt/ComfyBelt.type",
		"\xEF\xBB\xBF# Belt blueprint\r\n// second comment\r\nParent=/Lotus/Skins/BaseBelt\r\n---\r\nMesh=/Lotus/Custom/Belt/ComfyBelt_skel.fbx\r\nTint=1\r\n",
		s_belt, err), "parse ComfyBelt.type with BOM + CRLF + ---");
	expect(s_belt.full_path == "/Lotus/Custom/Belt/ComfyBelt"
		&& s_belt.dir_path == "/Lotus/Custom/Belt/"
		&& s_belt.name == "ComfyBelt"
		&& s_belt.parent_path == "/Lotus/Skins/BaseBelt"
		&& s_belt.own_text == "Mesh=/Lotus/Custom/Belt/ComfyBelt_skel.fbx\nTint=1\n"
		&& !s_belt.has_explicit_flags, "ComfyBelt parsed fields exact");

	expect(parse_custom_type_file(
		"/Lotus/Custom/Belt/ComfyBeltPrime",
		"ParentType=/Lotus/Custom/Belt/ComfyBelt\nGoldTrim=1\n",
		s_child, err), "parse chained child without --- separator");
	expect(s_child.own_text == "GoldTrim=1\n", "ComfyBeltPrime own_text exact");

	expect(parse_custom_type_file(
		"/Lotus/Fx/CustomSpark",
		"BaseType=/Lotus/Fx/BaseEmitter\nFlags=09 22 02\nDirMarker=01\nEmitRate=50",
		s_fx, err), "parse explicit Flags + existing stock dir");
	expect(s_fx.has_explicit_flags && s_fx.flags[0] == 0x09 && s_fx.flags[1] == 0x22 && s_fx.flags[2] == 0x02
		&& s_fx.own_text == "EmitRate=50\n", "CustomSpark flags and auto-newline exact");

	expect(parse_custom_type_file(
		"/Lotus/Fx/Custom/SilentAlias",
		"Parent=/Lotus/Fx/BaseEmitter\n---\n   \n",
		s_alias, err), "parse empty-body alias type");
	expect(s_alias.own_text.empty(), "SilentAlias has empty own_text (hasText=0)");

	expect(!parse_custom_type_file("/Lotus/Fx/Bad", "NoParentHere=1\n", s_bad, err),
		"reject .type missing Parent");
	expect(!parse_custom_type_file("/Lotus/Fx/BadNone", "Parent=NONE\nProp=1\n", s_bad, err),
		"reject Parent=NONE without explicit Flags");

	// 3. Synthetic Packages.bin parse + zero-type byte-identity
	const auto stock = make_synthetic_packages_bin();
	PackagesBinLayout stock_layout;
	expect(parse_packages_bin_layout(stock, stock_layout, err), "parse synthetic stock Packages.bin");
	expect(stock_layout.dir_count == 2 && stock_layout.entity_count == 3
		&& stock_layout.stock_bits_used == 5 && stock_layout.stock_text_count == 2,
		"synthetic stock layout counts exact");

	std::vector<std::uint8_t> same;
	MergeReport rep;
	expect(merge_custom_types_into_packages_bin(stock, {}, same, rep, err) && same == stock,
		"zero custom types produces byte-identical Packages.bin");

	// 4. Merge chained child BEFORE parent + existing dir (merged in-place!) + empty body + explicit flags
	const std::vector<CustomTypeSpec> batch = { s_child, s_belt, s_fx, s_alias };
	std::vector<std::uint8_t> merged;
	expect(merge_custom_types_into_packages_bin(stock, batch, merged, rep, err),
		"merge 4 custom types succeeded");
	expect(rep.added_type_count == 4 && rep.merged_existing_dir_count == 1
		&& rep.added_dir_block_count == 2 && rep.added_text_count == 3,
		"merge report counts exact (4 types, 1 existing dir merged in-place, 2 new dir blocks, 3 texts)");

	PackagesBinLayout merged_layout;
	expect(parse_packages_bin_layout(merged, merged_layout, err),
		"merged Packages.bin re-parses cleanly with exact 0xF0BC0 layout");
	expect(merged_layout.dir_count == 4 && merged_layout.entity_count == 7
		&& merged_layout.stock_text_count == 5 && merged_layout.stock_bits_used == 12,
		"merged layout dir_count=4 (no duplicate /Lotus/Fx/), entity_count=7, text_count=5, bits=12");

	// Verify concrete flag derivation:
	// - ComfyBelt has child ComfyBeltPrime -> 01 02 01 (HAS_CHILDREN bit preserved!)
	// - ComfyBeltPrime is a concrete leaf -> 01 00 01 (HAS_CHILDREN cleared!)
	// - CustomSpark kept explicit Flags=09 22 02
	// - SilentAlias leaf inherited BaseEmitter 09 20 02 -> 09 20 02
	const auto belt_flags = merged_layout.stock_type_flags_lower.at("/lotus/custom/belt/comfybelt");
	const auto prime_flags = merged_layout.stock_type_flags_lower.at("/lotus/custom/belt/comfybeltprime");
	const auto spark_flags = merged_layout.stock_type_flags_lower.at("/lotus/fx/customspark");
	const auto alias_flags = merged_layout.stock_type_flags_lower.at("/lotus/fx/custom/silentalias");
	expect(belt_flags == std::array<std::uint8_t, 3>{ 0x01, 0x02, 0x01 }, "ComfyBelt has custom child -> 01 02 01");
	expect(prime_flags == std::array<std::uint8_t, 3>{ 0x01, 0x00, 0x01 }, "ComfyBeltPrime concrete leaf -> 01 00 01");
	expect(spark_flags == std::array<std::uint8_t, 3>{ 0x09, 0x22, 0x02 }, "CustomSpark kept explicit flags");
	expect(alias_flags == std::array<std::uint8_t, 3>{ 0x09, 0x20, 0x02 }, "SilentAlias concrete leaf -> 09 20 02");

	// Verify exact NUL-terminated raw bytes in merged comZ:
	// - EmitRate=50\n\0 was inserted in-place inside /Lotus/Fx/ (right before stock /Lotus/Skins/)
	// - ComfyBelt + ComfyBeltPrime texts sit in sorted order at the comZ tail!
	const std::span<const std::uint8_t> com_z(
		merged.data() + merged_layout.cz_off + 4, merged_layout.cz_len);
	const std::string expected_tail =
		std::string("Mesh=/Lotus/Custom/Belt/ComfyBelt_skel.fbx\nTint=1\n") + '\0'
		+ std::string("GoldTrim=1\n") + '\0';
	expect(com_z.size() >= expected_tail.size()
		&& std::memcmp(com_z.data() + (com_z.size() - expected_tail.size()),
			expected_tail.data(), expected_tail.size()) == 0,
		"merged comZ tail holds exact NUL-terminated uncompressed texts for new dirs");
	const std::string com_z_str(reinterpret_cast<const char*>(com_z.data()), com_z.size());
	expect(com_z_str.find(std::string("EmitRate=50\n") + '\0') != std::string::npos,
		"in-place existing-dir text inserted cleanly inside comZ");

	// 5. Negative fail-closed cases
	CustomTypeSpec dup_stock = s_belt;
	dup_stock.full_path = "/Lotus/Fx/BaseEmitter";
	dup_stock.dir_path = "/Lotus/Fx/";
	dup_stock.name = "BaseEmitter";
	expect(!merge_custom_types_into_packages_bin(stock, std::span<const CustomTypeSpec>(&dup_stock, 1), merged, rep, err),
		"reject collision with existing stock type");

	CustomTypeSpec bad_parent = s_belt;
	bad_parent.parent_path = "/Lotus/Does/Not/Exist";
	expect(!merge_custom_types_into_packages_bin(stock, std::span<const CustomTypeSpec>(&bad_parent, 1), merged, rep, err),
		"reject unknown Parent type");

	CustomTypeSpec cyc_a = s_belt;
	cyc_a.full_path = "/Lotus/Custom/Cyc/A";
	cyc_a.dir_path = "/Lotus/Custom/Cyc/";
	cyc_a.name = "A";
	cyc_a.parent_path = "/Lotus/Custom/Cyc/B";
	CustomTypeSpec cyc_b = cyc_a;
	cyc_b.full_path = "/Lotus/Custom/Cyc/B";
	cyc_b.name = "B";
	cyc_b.parent_path = "/Lotus/Custom/Cyc/A";
	const std::vector<CustomTypeSpec> cyc = { cyc_a, cyc_b };
	expect(!merge_custom_types_into_packages_bin(stock, cyc, merged, rep, err),
		"reject cyclic Parent inheritance");

	// 6. TOC entry lookup + Oodle chunk framing helper
	const auto stock_toc = make_synthetic_toc();
	StockTocEntryInfo info;
	expect(find_live_stock_toc_entry(stock_toc, "/Lotus/Characters/EmberBodyMat", info, err)
		&& info.cache_offset == 1024 && info.comp_len == 300 && info.raw_len == 512,
		"find_live_stock_toc_entry finds stock file");
	expect(!find_live_stock_toc_entry(stock_toc, "/Lotus/Characters/OldMat", info, err),
		"find_live_stock_toc_entry ignores deleted timestamp==0 entry");

	// Test 0x80 chunked framing with two blocks (one stored raw csize==bdec, one mock-decompressed)
	std::vector<std::uint8_t> chunked;
	auto push_be32 = [&](std::uint32_t v)
	{
		chunked.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
		chunked.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
		chunked.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
		chunked.push_back(static_cast<std::uint8_t>(v & 0xFF));
	};
	// Chunk 1: csize=4, bdec=4 (stored uncompressed)
	push_be32(0x80000000u | (4u << 2));
	push_be32((4u << 5) | 0x01u);
	chunked.insert(chunked.end(), { 'A', 'B', 'C', 'D' });
	// Chunk 2: csize=2, bdec=4 (mock Oodle doubles each byte)
	push_be32(0x80000000u | (2u << 2));
	push_be32((4u << 5) | 0x01u);
	chunked.insert(chunked.end(), { 'X', 'Y' });

	std::vector<std::uint8_t> dec_out;
	expect(decompress_cache_blob(
		chunked, 8u, dec_out,
		[](const std::uint8_t* src, std::size_t src_len, std::uint8_t* dst, std::size_t dst_len) -> bool
		{
			if (src_len != 2 || dst_len != 4) return false;
			dst[0] = src[0]; dst[1] = src[0]; dst[2] = src[1]; dst[3] = src[1];
			return true;
		}, err), "decompress_cache_blob decodes 0x80 chunked stream");
	expect(dec_out == std::vector<std::uint8_t>({ 'A', 'B', 'C', 'D', 'X', 'X', 'Y', 'Y' }),
		"decompress_cache_blob output bytes exact");
}

void test_content_packages_core()
{
	using namespace renovice::content_packages;

	expect(is_valid_package_folder_name("ExcaliburHeirloom"), "valid package folder name");
	expect(is_valid_package_folder_name("Excalibur_Pack (v1.2)"), "valid package folder with spaces/parens");
	expect(!is_valid_package_folder_name(".hidden"), "reject dot-prefixed package folder");
	expect(!is_valid_package_folder_name("Bad:Name"), "reject colon in package folder");

	const char* excal_json = R"JSON(
{
  "schemaVersion": 1,
  "id": "excalibur-heirloom",
  "name": "Excalibur Heirloom",
  "author": "Bartek",
  "version": "1.0.0",
  "target": "Excalibur",
  "description": "Custom Excalibur Heirloom skin with independent helmet and hanging rope auxiliary.",
  "enabled": true,
  "parts": [
    {
      "id": "body-skin",
      "name": "Excalibur Heirloom Body",
      "category": "skin",
      "slot": "Skin",
      "enabled": true,
      "typePath": "/Lotus/Upgrades/Skins/Excalibur/ExcaliburHeirloomBody",
      "hasPhysics": false,
      "shader": "CharacterFillDeferred (PARALLAX_ENERGY)",
      "paths": [
        "types/Lotus/Upgrades/Skins/Excalibur/ExcaliburHeirloomBody.type",
        "assets/H.Misc/Lotus/Custom/Excal/Body_skel.fbx",
        "assets/H.Texture/Lotus/Custom/Excal/SharedTint_t.png"
      ]
    },
    {
      "id": "helmet",
      "name": "Excalibur Heirloom Helmet",
      "category": "helmet",
      "slot": "Helmet",
      "enabled": false,
      "typePath": "/Lotus/Upgrades/Skins/Excalibur/ExcaliburHeirloomHelmet",
      "hasPhysics": true,
      "clothAsset": "/Lotus/Custom/Excal/HelmetFlamesCloth",
      "paths": [
        "types/Lotus/Upgrades/Skins/Excalibur/ExcaliburHeirloomHelmet.type",
        "assets/H.Misc/Lotus/Custom/Excal/Helmet_skel.fbx",
        "assets/H.Texture/Lotus/Custom/Excal/SharedTint_t.png"
      ]
    },
    {
      "id": "hanging-ropes",
      "name": "Excalibur Heirloom Ropes",
      "category": "auxiliary",
      "slot": "Auxiliary",
      "enabled": true,
      "typePath": "/Lotus/Upgrades/Skins/Excalibur/ExcaliburHeirloomRopesAux",
      "hasPhysics": true,
      "clothAsset": "/Lotus/Custom/Excal/Ropes/RopesCloth",
      "paths": [
        "assets/H.AnimRetarget/Lotus/Custom/Excal/Ropes/"
      ]
    },
    {
      "id": "aura-vfx",
      "name": "Excalibur Aura VFX",
      "category": "vfx",
      "enabled": false,
      "typePath": "/Lotus/Fx/Custom/ExcaliburHeirloomAura"
    }
  ]
}
)JSON";

	ContentPackageManifest m;
	std::string err;
	expect(parse_content_package_manifest("ExcaliburHeirloom", excal_json, m, err),
		"parse full ExcaliburHeirloom content_package.json");
	expect(m.schema_version == 1 && m.name == "Excalibur Heirloom" && m.target == "Excalibur"
		&& m.enabled && m.parts.size() == 4, "manifest top-level fields exact");
	expect(m.parts[0].category == PartCategory::Skin && m.parts[0].enabled, "part 0 skin enabled");
	expect(m.parts[1].category == PartCategory::Helmet && !m.parts[1].enabled && m.parts[1].has_physics,
		"part 1 helmet disabled with physics flag");
	expect(m.parts[2].category == PartCategory::Auxiliary && m.parts[2].slot == "Auxiliary"
		&& m.parts[2].cloth_asset == "/Lotus/Custom/Excal/Ropes/RopesCloth",
		"part 2 auxiliary cloth metadata exact");
	expect(m.parts[3].category == PartCategory::Vfx && !m.parts[3].enabled, "part 3 vfx disabled");

	// Per-part enable/disable + shared asset resolution
	expect(is_package_member_enabled(m, "assets/H.Misc/Lotus/Custom/Excal/Body_skel.fbx"),
		"enabled body mesh allowed");
	expect(!is_package_member_enabled(m, "assets/H.Misc/Lotus/Custom/Excal/Helmet_skel.fbx"),
		"disabled helmet mesh excluded");
	expect(is_package_member_enabled(m, "assets/H.Texture/Lotus/Custom/Excal/SharedTint_t.png"),
		"shared texture used by enabled body stays enabled even when helmet is disabled");
	expect(is_package_member_enabled(m, "assets/H.AnimRetarget/Lotus/Custom/Excal/Ropes/RopesCloth"),
		"directory prefix rule matches auxiliary cloth asset");
	expect(!is_package_member_enabled(m, "types/Lotus/Fx/Custom/ExcaliburHeirloomAura.type",
			"/Lotus/Fx/Custom/ExcaliburHeirloomAura"),
		"disabled VFX part excluded via typePath match");
	expect(is_package_member_enabled(m, "assets/H.Texture/Lotus/Custom/Excal/UnlistedCommon_d.png"),
		"unclaimed package file loads by default when package enabled");

	// Whole-package disabled overrides all enabled parts
	m.enabled = false;
	expect(!is_package_member_enabled(m, "assets/H.Misc/Lotus/Custom/Excal/Body_skel.fbx"),
		"disabled package excludes all assets");

	// Negative fail-closed tests
	ContentPackageManifest bad;
	expect(!parse_content_package_manifest("BadVer", R"({"schemaVersion":2})", bad, err),
		"reject unsupported schemaVersion");
	expect(!parse_content_package_manifest("BadCat", R"({"parts":[{"id":"x","category":"banana"}]})", bad, err),
		"reject unknown part category");
	expect(!parse_content_package_manifest("BadPath", R"({"parts":[{"id":"x","paths":["../escape.bin"]}]})", bad, err),
		"reject path traversal in parts[].paths");
	expect(!parse_content_package_manifest("DupId", R"({"parts":[{"id":"a"},{"id":"A"}]})", bad, err),
		"reject duplicate part id (case-insensitive)");
	expect(!parse_content_package_manifest("Trailing", R"({"enabled":true} junk)", bad, err),
		"reject trailing garbage after root JSON");
}

int run_live_merge_cli(const char* in_path, const char* out_path)
{
	using namespace renovice::packages_merge;
	std::ifstream in(in_path, std::ios::binary);
	if (!in)
	{
		std::cerr << "FAIL: cannot open input Packages.bin: " << in_path << std::endl;
		return 1;
	}
	const std::vector<std::uint8_t> stock((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	std::vector<CustomTypeSpec> specs(4);
	std::string err;
	if (!parse_custom_type_file("Lotus/Upgrades/Skins/Custom/ComfyBelt.type",
			"Parent=/EE/Types/WinRes/WinRect\nSizeY=777\nMesh=/Lotus/Custom/Belt/ComfyBelt_skel.fbx\n", specs[0], err)
		|| !parse_custom_type_file("Lotus/Upgrades/Skins/Custom/ComfyBeltPrime.type",
			"Parent=/Lotus/Upgrades/Skins/Custom/ComfyBelt\nGoldTrim=1\n", specs[1], err)
		|| !parse_custom_type_file("Lotus/Fx/Custom/MyCustomEmitter.type",
			"Parent=/EE/Types/WinRes/WinRect\n---\nEmitRate=42\nColor={1,0.5,0}\n", specs[2], err)
		|| !parse_custom_type_file("Lotus/Fx/Custom/MyEmitterAlias.type",
			"Parent=/Lotus/Fx/Custom/MyCustomEmitter\n", specs[3], err))
	{
		std::cerr << "FAIL: parse custom specs: " << err << std::endl;
		return 1;
	}

	std::vector<std::uint8_t> merged;
	MergeReport rep;
	if (!merge_custom_types_into_packages_bin(stock, specs, merged, rep, err))
	{
		std::cerr << "FAIL: live merge: " << err << std::endl;
		return 1;
	}
	PackagesBinLayout verify_layout;
	if (!parse_packages_bin_layout(merged, verify_layout, err))
	{
		std::cerr << "FAIL: live merged re-parse: " << err << std::endl;
		return 1;
	}
	std::ofstream out(out_path, std::ios::binary);
	if (!out.write(reinterpret_cast<const char*>(merged.data()), static_cast<std::streamsize>(merged.size())))
	{
		std::cerr << "FAIL: writing merged Packages.bin: " << out_path << std::endl;
		return 1;
	}
	std::cout << "LIVE_MERGE PASS: stock_entities=" << rep.stock_entity_count
		<< " added_types=" << rep.added_type_count
		<< " added_dirs=" << rep.added_dir_block_count
		<< " added_texts=" << rep.added_text_count
		<< " bytes=" << stock.size() << "->" << merged.size() << std::endl;
	return 0;
}
} // namespace

void test_persistent_streaming_translation()
{
	const auto stock_toc = make_synthetic_toc();
	const std::uint64_t stock_cache_size = 70000ull; // non-aligned intentionally

	const std::vector<OverlayRequest> reqs = {
		{ "Lotus/Characters/EmberBodyMat", OverlayMode::ReplaceExisting, 1234u, 0u },
		{ "Lotus/Custom/Belt/ComfyBelt_skel.fbx", OverlayMode::AddNew, 5000u, 1u },
	};

	const auto built = build_virtual_archive_image(stock_toc, stock_cache_size, reqs);
	expect(built.ok, "stream test: build_virtual_archive_image succeeded");
	expect(built.image.stock_entry_count > 0 && built.image.stock_dir_count > 0,
		"stream test: stock_entry_count and stock_dir_count populated");

	DiskOverlayGeometry geom{};
	geom.stock_cache_size = built.image.stock_cache_size;
	geom.virtual_cache_size = built.image.virtual_cache_size;
	geom.stock_entry_count = built.image.stock_entry_count;
	geom.added_toc_entry_count = built.image.added_count + built.image.added_dir_count;
	geom.stock_dir_count = built.image.stock_dir_count;
	geom.added_dir_count = static_cast<std::int32_t>(built.image.added_dir_count);

	// Simulated on-disk stock .toc and .cache starting from pure stock.
	std::vector<std::uint8_t> disk_toc = stock_toc;
	std::vector<std::uint8_t> disk_cache(static_cast<std::size_t>(stock_cache_size), 0x11);

	auto apply_disk_write = [](std::vector<std::uint8_t>& file, std::uint64_t off, const std::uint8_t* data, std::size_t len)
	{
		if (off + len > file.size()) file.resize(static_cast<std::size_t>(off + len), 0);
		std::memcpy(file.data() + off, data, len);
	};

	// 1. Streamed stock payload written at virtual_cache_size -> lands on disk at stock_cache_size.
	const std::vector<std::uint8_t> streamed_payload(2048, 0x7E);
	DiskCacheSegment segs[2]{};
	std::size_t seg_count = 0;
	bool touches_mod = false;
	split_cache_write_for_disk(geom, geom.virtual_cache_size, streamed_payload.size(), segs, seg_count, touches_mod);
	expect(seg_count == 1 && !touches_mod && segs[0].disk_offset == stock_cache_size && segs[0].length == 2048,
		"stream test: streamed cache write shifts cleanly to stock_cache_size");
	apply_disk_write(disk_cache, segs[0].disk_offset, streamed_payload.data(), segs[0].length);

	// 2. Write targeting virtual mod gap [stock_cache_size, virtual_cache_size) must NOT touch disk.
	split_cache_write_for_disk(geom, geom.stock_cache_size + 16, 256, segs, seg_count, touches_mod);
	expect(seg_count == 0 && touches_mod, "stream test: write inside mod cache gap blocked from disk");

	// 3. Append a new streamed stock directory (virtual idx = S + M) + file inside it (virtual idx = S + M + 1).
	const std::size_t virt_new_dir_idx = geom.stock_entry_count + geom.added_toc_entry_count;
	const std::int32_t virt_new_dir_id = geom.stock_dir_count + geom.added_dir_count + 1;

	TocDiskEntry new_dir{};
	new_dir.cache_offset = -1;
	new_dir.timestamp = 0;
	new_dir.comp_len = 0;
	new_dir.raw_len = 0;
	new_dir.reserved = 0;
	new_dir.parent_dir = 0; // under "/"
	std::memcpy(new_dir.name, "StreamedStockDir", 17);

	std::uint64_t disk_off = 0;
	TocDiskEntry translated{};
	expect(translate_toc_record_for_disk(geom, virt_new_dir_idx, new_dir, disk_off, translated),
		"stream test: new streamed dir translates for disk");
	expect(disk_off == sizeof(TocHeader) + geom.stock_entry_count * sizeof(TocDiskEntry),
		"stream test: new streamed dir lands at exact stock TOC end");
	expect(translated.parent_dir == 0 && translated.cache_offset == -1,
		"stream test: new streamed dir fields intact");
	apply_disk_write(disk_toc, disk_off, reinterpret_cast<const std::uint8_t*>(&translated), sizeof(TocDiskEntry));

	TocDiskEntry new_file{};
	new_file.cache_offset = static_cast<std::int64_t>(geom.virtual_cache_size);
	new_file.timestamp = 0x01DB000011223344ull;
	new_file.comp_len = 2048;
	new_file.raw_len = 2048;
	new_file.reserved = 0;
	new_file.parent_dir = virt_new_dir_id; // points to newly appended streamed dir
	std::memcpy(new_file.name, "StreamedAsset.bin", 18);

	expect(translate_toc_record_for_disk(geom, virt_new_dir_idx + 1, new_file, disk_off, translated),
		"stream test: new streamed file translates for disk");
	expect(disk_off == sizeof(TocHeader) + (geom.stock_entry_count + 1) * sizeof(TocDiskEntry),
		"stream test: new streamed file lands right after streamed dir on disk");
	expect(translated.cache_offset == static_cast<std::int64_t>(stock_cache_size),
		"stream test: new streamed file cache_offset translated back to stock_cache_size");
	expect(translated.parent_dir == geom.stock_dir_count + 1,
		"stream test: new streamed file parent_dir shifted past mod dirs");
	apply_disk_write(disk_toc, disk_off, reinterpret_cast<const std::uint8_t*>(&translated), sizeof(TocDiskEntry));

	// 4. Reject writing into virtual mod TOC slot [S, S + M), or pointing to mod dir or mod cache!
	expect(!translate_toc_record_for_disk(geom, geom.stock_entry_count, new_file, disk_off, translated),
		"stream test: mod TOC slot write blocked from disk");
	TocDiskEntry bad_mod_ptr = new_file;
	bad_mod_ptr.cache_offset = static_cast<std::int64_t>(built.image.virtual_base_offset);
	bad_mod_ptr.parent_dir = 0;
	expect(!translate_toc_record_for_disk(geom, 0, bad_mod_ptr, disk_off, translated),
		"stream test: record pointing into mod cache blocked from disk");
	TocDiskEntry bad_mod_dir = new_file;
	bad_mod_dir.parent_dir = geom.stock_dir_count + 1; // mod dir ID!
	expect(!translate_toc_record_for_disk(geom, virt_new_dir_idx + 2, bad_mod_dir, disk_off, translated),
		"stream test: record referencing mod dir blocked from disk");

	// 5. Re-parse the resulting pure on-disk stock TOC + cache WITHOUT any mod overlay active!
	std::unordered_map<std::string, TocDiskEntry> disk_live;
	expect(validate_toc_engine_invariants(disk_toc, disk_cache.size(), disk_live),
		"stream test: persisted on-disk stock TOC passes all engine invariants with zero mods");
	expect(disk_live.count("/StreamedStockDir/StreamedAsset.bin") == 1,
		"stream test: streamed stock asset persisted permanently in vanilla TOC");
	expect(disk_live.count("/Lotus/Custom/Belt/ComfyBelt_skel.fbx") == 0,
		"stream test: zero mod assets leaked into vanilla TOC on disk");

	// 6. Verify OpenWF/ModCache disk slice mapping across stock gap, modcache payload, and streamed suffix.
	std::size_t dst_off = 0;
	std::uint64_t mod_file_off = 0;
	std::size_t mod_len = 0;
	expect(!compute_modcache_read_slice(
		built.image.virtual_base_offset, built.image.virtual_cache_size,
		0, built.image.virtual_base_offset, dst_off, mod_file_off, mod_len),
		"modcache slice: stock/alignment prefix does not hit .modcache");
	expect(compute_modcache_read_slice(
		built.image.virtual_base_offset, built.image.virtual_cache_size,
		built.image.virtual_base_offset - 64, built.image.virtual_base_offset + 512,
		dst_off, mod_file_off, mod_len)
		&& dst_off == 64 && mod_file_off == 0 && mod_len == 512,
		"modcache slice: straddling alignment gap -> exact file_off=0, dst_off=64, len=512");
	expect(compute_modcache_read_slice(
		built.image.virtual_base_offset, built.image.virtual_cache_size,
		built.image.virtual_cache_size - 128, built.image.virtual_cache_size + 256,
		dst_off, mod_file_off, mod_len)
		&& dst_off == 0
		&& mod_file_off == (built.image.virtual_cache_size - built.image.virtual_base_offset - 128)
		&& mod_len == 128,
		"modcache slice: straddling streamed suffix clamps cleanly at .modcache EOF");
	expect(!compute_modcache_read_slice(
		built.image.virtual_base_offset, built.image.virtual_cache_size,
		built.image.virtual_cache_size, built.image.virtual_cache_size + 4096,
		dst_off, mod_file_off, mod_len),
		"modcache slice: pure streamed suffix >= virtual_cache_size bypasses .modcache");
}

void test_products_manifest_merge_core()
{
	using namespace renovice::products_manifest_merge;
	using namespace renovice::packages_merge;

	// 1. Classification helper
	CustomTypeSpec s_store;
	s_store.full_path = "/Lotus/StoreItems/Upgrades/Skins/Excalibur/ExcaliburHeirloomSkin";
	s_store.parent_path = "/Lotus/Types/Game/StoreItemSpecializations/LotusSuitCustomizationStoreItem";
	expect(is_custom_store_item_type(s_store), "detect /Lotus/StoreItems/... as StoreItem");

	CustomTypeSpec s_nonstore;
	s_nonstore.full_path = "/Lotus/Upgrades/Skins/Excalibur/ExcaliburHeirloomSkin";
	s_nonstore.parent_path = "/Lotus/Types/Game/LotusWarframeCustomization";
	expect(!is_custom_store_item_type(s_nonstore), "do not classify customization asset itself as StoreItem");

	// 2. Build synthetic U45 ProductsManifest matching live H.AnimRetarget layout
	const std::string stock_text =
		"StoreItems={\n"
		"    /Lotus/StoreItems/Upgrades/Skins/Ember/EmberHeirloomSkin,\n"
		"    /Lotus/StoreItems/Upgrades/Skins/Excalibur/ExcaliburDeluxeSkin\n"
		"}\n"
		"FeaturedSlotItems={\n"
		"    {\n"
		"        StoreItem=/Lotus/StoreItems/Upgrades/Skins/Ember/EmberHeirloomSkin\n"
		"    }\n"
		"}\n"
		"GiftBonusManifest={\n"
		"}\n";
	const std::uint8_t footer[9] = { 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

	std::vector<std::uint8_t> stock_blob;
	for (std::uint8_t i = 0; i < 16; ++i) stock_blob.push_back(static_cast<std::uint8_t>(0xA0 + i));
	append_u32_le(stock_blob, 0u); // dep_count
	append_u32_le(stock_blob, static_cast<std::uint32_t>(stock_text.size()));
	stock_blob.insert(stock_blob.end(), stock_text.begin(), stock_text.end());
	stock_blob.insert(stock_blob.end(), footer, footer + sizeof(footer));

	// 3. Zero items -> byte-identical
	std::vector<std::uint8_t> out;
	ProductsManifestMergeReport rep;
	std::string err;
	expect(merge_store_items_into_products_manifest(stock_blob, {}, out, rep, err) && out == stock_blob,
		"ProductsManifest zero items -> byte-identical");

	// 4. Insert 2 new StoreItems + 1 duplicate (case-insensitive)
	const std::vector<std::string> items = {
		"/Lotus/StoreItems/Upgrades/Skins/Excalibur/ExcaliburHeirloomSkin",
		"/lotus/storeitems/upgrades/skins/ember/emberheirloomskin", // duplicate
		"/Lotus/StoreItems/Upgrades/Skins/Excalibur/ExcaliburHeirloomHelmet",
	};
	expect(merge_store_items_into_products_manifest(stock_blob, items, out, rep, err),
		"ProductsManifest merge succeeded");
	expect(rep.existing_item_count == 2 && rep.added_item_count == 2 && rep.skipped_duplicate_count == 1,
		"ProductsManifest merge report counts exact (existing=2, added=2, skipped_dup=1)");

	const std::uint32_t out_text_len = read_u32_le(out.data() + 20);
	expect(out_text_len == rep.new_text_len && kHeaderSize + out_text_len + sizeof(footer) == out.size(),
		"ProductsManifest updated text_len and total size exact");
	expect(std::memcmp(out.data() + kHeaderSize + out_text_len, footer, sizeof(footer)) == 0,
		"ProductsManifest 9-byte binary footer preserved verbatim");

	const std::string out_text(reinterpret_cast<const char*>(out.data() + kHeaderSize), out_text_len);
	const std::string expected_store_section =
		"StoreItems={\n"
		"    /Lotus/StoreItems/Upgrades/Skins/Ember/EmberHeirloomSkin,\n"
		"    /Lotus/StoreItems/Upgrades/Skins/Excalibur/ExcaliburDeluxeSkin,\n"
		"    /Lotus/StoreItems/Upgrades/Skins/Excalibur/ExcaliburHeirloomHelmet,\n"
		"    /Lotus/StoreItems/Upgrades/Skins/Excalibur/ExcaliburHeirloomSkin\n"
		"}\n"
		"FeaturedSlotItems={\n";
	expect(out_text.rfind(expected_store_section, 0) == 0,
		"ProductsManifest StoreItems block formatted cleanly with exact commas and sorted insertion");

	// 5. Negative fail-closed tests
	std::vector<std::uint8_t> bad_dep = stock_blob;
	bad_dep[16] = 1;
	expect(!merge_store_items_into_products_manifest(bad_dep, items, out, rep, err),
		"ProductsManifest rejects non-zero dep_count");

	const std::vector<std::string> bad_items = { "NotStartingWithSlash" };
	expect(!merge_store_items_into_products_manifest(stock_blob, bad_items, out, rep, err),
		"ProductsManifest rejects invalid StoreItem path");
}

void test_cache_manifest_merge_core()
{
	using namespace renovice::cache_manifest_merge;
	using namespace renovice::packages_merge;

	auto push_entry = [](std::vector<std::uint8_t>& buf, const std::string& path, std::uint8_t hbyte, std::uint32_t fs)
	{
		append_u32_le(buf, static_cast<std::uint32_t>(path.size()));
		buf.insert(buf.end(), path.begin(), path.end());
		for (int i = 0; i < 16; ++i) buf.push_back(hbyte);
		append_u32_le(buf, fs);
	};

	// Build 3-chunk synthetic U45 B.Cache.Windows.bin matching live structure
	std::vector<std::uint8_t> stock;
	for (std::uint8_t i = 0; i < 16; ++i) stock.push_back(static_cast<std::uint8_t>(0x30 + i));
	append_u32_le(stock, 0x0Eu); // U45 manifest version
	// Chunk 0 (2 meta entries)
	append_u32_le(stock, 2u);
	push_entry(stock, "/Dependancies.bin", 0x11, kFlagHasH | 100u);
	push_entry(stock, "/Packages.bin", 0x22, kFlagHasH | 200u);
	// Chunk 1 (2 regular assets)
	append_u32_le(stock, 2u);
	push_entry(stock, "/Lotus/Existing/Body_skel.fbx", 0x33, kFlagHasH | kFlagHasB | 1000u);
	push_entry(stock, "/Lotus/Existing/Mat", 0x44, kFlagHasH | 300u);
	// Chunk 2 (1 tail entry)
	append_u32_le(stock, 1u);
	push_entry(stock, "/Lotus/Tail/Icon.png", 0x55, kFlagHasH | kFlagHasF | 400u);

	// 1. Zero entries -> byte-identical
	std::vector<std::uint8_t> out;
	CacheManifestMergeReport rep;
	std::string err;
	expect(merge_entries_into_cache_manifest(stock, {}, out, rep, err) && out == stock,
		"CacheManifest zero entries -> byte-identical");

	// 2. Mix of 2 new entries + 1 Chunk 1 replacement + 1 Chunk 2 replacement (tests offset shift!)
	CustomManifestEntry add_mesh;
	add_mesh.virtual_path = "/Lotus/Custom/ExcalBody_skel.fbx";
	add_mesh.hash16.fill(0xAA);
	add_mesh.has_h = true; add_mesh.has_b = true; add_mesh.has_f = false; add_mesh.total_size = 970657;

	CustomManifestEntry add_tex;
	add_tex.virtual_path = "/Lotus/Custom/ExcalTint_t.png";
	add_tex.hash16.fill(0xBB);
	add_tex.has_h = true; add_tex.has_b = true; add_tex.has_f = true; add_tex.total_size = 5592729;

	CustomManifestEntry rep_c1;
	rep_c1.virtual_path = "/lotus/existing/mat"; // case-insensitive match!
	rep_c1.hash16.fill(0xCC);
	rep_c1.has_h = true; rep_c1.has_b = false; rep_c1.has_f = false; rep_c1.total_size = 777;

	CustomManifestEntry rep_c2;
	rep_c2.virtual_path = "/Lotus/Tail/Icon.png";
	rep_c2.hash16.fill(0xDD);
	rep_c2.has_h = true; rep_c2.has_b = false; rep_c2.has_f = true; rep_c2.total_size = 888;

	const std::vector<CustomManifestEntry> batch = { add_tex, rep_c2, add_mesh, rep_c1 };
	expect(merge_entries_into_cache_manifest(stock, batch, out, rep, err),
		"CacheManifest merge succeeded");
	expect(rep.stock_entry_count == 5 && rep.chunk_count == 3
		&& rep.added_entry_count == 2 && rep.updated_entry_count == 2,
		"CacheManifest merge report exact (stock=5, chunks=3, added=2, updated=2)");
	expect(std::memcmp(out.data(), stock.data(), kHeaderSize) == 0,
		"CacheManifest leading 20-byte header & stock hash preserved verbatim");

	// Re-parse merged manifest and verify every single chunk, entry, hash, and flags_size
	std::size_t p = kHeaderSize;
	std::vector<std::uint32_t> chunk_counts;
	std::unordered_map<std::string, std::pair<std::uint8_t, std::uint32_t>> parsed;
	while (p < out.size())
	{
		const std::uint32_t cnt = read_u32_le(out.data() + p); p += 4;
		chunk_counts.push_back(cnt);
		for (std::uint32_t i = 0; i < cnt; ++i)
		{
			const std::uint32_t plen = read_u32_le(out.data() + p); p += 4;
			const std::string path(reinterpret_cast<const char*>(out.data() + p), plen);
			const std::uint8_t h0 = out[p + plen];
			const std::uint32_t fs = read_u32_le(out.data() + p + plen + 16);
			parsed.emplace(path, std::make_pair(h0, fs));
			p += plen + 20;
		}
	}
	expect(p == out.size(), "merged CacheManifest parses with zero trailing bytes");
	expect(chunk_counts == std::vector<std::uint32_t>({ 2u, 4u, 1u }),
		"merged CacheManifest chunk counts == [2, 4, 1]");
	expect(parsed.at("/Lotus/Custom/ExcalBody_skel.fbx")
		== std::make_pair(std::uint8_t{ 0xAA }, (kFlagHasH | kFlagHasB | 970657u)),
		"new H+B mesh entry has exact 0x60xxxxxx flags and hash");
	expect(parsed.at("/Lotus/Custom/ExcalTint_t.png")
		== std::make_pair(std::uint8_t{ 0xBB }, (kFlagHasH | kFlagHasB | kFlagHasF | 5592729u)),
		"new H+B+F texture entry has exact 0xE0xxxxxx flags and hash");
	expect(parsed.at("/Lotus/Existing/Mat")
		== std::make_pair(std::uint8_t{ 0xCC }, (kFlagHasH | 777u)),
		"replaced Chunk 1 entry updated in-place");
	expect(parsed.at("/Lotus/Tail/Icon.png")
		== std::make_pair(std::uint8_t{ 0xDD }, (kFlagHasH | kFlagHasF | 888u)),
		"replaced Chunk 2 entry updated cleanly after Chunk 1 insertion shift");

	// 3. Negative fail-closed
	CustomManifestEntry bad;
	bad.virtual_path = "MissingLeadingSlash";
	expect(!merge_entries_into_cache_manifest(stock, std::span<const CustomManifestEntry>(&bad, 1), out, rep, err),
		"CacheManifest rejects invalid virtual path");
}

int main(int argc, char** argv)
{
	if (argc == 4 && std::strcmp(argv[1], "--merge-live-test") == 0)
	{
		return run_live_merge_cli(argv[2], argv[3]);
	}

	test_path_parsing();
	test_toc_patch_and_append_and_read();
	test_persistent_streaming_translation();
	test_pluto_scripts_aliases();
	test_packages_merge_core();
	test_products_manifest_merge_core();
	test_cache_manifest_merge_core();
	test_content_packages_core();

	if (failures != 0)
	{
		std::cerr << "CONTENT_OVERLAY_CORE FAIL failures=" << failures << std::endl;
		return 1;
	}
	std::cout << "CONTENT_OVERLAY_CORE PASS" << std::endl;
	return 0;
}
