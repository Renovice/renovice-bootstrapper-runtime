#pragma once
// Deterministic, fail-closed derivation of PauseTopMenuLayout directly from
// DE Luau `Lotus_Interface_TopMenu.lua_B` bytecode (U45 `0e 03` containers).
//
// Eliminates ESC-menu (`SCRIPTS` / `SCRIPT SETTINGS`) breakage on Warframe
// hotfixes whenever `Lotus_Interface_TopMenu.lua_B` changes its content key
// or shifts upvalue indices:
//   1. Parse string table and every prototype in the `0e 03` container with
//      strict bounds checks.
//   2. Walk the root prototype's `NEWCLOSURE` + `CAPTURE` sequences and find
//      `SETGLOBAL "Initialize"`.
//   3. Among Initialize's captured root locals, find the UNIQUE closure whose
//      constants contain both `"ResumeGameUpperCase"` and `"MenuOptions"`.
//   4. Inside that builder prototype, find the UNIQUE upvalue invoked as
//      `GETUPVAL fn, U_dispatch; GETGLOBAL fn+1, "mMenuOptions"; CALL fn, 2`.
//   5. Fail closed with an exact diagnostic reason on any missing or ambiguous
//      invariant.
#include "injection_core.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace renovice::injection
{
struct TopMenuLayoutDeriveResult
{
	bool ok = false;
	PauseTopMenuLayout layout{};
	std::string reason;
};

namespace detail::topmenu
{
inline constexpr std::array<std::uint8_t, 86> u43_to_u45 = {
	0x2a, 0x25, 0x10, 0x27, 0x00, 0x52, 0x3a, 0x24, 0x02, 0x46, 0x0e, 0x17, 0x15, 0x4b, 0x12, 0x41,
	0x2c, 0x4f, 0x59, 0x2b, 0x31, 0x0b, 0x47, 0x1d, 0x51, 0x20, 0x50, 0x0c, 0x32, 0x57, 0x1f, 0x01,
	0x4c, 0x38, 0x3f, 0x03, 0x3e, 0x2f, 0x4d, 0x0a, 0x2d, 0x4e, 0x07, 0x35, 0x40, 0x55, 0x13, 0x3d,
	0x43, 0x16, 0x18, 0x58, 0x21, 0x22, 0x44, 0x05, 0x1b, 0x0d, 0x1a, 0x3b, 0x36, 0x37, 0x04, 0x39,
	0x53, 0x14, 0x30, 0x49, 0x08, 0x0f, 0x1e, 0x34, 0x5a, 0x28, 0x48, 0x56, 0x11, 0x26, 0x33, 0x3c,
	0x42, 0x09, 0x4a, 0x06, 0x23, 0x2e,
};

inline constexpr std::uint8_t u45_to_u43(std::uint8_t op) noexcept
{
	if (op == 0x1c) return 0x52; // LOP_FASTPCALL -> NOP
	for (std::size_t i = 0; i < u43_to_u45.size(); ++i)
	{
		if (u43_to_u45[i] == op) return static_cast<std::uint8_t>(i);
	}
	return 0xFF;
}

inline constexpr bool canonical_has_aux(std::uint8_t op) noexcept
{
	switch (op)
	{
	case 0x02: case 0x03: case 0x0c: case 0x0f: case 0x15: case 0x17:
	case 0x1c: case 0x1e: case 0x20: case 0x21: case 0x23: case 0x26:
	case 0x27: case 0x2c: case 0x2d: case 0x33: case 0x34: case 0x36:
	case 0x37: case 0x3a: case 0x3d: case 0x3f: case 0x41: case 0x43:
	case 0x46: case 0x4a:
		return true;
	default:
		return false;
	}
}

inline bool read_u8(const unsigned char* b, std::size_t len, std::size_t& o, std::uint8_t& out) noexcept
{
	if (o >= len) return false;
	out = b[o++];
	return true;
}

inline bool read_u32_le(const unsigned char* b, std::size_t len, std::size_t& o, std::uint32_t& out) noexcept
{
	if (o + 4 > len) return false;
	std::memcpy(&out, b + o, 4);
	o += 4;
	return true;
}

inline bool read_varint(const unsigned char* b, std::size_t len, std::size_t& o, std::uint64_t& out) noexcept
{
	std::uint64_t r = 0;
	unsigned int shift = 0;
	for (;;)
	{
		std::uint8_t x = 0;
		if (!read_u8(b, len, o, x)) return false;
		r |= static_cast<std::uint64_t>(x & 0x7Fu) << shift;
		if ((x & 0x80u) == 0)
		{
			out = r;
			return true;
		}
		shift += 7;
		if (shift >= 64) return false;
	}
}

struct DecodedInsn
{
	std::uint8_t canon_op = 0;
	std::uint8_t a = 0;
	std::uint8_t b = 0;
	std::uint16_t bx = 0;
	std::uint32_t aux = 0;
};

struct DecodedProto
{
	std::uint8_t nups = 0;
	std::vector<DecodedInsn> insns;
	// Sparse map: const index -> string view into the bytecode string table (only tag-3 strings).
	std::vector<std::string_view> const_strings;
	std::vector<std::size_t> child_protos;
};

struct ClosureCaptureInfo
{
	std::size_t proto_idx = 0;
	std::vector<std::uint8_t> caps;
};
} // namespace detail::topmenu

inline TopMenuLayoutDeriveResult derive_pause_top_menu_layout(
	std::uint64_t top_menu_key,
	const unsigned char* bytes,
	std::size_t size
) noexcept
{
	TopMenuLayoutDeriveResult res{};
	if (top_menu_key == 0 || bytes == nullptr || size < 16)
	{
		res.reason = "empty-or-too-small";
		return res;
	}
	if (bytes[0] != 0x0e || bytes[1] != 0x03)
	{
		res.reason = "unsupported-container-version";
		return res;
	}

	try
	{
		using namespace detail::topmenu;
		std::size_t o = 2;
		std::uint64_t nstr = 0;
		if (!read_varint(bytes, size, o, nstr) || nstr > 200000)
		{
			res.reason = "invalid-string-count";
			return res;
		}
		std::vector<std::string_view> strings;
		strings.reserve(static_cast<std::size_t>(nstr));
		for (std::uint64_t s = 0; s < nstr; ++s)
		{
			std::uint64_t slen = 0;
			if (!read_varint(bytes, size, o, slen) || slen > size - o)
			{
				res.reason = "truncated-string-table";
				return res;
			}
			strings.emplace_back(reinterpret_cast<const char*>(bytes + o), static_cast<std::size_t>(slen));
			o += static_cast<std::size_t>(slen);
		}

		std::uint8_t flag = 0;
		if (!read_u8(bytes, size, o, flag))
		{
			res.reason = "truncated-header-flag";
			return res;
		}
		if (flag != 0)
		{
			for (;;)
			{
				std::uint64_t skip = 0;
				std::uint8_t nb = 0;
				if (!read_varint(bytes, size, o, skip) || !read_u8(bytes, size, o, nb))
				{
					res.reason = "truncated-userdata-table";
					return res;
				}
				if (nb == 0) break;
			}
		}

		std::uint64_t nps = 0;
		if (!read_varint(bytes, size, o, nps) || nps == 0 || nps > 10000)
		{
			res.reason = "invalid-proto-count";
			return res;
		}

		std::vector<DecodedProto> protos;
		protos.reserve(static_cast<std::size_t>(nps));
		for (std::uint64_t idx = 0; idx < nps; ++idx)
		{
			std::uint64_t plen = 0;
			if (!read_varint(bytes, size, o, plen) || plen < 6 || plen > size - o)
			{
				res.reason = "truncated-proto-body";
				return res;
			}
			const std::size_t proto_end = o + static_cast<std::size_t>(plen);
			DecodedProto dp{};
			dp.nups = bytes[o + 2];

			std::size_t p = o + 5;
			std::uint64_t slen = 0;
			if (!read_varint(bytes, proto_end, p, slen) || slen > proto_end - p)
			{
				res.reason = "truncated-proto-name";
				return res;
			}
			p += static_cast<std::size_t>(slen);

			std::uint64_t sizecode = 0;
			if (!read_varint(bytes, proto_end, p, sizecode) || sizecode > (proto_end - p) / 4)
			{
				res.reason = "truncated-proto-code";
				return res;
			}
			const std::size_t code_off = p;
			std::size_t pc = 0;
			while (pc < static_cast<std::size_t>(sizecode))
			{
				std::uint32_t word = 0;
				std::size_t word_off = code_off + pc * 4;
				if (!read_u32_le(bytes, proto_end, word_off, word))
				{
					res.reason = "truncated-instruction";
					return res;
				}
				const auto raw_op = static_cast<std::uint8_t>(word & 0xFFu);
				const auto canon_op = u45_to_u43(raw_op);
				const bool has_aux = canonical_has_aux(canon_op);
				std::uint32_t aux = 0;
				if (has_aux && pc + 1 < static_cast<std::size_t>(sizecode))
				{
					std::size_t aux_off = code_off + (pc + 1) * 4;
					if (!read_u32_le(bytes, proto_end, aux_off, aux))
					{
						res.reason = "truncated-aux-word";
						return res;
					}
				}
				DecodedInsn di{};
				di.canon_op = canon_op;
				di.a = static_cast<std::uint8_t>((word >> 8) & 0xFFu);
				di.b = static_cast<std::uint8_t>((word >> 16) & 0xFFu);
				di.bx = static_cast<std::uint16_t>((word >> 16) & 0xFFFFu);
				di.aux = aux;
				dp.insns.push_back(di);
				pc += has_aux ? 2u : 1u;
			}

			std::size_t co = code_off + static_cast<std::size_t>(sizecode) * 4;
			std::uint64_t sizek = 0;
			if (!read_varint(bytes, proto_end, co, sizek) || sizek > 100000)
			{
				res.reason = "invalid-const-count";
				return res;
			}
			dp.const_strings.resize(static_cast<std::size_t>(sizek));
			for (std::uint64_t k = 0; k < sizek; ++k)
			{
				std::uint8_t tag = 0;
				if (!read_u8(bytes, proto_end, co, tag))
				{
					res.reason = "truncated-const-tag";
					return res;
				}
				switch (tag)
				{
				case 0: break;
				case 1:
				case 4:
					if (co + 4 > proto_end) { res.reason = "truncated-const-u32"; return res; }
					co += 4;
					break;
				case 2:
					if (co + 8 > proto_end) { res.reason = "truncated-const-f64"; return res; }
					co += 8;
					break;
				case 3:
				{
					std::uint64_t sidx = 0;
					if (!read_varint(bytes, proto_end, co, sidx))
					{
						res.reason = "truncated-const-str";
						return res;
					}
					if (sidx >= 1 && sidx <= strings.size())
					{
						dp.const_strings[static_cast<std::size_t>(k)] = strings[static_cast<std::size_t>(sidx - 1)];
					}
					break;
				}
				case 5:
				{
					std::uint64_t cnt = 0;
					if (!read_varint(bytes, proto_end, co, cnt) || cnt > 100000)
					{
						res.reason = "invalid-table-tpl";
						return res;
					}
					for (std::uint64_t t = 0; t < cnt; ++t)
					{
						std::uint64_t skip = 0;
						if (!read_varint(bytes, proto_end, co, skip))
						{
							res.reason = "truncated-table-tpl";
							return res;
						}
					}
					break;
				}
				case 6:
				{
					std::uint64_t skip = 0;
					if (!read_varint(bytes, proto_end, co, skip))
					{
						res.reason = "truncated-const-closure";
						return res;
					}
					break;
				}
				case 7:
					if (co + 16 > proto_end) { res.reason = "truncated-const-vec4"; return res; }
					co += 16;
					break;
				case 8:
				{
					std::uint64_t cnt = 0;
					if (!read_varint(bytes, proto_end, co, cnt) || cnt > 100000)
					{
						res.reason = "invalid-tablek";
						return res;
					}
					for (std::uint64_t t = 0; t < cnt; ++t)
					{
						std::uint64_t skip = 0;
						if (!read_varint(bytes, proto_end, co, skip) || co + 4 > proto_end)
						{
							res.reason = "truncated-tablek";
							return res;
						}
						co += 4;
					}
					break;
				}
				case 9:
				{
					std::uint8_t sign = 0;
					std::uint64_t mag = 0;
					if (!read_u8(bytes, proto_end, co, sign) || !read_varint(bytes, proto_end, co, mag))
					{
						res.reason = "truncated-const-i64";
						return res;
					}
					break;
				}
				default:
					res.reason = "unknown-const-tag";
					return res;
				}
			}

			std::uint64_t sizep = 0;
			if (!read_varint(bytes, proto_end, co, sizep) || sizep > 10000)
			{
				res.reason = "invalid-child-proto-count";
				return res;
			}
			dp.child_protos.reserve(static_cast<std::size_t>(sizep));
			for (std::uint64_t cp = 0; cp < sizep; ++cp)
			{
				std::uint64_t cidx = 0;
				if (!read_varint(bytes, proto_end, co, cidx) || cidx >= nps)
				{
					res.reason = "invalid-child-proto-index";
					return res;
				}
				dp.child_protos.push_back(static_cast<std::size_t>(cidx));
			}

			protos.push_back(std::move(dp));
			o = proto_end;
		}

		// Step 2: walk root proto NEWCLOSURE + CAPTURE chains & find SETGLOBAL "Initialize"
		const auto& root = protos.back();
		std::unordered_map<std::uint8_t, ClosureCaptureInfo> reg_closure;
		bool found_init = false;
		ClosureCaptureInfo init_info{};

		std::size_t i = 0;
		while (i < root.insns.size())
		{
			const auto& ins = root.insns[i];
			if (ins.canon_op == 0x16) // NEWCLOSURE A, Bx
			{
				if (ins.bx >= root.child_protos.size())
				{
					res.reason = "root-newclosure-child-oob";
					return res;
				}
				const std::size_t child_idx = root.child_protos[ins.bx];
				const std::size_t nups = protos[child_idx].nups;
				if (i + nups >= root.insns.size())
				{
					res.reason = "root-newclosure-capture-truncated";
					return res;
				}
				ClosureCaptureInfo info{};
				info.proto_idx = child_idx;
				info.caps.reserve(nups);
				for (std::size_t k = 1; k <= nups; ++k)
				{
					const auto& cap = root.insns[i + k];
					if (cap.canon_op != 0x35) // CAPTURE
					{
						res.reason = "root-newclosure-expected-capture";
						return res;
					}
					info.caps.push_back(cap.b);
				}
				reg_closure[ins.a] = std::move(info);
				i += 1 + nups;
				continue;
			}
			if (ins.canon_op == 0x02) // SETGLOBAL A, aux=kidx
			{
				const std::size_t kidx = static_cast<std::size_t>(ins.aux & 0xFFFFu);
				if (kidx < root.const_strings.size() && root.const_strings[kidx] == "Initialize")
				{
					const auto it = reg_closure.find(ins.a);
					if (it != reg_closure.end())
					{
						init_info = it->second;
						found_init = true;
					}
				}
			}
			++i;
		}
		if (!found_init)
		{
			res.reason = "initialize-global-not-found";
			return res;
		}

		// Step 3: find UNIQUE builder closure captured by Initialize containing
		// both "ResumeGameUpperCase" and "MenuOptions".
		std::size_t builder_matches = 0;
		std::size_t init_builder_upval = 0;
		ClosureCaptureInfo builder_info{};
		for (std::size_t u = 0; u < init_info.caps.size(); ++u)
		{
			const auto it = reg_closure.find(init_info.caps[u]);
			if (it == reg_closure.end()) continue;
			const auto& p = protos[it->second.proto_idx];
			bool has_resume = false;
			bool has_menu_options = false;
			for (const auto sv : p.const_strings)
			{
				if (sv.find("ResumeGameUpperCase") != std::string_view::npos) has_resume = true;
				if (sv.find("MenuOptions") != std::string_view::npos) has_menu_options = true;
			}
			if (has_resume && has_menu_options)
			{
				++builder_matches;
				init_builder_upval = u;
				builder_info = it->second;
			}
		}
		if (builder_matches != 1)
		{
			res.reason = builder_matches == 0 ? "builder-closure-not-found" : "builder-closure-ambiguous";
			return res;
		}

		// Step 4: inside builder proto, find UNIQUE dispatch upvalue called as fn(mMenuOptions).
		const auto& bp = protos[builder_info.proto_idx];
		std::vector<std::size_t> dispatch_candidates;
		if (bp.insns.size() >= 3)
		{
			for (std::size_t k = 0; k + 2 < bp.insns.size(); ++k)
			{
				const auto& a = bp.insns[k];
				const auto& b_ins = bp.insns[k + 1];
				const auto& c = bp.insns[k + 2];
				if (a.canon_op == 0x13 && b_ins.canon_op == 0x17 && c.canon_op == 0x54)
				{
					if (b_ins.a == static_cast<std::uint8_t>(a.a + 1) && c.a == a.a && c.b == 2)
					{
						const std::size_t kidx = static_cast<std::size_t>(b_ins.aux & 0xFFFFu);
						if (kidx < bp.const_strings.size() && bp.const_strings[kidx] == "mMenuOptions")
						{
							dispatch_candidates.push_back(a.b);
						}
					}
				}
			}
		}
		std::sort(dispatch_candidates.begin(), dispatch_candidates.end());
		dispatch_candidates.erase(
			std::unique(dispatch_candidates.begin(), dispatch_candidates.end()),
			dispatch_candidates.end());
		if (dispatch_candidates.size() != 1)
		{
			res.reason = dispatch_candidates.empty() ? "dispatch-upval-not-found" : "dispatch-upval-ambiguous";
			return res;
		}
		const std::size_t builder_dispatch_upval = dispatch_candidates[0];
		if (init_builder_upval >= init_info.caps.size()
			|| builder_dispatch_upval >= builder_info.caps.size())
		{
			res.reason = "derived-upvalue-out-of-bounds";
			return res;
		}

		res.ok = true;
		res.layout.top_menu_key = top_menu_key;
		res.layout.initialize_upvalues = init_info.caps.size();
		res.layout.initialize_builder_upvalue = init_builder_upval;
		res.layout.builder_upvalues = builder_info.caps.size();
		res.layout.builder_dispatch_upvalue = builder_dispatch_upval;
		return res;
	}
	catch (...)
	{
		res.ok = false;
		res.reason = "exception";
		return res;
	}
}
} // namespace renovice::injection
