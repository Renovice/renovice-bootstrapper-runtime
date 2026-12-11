#include "../../renovice/content_overlay_core.hpp"
#include "../../renovice/content_packages_core.hpp"
#include "../../renovice/packages_merge_core.hpp"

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

	// 4. Merge chained child BEFORE parent + existing dir + empty body + explicit flags
	const std::vector<CustomTypeSpec> batch = { s_child, s_belt, s_fx, s_alias };
	std::vector<std::uint8_t> merged;
	expect(merge_custom_types_into_packages_bin(stock, batch, merged, rep, err),
		"merge 4 custom types succeeded");
	expect(rep.added_type_count == 4 && rep.added_dir_block_count == 3 && rep.added_text_count == 3,
		"merge report counts exact (4 types, 3 dir blocks, 3 texts)");

	PackagesBinLayout merged_layout;
	expect(parse_packages_bin_layout(merged, merged_layout, err),
		"merged Packages.bin re-parses cleanly with exact 0xF0BC0 layout");
	expect(merged_layout.dir_count == 5 && merged_layout.entity_count == 7
		&& merged_layout.stock_text_count == 5 && merged_layout.stock_bits_used == 12,
		"merged layout dir_count=5, entity_count=7, text_count=5, bits=12");

	// Verify inherited 3-byte flags propagated from /Lotus/Skins/BaseBelt -> ComfyBelt -> ComfyBeltPrime!
	const auto belt_flags = merged_layout.stock_type_flags_lower.at("/lotus/custom/belt/comfybelt");
	const auto prime_flags = merged_layout.stock_type_flags_lower.at("/lotus/custom/belt/comfybeltprime");
	const auto spark_flags = merged_layout.stock_type_flags_lower.at("/lotus/fx/customspark");
	const auto alias_flags = merged_layout.stock_type_flags_lower.at("/lotus/fx/custom/silentalias");
	expect(belt_flags == std::array<std::uint8_t, 3>{ 0x01, 0x02, 0x01 }, "ComfyBelt inherited BaseBelt flags");
	expect(prime_flags == std::array<std::uint8_t, 3>{ 0x01, 0x02, 0x01 }, "ComfyBeltPrime inherited chained flags");
	expect(spark_flags == std::array<std::uint8_t, 3>{ 0x09, 0x22, 0x02 }, "CustomSpark kept explicit flags");
	expect(alias_flags == std::array<std::uint8_t, 3>{ 0x09, 0x20, 0x02 }, "SilentAlias inherited BaseEmitter flags");

	// Verify exact NUL-terminated raw bytes in merged comZ tail!
	const std::span<const std::uint8_t> com_z(
		merged.data() + merged_layout.cz_off + 4, merged_layout.cz_len);
	const std::string expected_tail =
		std::string("Mesh=/Lotus/Custom/Belt/ComfyBelt_skel.fbx\nTint=1\n") + '\0'
		+ std::string("GoldTrim=1\n") + '\0'
		+ std::string("EmitRate=50\n") + '\0';
	expect(com_z.size() >= expected_tail.size()
		&& std::memcmp(com_z.data() + (com_z.size() - expected_tail.size()),
			expected_tail.data(), expected_tail.size()) == 0,
		"merged comZ tail holds exact NUL-terminated uncompressed texts in sorted order");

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

int main(int argc, char** argv)
{
	if (argc == 4 && std::strcmp(argv[1], "--merge-live-test") == 0)
	{
		return run_live_merge_cli(argv[2], argv[3]);
	}

	test_path_parsing();
	test_toc_patch_and_append_and_read();
	test_pluto_scripts_aliases();
	test_packages_merge_core();
	test_content_packages_core();

	if (failures != 0)
	{
		std::cerr << "CONTENT_OVERLAY_CORE FAIL failures=" << failures << std::endl;
		return 1;
	}
	std::cout << "CONTENT_OVERLAY_CORE PASS" << std::endl;
	return 0;
}
