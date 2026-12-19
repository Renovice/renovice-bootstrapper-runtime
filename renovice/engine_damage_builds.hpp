#pragma once
// Per-build ENGINE_DAMAGE registration: addresses, field codecs and layout.
//
// Everything the native damage observer decodes is keyed to one exact
// executable here. There is no default entry and no fallback: an unregistered
// digest installs nothing, and a registered build whose codec cannot be found
// in the loaded image records null values with an exact reason.
//
// Evidence (2026-09-30, RESEARCH/ENGINE_DAMAGE_CODEC_2026-09-30):
//   tools/derive_engine_damage_layout.py disassembles each image read-only and
//   derives every value below from game code: the Lua GetHealth/GetShield/
//   GetOverguardAmount bindings (vtable slots), the accessors at those slots
//   (integer codec), DamageControl vtables holding the registered handler,
//   handler0 (control->target and packet->UpgradedValue offsets, damage
//   fractions) and the UpgradedValue evaluator handler0 calls (float codec,
//   flag and field offsets). RENOVICE_TOOLCHAIN/diagnostics/
//   verify_engine_damage_codec.ps1 re-checks the codec bytes per build.
//
// The parser in the research tool reads this file; keep one field per line.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace renovice::engine_damage {
// Codec variants across builds:
//   Xor:    rot{l|r}(stored, rotate) ^ (address >> {3|4}) ^ key
//   AddSub: rot{l|r}(stored, rotate) + (key - (address >> {3|4}))
enum class MixOp : std::uint8_t {
    Xor = 0,
    Add = 1,
    Sub = 2,
};

// Codec variants across builds:
//   Linear: (rot{l|r}(stored, R) <addr_op> (address >> S)) <key_op> key
//   Folded AddSub: rot{l|r}(stored, R) + (key - (address >> S)) == (rot{l|r}(stored, R) - (address >> S)) + key
enum class CodecKind : std::uint8_t {
    RolXorSar3 = 0,
    RorXorSar3 = 1,
    RorAddSubSar4 = 2,
    RolXorSar4 = 3,
    RorXorSar4 = 4,
    RolAddSubSar4 = 5,
    RolAddSubSar3 = 6,
    RorAddSubSar3 = 7,
    RolXor = 8,
    RorXor = 9,
    RolAddSub = 10,
    RorAddSub = 11,
    RolSubXor = 12,
    RorSubXor = 13,
    RolAddXor = 14,
    RorAddXor = 15,
    RolXorAdd = 16,
    RorXorAdd = 17,
    RolXorSub = 18,
    RorXorSub = 19,
    RolAddAdd = 20,
    RorAddAdd = 21,
    RolSubSub = 22,
    RorSubSub = 23,
    RolAddSubLinear = 24,
    RorAddSubLinear = 25,
};

inline constexpr bool codec_is_folded_addsub(CodecKind k) noexcept {
    return k == CodecKind::RorAddSubSar4 || k == CodecKind::RolAddSubSar4
        || k == CodecKind::RolAddSubSar3 || k == CodecKind::RorAddSubSar3
        || k == CodecKind::RolAddSub || k == CodecKind::RorAddSub;
}
inline constexpr bool codec_is_ror(CodecKind k) noexcept {
    return k == CodecKind::RorXorSar3 || k == CodecKind::RorAddSubSar4
        || k == CodecKind::RorXorSar4 || k == CodecKind::RorAddSubSar3
        || k == CodecKind::RorXor || k == CodecKind::RorAddSub
        || k == CodecKind::RorSubXor || k == CodecKind::RorAddXor
        || k == CodecKind::RorXorAdd || k == CodecKind::RorXorSub
        || k == CodecKind::RorAddAdd || k == CodecKind::RorSubSub
        || k == CodecKind::RorAddSubLinear;
}
inline constexpr MixOp codec_addr_op(CodecKind k) noexcept {
    switch (k) {
        case CodecKind::RorAddSubSar4:
        case CodecKind::RolAddSubSar4:
        case CodecKind::RolAddSubSar3:
        case CodecKind::RorAddSubSar3:
        case CodecKind::RolAddSub:
        case CodecKind::RorAddSub:
        case CodecKind::RolSubXor:
        case CodecKind::RorSubXor:
        case CodecKind::RolSubSub:
        case CodecKind::RorSubSub:
            return MixOp::Sub;
        case CodecKind::RolAddXor:
        case CodecKind::RorAddXor:
        case CodecKind::RolAddAdd:
        case CodecKind::RorAddAdd:
        case CodecKind::RolAddSubLinear:
        case CodecKind::RorAddSubLinear:
            return MixOp::Add;
        default:
            return MixOp::Xor;
    }
}
inline constexpr MixOp codec_key_op(CodecKind k) noexcept {
    switch (k) {
        case CodecKind::RorAddSubSar4:
        case CodecKind::RolAddSubSar4:
        case CodecKind::RolAddSubSar3:
        case CodecKind::RorAddSubSar3:
        case CodecKind::RolAddSub:
        case CodecKind::RorAddSub:
        case CodecKind::RolXorAdd:
        case CodecKind::RorXorAdd:
        case CodecKind::RolAddAdd:
        case CodecKind::RorAddAdd:
            return MixOp::Add;
        case CodecKind::RolXorSub:
        case CodecKind::RorXorSub:
        case CodecKind::RolSubSub:
        case CodecKind::RorSubSub:
        case CodecKind::RolAddSubLinear:
        case CodecKind::RorAddSubLinear:
            return MixOp::Sub;
        default:
            return MixOp::Xor;
    }
}
inline constexpr std::uint8_t codec_shift_default(CodecKind k) noexcept {
    return (k == CodecKind::RolXorSar3 || k == CodecKind::RorXorSar3
        || k == CodecKind::RolAddSubSar3 || k == CodecKind::RorAddSubSar3) ? 3 : 4;
}

struct FieldCodec {
    std::uint8_t rotate = 0;
    std::uint32_t key = 0;
    CodecKind kind = CodecKind::RolXorSar3;
    std::uint8_t addr_shift = 0; // 0 = infer from kind (3 for *Sar3, 4 otherwise); >0 = explicit sar shift
    constexpr bool operator==(const FieldCodec&) const = default;
};

inline constexpr std::uint8_t codec_shift(FieldCodec c) noexcept {
    return c.addr_shift != 0 ? c.addr_shift : codec_shift_default(c.kind);
}

struct Layout {
    std::uint32_t control_target = 0;          // DamageControl -> owning avatar pointer
    std::uint32_t target_health_slot = 0;      // avatar vtable: GetHealth accessor
    std::uint32_t control_shield_slot = 0;     // DamageControl vtable: GetShield accessor
    std::uint32_t control_overguard_slot = 0;  // DamageControl vtable: GetOverguardAmount accessor
    std::uint32_t packet_fractions = 0;        // 20 damage-type fractions (float)
    std::uint32_t packet_value = 0;            // embedded UpgradedValue (base amount)
    std::uint32_t value_encoded = 0;           // encoded base (float codec)
    std::uint32_t value_addition = 0;          // float added to the base
    std::uint32_t value_override = 0;          // float returned whole when the override flag is set
    std::uint32_t value_cached = 0;            // plain float base used when the cached flag is set
    std::uint32_t value_flags = 0;             // flag byte
    std::uint8_t value_override_flag = 0;
    std::uint8_t value_cached_flag = 0;
    std::uint32_t packet_source = 0;          // ee::Object** weak-ref holder (attacker avatar)
    std::uint32_t packet_source_object = 0;   // ee::Object** weak-ref holder (weapon/ability object)
    std::uint32_t packet_source_proc = 0;     // uint8_t sourceProcType (33 = direct hit in U45)
};

struct BuildRegistration {
    std::string_view label;
    std::array<std::string_view, 2> digests;   // Steam and sideloadified image (identical code); empty = none
    std::array<std::uintptr_t, 3> handler_rvas;
    std::uintptr_t value_evaluator_rva = 0;     // UpgradedValue evaluator called by handler0 on packet+value
    FieldCodec integer_codec;                   // health, shield, Overguard accessors
    FieldCodec float_codec;                     // UpgradedValue encoded base
    Layout layout;
};

inline constexpr std::array<BuildRegistration, 15> registered_builds{{
    {
        "43 2026.08.19.11.06",
        {"cca46d604a498cd95f0d28e3e8f3eee8833f5d362666a8e5c820c535f7c2af93", ""},
        {0x1ee140, 0xc60240, 0xa255b0},
        0x1876bb0,
        {19, 0xc55198a3},
        {30, 0x635bf253},
        {
            0x28,
            0x340,
            0x2b8,
            0x328,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.0.0 2026.09.24.13.29",
        {"45fa6ad0769cc8ca7fa7e0ffdee65c0c0932e11744146781ad18c45b16e4a81c",
         "87fc60ce65e015c6c8d4be5ac353538c37392efb6793dd17f0a17cf126d3fb5c"},
        {0xd2cb0, 0xa10cf0, 0x7088a0},
        0xb6f850,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.0.2 2026.09.28.13.06",
        {"00cf876132443b8e2bcb7450d05c89d0f8695ec51c5881976f784233dbc94374",
         "0124f0b93516e60ae362c59090809de24a42551143a6adf84963bd2120ab7d33"},
        {0x7267c0, 0xfb24b0, 0x1f5d80},
        0xaab090,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.x 2026.09.30.14.45",
        {"e546599b62d0574db955fc93a6434728625be72ca1a0731e475d1ffa350ccf05", ""},
        {0x78f260, 0x1620000, 0x129500},
        0x10b2ef0,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.x 2026.09.30.14.45",
        {"ab759d955ee56d08be6f27e2a4272914d64f216196ece8e994393f4a5c92db4d", ""},
        {0x78f260, 0x1620000, 0x129500},
        0x10b2ef0,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.x 2026.10.06.16.12",
        {"5802cf434999cdc563baab562e74999ebe55396d93f8f98d7d77c4b19e11cf77", ""},
        {0x8e7890, 0x855d20, 0xde7090},
        0x171e3b0,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.x 2026.10.08.13.05",
        {"5be8e18f2d1cc9a3c78365db2d6bde9ba073ef2020fbd562e9254433fb69e8c5", ""},
        {0x911b50, 0x5ff740, 0x2cab70},
        0x1543890,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.x 2026.10.22.13.12",
        {"eec0dbd7078cd6e1f2402fc953ec2741e87a6fb2658ec288be195aac75a1e76d", ""},
        {0xd40ee0, 0x524b60, 0x12cb3e0},
        0x123df60,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "44.x 2026.10.28.09.54",
        {"dae100202115919c89440c9ef320f691113ee8dcaf01205cbd180072c35aabdb", ""},
        {0xe06b00, 0x16549b0, 0x1507850},
        0x9fe470,
        {19, 0xac7e8740},
        {17, 0x8637d1b6},
        {
            0x28,
            0x350,
            0x2c8,
            0x338,
            0x00,
            0x60,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
        },
    },
    {
        "45.0.0 2026.12.08.23.26",
        {"c9a5cbfebff77f1aa14d286b8aed26426d45d4bcd3455c03632472e34ac4219c", ""},
        {0xc61a00, 0xa0c960, 0xa40160},
        0x53b600,
        {17, 0xd87ec5e0, CodecKind::RorAddSubSar4},
        {24, 0x8b5d1835, CodecKind::RorXorSar3},
        {
            0x28,
            0x350,
            0x2d0,
            0x340,
            0x00,
            0x70,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
            0x60,
            0x290,
            0x28c,
        },
    },
    {
        "45.0.2 2026.12.11.09.19",
        {"02aafc1912cc877cb1ffc4402337cae785874f2cf8f0fb5db84e73279046f160",
         "9f65d630e275315a6e3f4a91e94dcafac7d2e6ac24900816c6028b327d948976"},
        {0x13efd10, 0x1fd030, 0xb6ab40},
        0x1c47f0,
        {4, 0x7575ca76, CodecKind::RolXorSar4},
        {7, 0xfde354c5, CodecKind::RolAddSubSar4},
        {
            0x28,
            0x350,
            0x2d0,
            0x340,
            0x00,
            0x70,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
            0x60,
            0x290,
            0x28c,
        },
    },
    {
        "45.x 2026.12.15.13.05",
        {"c91f130144736d495be3ae4447baa383973d8247947197c63357aa57136dfed5", "81f2d076fed8d73b031f3513c9f2fd0c4fb48daf3c69959cccf73337bdb1a14f"},
        {0x394db0, 0xc25350, 0x91f9b0},
        0xf855e0,
        {2, 0x177c860f, CodecKind::RolXorSar3},
        {5, 0x179831c1, CodecKind::RorXorSub, 5},
        {
            0x28,
            0x350,
            0x2d0,
            0x340,
            0x00,
            0x70,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
            0x60,
            0x290,
            0x28c,
        },
    },
    {
        "45.x 2026.12.16.14.24",
        {"793a5433f75e80880eb5a86f656d8812b177fc127bd9a8547c663ed614a824ac", "ccf0f272646277c46c9741917f591823b3d33f557b9d3f053b5332bf2aa6c04d"},
        {0x1369fc0, 0x16bc0f0, 0xe9b7c0},
        0x15c7c20,
        {5, 0x6e7d551f, CodecKind::RolXor, 5},
        {16, 0x53349c5c, CodecKind::RorXorAdd, 5},
        {
            0x28,
            0x350,
            0x2d0,
            0x340,
            0x00,
            0x70,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
            0x60,
            0x290,
            0x28c,
        },
    },
    {
        "45.x 2026.12.17.14.04",
        {"325245591ba316e006ab37dc9bbd4134d40bc874a408ff1feacb07d4065b7fe9", "9683b645df02e17acd437e1942d868a733354e6a31565d3c900717fd1f2df1d2"},
        {0x9c1cc0, 0x1808910, 0x13c99d0},
        0x14a28c0,
        {2, 0x299a396a, CodecKind::RolXorSar4},
        {18, 0x921cbd24, CodecKind::RorAddSubSar4},
        {
            0x28,
            0x350,
            0x2d0,
            0x340,
            0x00,
            0x70,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
            0x60,
            0x290,
            0x28c,
        },
    },
    {
        "45.x 2026.12.18.12.51",
        {"889fb646affd885683ad1eb35e8661b9702c33d2063e3c0e6600d05ef6851135", "ac8967cb12a85d2cab0d610173d902fb0a627fca67c1c936350d0d01ed631735"},
        {0xc49c70, 0xe94890, 0x9ec560},
        0xa61a50,
        {10, 0xb3e791be, CodecKind::RolSubXor, 4},
        {3, 0xf41f056f, CodecKind::RorAddSub, 5},
        {
            0x28,
            0x350,
            0x2d0,
            0x340,
            0x00,
            0x70,
            0x0c,
            0x14,
            0x20,
            0x24,
            0x30,
            0x10,
            0x20,
            0x60,
            0x290,
            0x28c,
        },
    },
}};

inline const BuildRegistration* registration_for_digest(std::string_view digest) noexcept {
    if (digest.empty()) return nullptr;
    for (const auto& build : registered_builds)
        for (const auto& known : build.digests)
            if (!known.empty() && known == digest) return &build;
    return nullptr;
}

inline constexpr std::size_t damage_fraction_count = 20;

// Exact accessor instruction shapes (handles any rotate 1..31 and addr_shift 1..31,
// including 2-byte `d1 <op>` when rotate==1 and 3-byte `48 d1 <op>` when shift==1):
// - Xor (up to 24 bytes):
//   add rcx, imm32 ; mov eax,[rcx] ; rol/ror eax,R ; sar rcx,S ; xor eax,ecx ; xor eax,KEY ; ret
// - AddSub (up to 26 bytes):
//   lea rdx,[rcx+imm32] ; mov ecx,KEY ; mov eax,[rdx] ; sar rdx,S ; sub ecx,edx ; rol/ror eax,R ; add eax,ecx ; ret
// The imm32 (field offset) is bytes 3..6 in both shapes.
inline constexpr std::size_t integer_accessor_size_xor = 24;
inline constexpr std::size_t integer_accessor_size_addsub = 26;
inline constexpr std::size_t integer_accessor_size = integer_accessor_size_addsub;

inline constexpr std::size_t integer_accessor_size_for(FieldCodec codec) noexcept {
    const std::size_t base = codec_is_folded_addsub(codec.kind) ? integer_accessor_size_addsub : integer_accessor_size_xor;
    const std::size_t rot_adj = (codec.rotate == 1) ? 1 : 0;
    const std::size_t sh_adj = (codec_shift(codec) == 1) ? 1 : 0;
    return base - rot_adj - sh_adj;
}

inline constexpr std::array<std::uint8_t, integer_accessor_size> integer_accessor_bytes(
    FieldCodec codec, std::uint32_t field_offset) noexcept {
    std::array<std::uint8_t, integer_accessor_size> out{};
    for (auto& b : out) b = 0xcc;
    std::size_t n = 0;
    const auto push = [&](std::uint8_t v) { out[n++] = v; };
    const auto push32 = [&](std::uint32_t v) {
        push(static_cast<std::uint8_t>(v));
        push(static_cast<std::uint8_t>(v >> 8));
        push(static_cast<std::uint8_t>(v >> 16));
        push(static_cast<std::uint8_t>(v >> 24));
    };
    const std::uint8_t rot_op = codec_is_ror(codec.kind) ? 0xc8 : 0xc0;
    const std::uint8_t sh = codec_shift(codec);
    if (codec_is_folded_addsub(codec.kind)) {
        push(0x48); push(0x8d); push(0x91); push32(field_offset);
        push(0xb9); push32(codec.key);
        push(0x8b); push(0x02);
        if (sh == 1) { push(0x48); push(0xd1); push(0xfa); }
        else { push(0x48); push(0xc1); push(0xfa); push(sh); }
        push(0x2b); push(0xca);
        if (codec.rotate == 1) { push(0xd1); push(rot_op); }
        else { push(0xc1); push(rot_op); push(codec.rotate); }
        push(0x03); push(0xc1);
        push(0xc3);
    } else {
        const std::uint8_t addr_op = (codec_addr_op(codec.kind) == MixOp::Add) ? 0x03
            : (codec_addr_op(codec.kind) == MixOp::Sub) ? 0x2b : 0x33;
        const std::uint8_t key_op = (codec_key_op(codec.kind) == MixOp::Add) ? 0x05
            : (codec_key_op(codec.kind) == MixOp::Sub) ? 0x2d : 0x35;
        push(0x48); push(0x81); push(0xc1); push32(field_offset);
        push(0x8b); push(0x01);
        if (codec.rotate == 1) { push(0xd1); push(rot_op); }
        else { push(0xc1); push(rot_op); push(codec.rotate); }
        if (sh == 1) { push(0x48); push(0xd1); push(0xf9); }
        else { push(0x48); push(0xc1); push(0xf9); push(sh); }
        push(addr_op); push(0xc1);
        push(key_op); push32(codec.key);
        push(0xc3);
    }
    return out;
}

// Accessor match ignoring the field-offset immediate. Returns the offset on match.
inline bool match_integer_accessor(const std::uint8_t* code, FieldCodec codec,
    std::uint32_t& field_offset) noexcept {
    const auto expected = integer_accessor_bytes(codec, 0);
    const auto len = integer_accessor_size_for(codec);
    for (std::size_t i = 0; i < len; ++i) {
        if (i >= 3 && i < 7) continue;
        if (code[i] != expected[i]) return false;
    }
    field_offset = static_cast<std::uint32_t>(code[3]) | (static_cast<std::uint32_t>(code[4]) << 8)
        | (static_cast<std::uint32_t>(code[5]) << 16) | (static_cast<std::uint32_t>(code[6]) << 24);
    return true;
}

// Exact prefix of the UpgradedValue evaluator across all CodecKind, rotate (1..31), and addr_shift (1..31):
// - Xor (up to 74 bytes):
//   movzx r8d,byte[rcx+flags] ; mov rdx,rcx ; test r8b,OVR ; je +6 ; movss xmm0,[rcx+override] ; ret
//   movss xmm1,[rcx+0x1c] ; test r8b,CACHED ; je +0x0c ; movss xmm0,[rcx+cached] ; addss xmm0,[rcx+add]
//   jmp +disp ; lea rax,[rcx+enc] ; mov ecx,[rcx+enc] ; rol/ror ecx,R ; sar rax,S ; xor ecx,eax ; xor ecx,KEY
//   movd xmm0,ecx ; addss xmm0,[rdx+add]
// - AddSub (up to 77 bytes):
//   movzx r9d,byte[rcx+flags] ; mov r8,rcx ; test r9b,OVR ; je +6 ; movss xmm0,[rcx+override] ; ret
//   movss xmm1,[rcx+0x1c] ; test r9b,CACHED ; je +0x0c ; movss xmm0,[rcx+cached] ; addss xmm0,[rcx+add]
//   jmp +disp ; mov edx,[rcx+enc] ; add rcx,enc ; sar rcx,S ; mov eax,KEY ; sub eax,ecx ; rol/ror edx,R ; add edx,eax
//   movd xmm0,edx ; addss xmm0,[r8+add]
inline constexpr std::size_t value_evaluator_size_xor = 74;
inline constexpr std::size_t value_evaluator_size_addsub = 77;
inline constexpr std::size_t value_evaluator_size = value_evaluator_size_addsub;

struct EvaluatorBytes {
    std::array<std::uint8_t, 80> buf{};
    std::size_t len = 0;
    constexpr const std::uint8_t* data() const noexcept { return buf.data(); }
    constexpr std::size_t size() const noexcept { return len; }
};

inline constexpr EvaluatorBytes value_evaluator_bytes(FieldCodec codec, const Layout& l) noexcept {
    EvaluatorBytes out{};
    const auto b = [](std::uint32_t v) { return static_cast<std::uint8_t>(v); };
    const auto push = [&](std::uint8_t v) { out.buf[out.len++] = v; };
    const auto push32 = [&](std::uint32_t v) {
        push(b(v)); push(b(v >> 8)); push(b(v >> 16)); push(b(v >> 24));
    };
    const std::uint8_t sh = codec_shift(codec);
    if (codec_is_folded_addsub(codec.kind)) {
        const std::uint8_t rot_op = codec_is_ror(codec.kind) ? 0xca : 0xc2;
        const std::uint8_t prefix[] = {
            0x44, 0x0f, 0xb6, 0x49, b(l.value_flags), 0x4c, 0x8b, 0xc1,
            0x41, 0xf6, 0xc1, l.value_override_flag, 0x74, 0x06,
            0xf3, 0x0f, 0x10, 0x41, b(l.value_override), 0xc3,
            0xf3, 0x0f, 0x10, 0x49, 0x1c,
            0x41, 0xf6, 0xc1, l.value_cached_flag, 0x74, 0x0c,
            0xf3, 0x0f, 0x10, 0x41, b(l.value_cached),
            0xf3, 0x0f, 0x58, 0x41, b(l.value_addition),
            0xeb, 0x00, // placeholder for short jmp displacement
        };
        for (auto v : prefix) push(v);
        const std::size_t jmp_disp_idx = out.len - 1;
        const std::size_t body_start = out.len;
        push(0x8b); push(0x51); push(b(l.value_encoded));
        push(0x48); push(0x83); push(0xc1); push(b(l.value_encoded));
        if (sh == 1) { push(0x48); push(0xd1); push(0xf9); }
        else { push(0x48); push(0xc1); push(0xf9); push(sh); }
        push(0xb8); push32(codec.key);
        push(0x2b); push(0xc1);
        if (codec.rotate == 1) { push(0xd1); push(rot_op); }
        else { push(0xc1); push(rot_op); push(codec.rotate); }
        push(0x03); push(0xd0);
        push(0x66); push(0x0f); push(0x6e); push(0xc2);
        push(0xf3); push(0x41); push(0x0f); push(0x58); push(0x40); push(b(l.value_addition));
        out.buf[jmp_disp_idx] = static_cast<std::uint8_t>(out.len - body_start);
    } else {
        const std::uint8_t rot_op = codec_is_ror(codec.kind) ? 0xc9 : 0xc1;
        const std::uint8_t addr_op = (codec_addr_op(codec.kind) == MixOp::Add) ? 0x03
            : (codec_addr_op(codec.kind) == MixOp::Sub) ? 0x2b : 0x33;
        const std::uint8_t key_ext = (codec_key_op(codec.kind) == MixOp::Add) ? 0xc1
            : (codec_key_op(codec.kind) == MixOp::Sub) ? 0xe9 : 0xf1;
        const std::uint8_t prefix[] = {
            0x44, 0x0f, 0xb6, 0x41, b(l.value_flags), 0x48, 0x8b, 0xd1,
            0x41, 0xf6, 0xc0, l.value_override_flag, 0x74, 0x06,
            0xf3, 0x0f, 0x10, 0x41, b(l.value_override), 0xc3,
            0xf3, 0x0f, 0x10, 0x49, 0x1c,
            0x41, 0xf6, 0xc0, l.value_cached_flag, 0x74, 0x0c,
            0xf3, 0x0f, 0x10, 0x41, b(l.value_cached),
            0xf3, 0x0f, 0x58, 0x41, b(l.value_addition),
            0xeb, 0x00, // placeholder for short jmp displacement
        };
        for (auto v : prefix) push(v);
        const std::size_t jmp_disp_idx = out.len - 1;
        const std::size_t body_start = out.len;
        push(0x48); push(0x8d); push(0x41); push(b(l.value_encoded));
        push(0x8b); push(0x49); push(b(l.value_encoded));
        if (codec.rotate == 1) { push(0xd1); push(rot_op); }
        else { push(0xc1); push(rot_op); push(codec.rotate); }
        if (sh == 1) { push(0x48); push(0xd1); push(0xf8); }
        else { push(0x48); push(0xc1); push(0xf8); push(sh); }
        push(addr_op); push(0xc8);
        push(0x81); push(key_ext); push32(codec.key);
        push(0x66); push(0x0f); push(0x6e); push(0xc1);
        push(0xf3); push(0x0f); push(0x58); push(0x42); push(b(l.value_addition));
        out.buf[jmp_disp_idx] = static_cast<std::uint8_t>(out.len - body_start);
    }
    return out;
}

inline constexpr std::size_t value_evaluator_size_for(FieldCodec codec) noexcept {
    return value_evaluator_bytes(codec, Layout{}).size();
}

inline bool value_evaluator_matches(const std::uint8_t* code, FieldCodec codec, const Layout& layout) noexcept {
    const auto expected = value_evaluator_bytes(codec, layout);
    for (std::size_t i = 0; i < expected.size(); ++i)
        if (code[i] != expected.buf[i]) return false;
    return true;
}
// Number of exact integer accessors for `codec` in [image, image+size) (capped at `limit`).
inline std::size_t count_integer_accessors(const std::uint8_t* image, std::size_t size,
    FieldCodec codec, std::size_t limit = SIZE_MAX) noexcept {
    std::size_t count = 0;
    std::uint32_t ignored = 0;
    const auto len = integer_accessor_size_for(codec);
    const std::uint8_t b1 = codec_is_folded_addsub(codec.kind) ? 0x8d : 0x81;
    const std::uint8_t b2 = codec_is_folded_addsub(codec.kind) ? 0x91 : 0xc1;
    for (std::size_t i = 0; i + len <= size && count < limit; ++i)
        if (image[i] == 0x48 && image[i + 1] == b1 && image[i + 2] == b2
            && match_integer_accessor(image + i, codec, ignored)) ++count;
    return count;
}

// Install-time codec admission. nullptr = the image carries the registered
// codec; otherwise the exact reason the decoded fields must stay null.
struct CodecAdmission {
    const char* pool_reason = nullptr;   // health, shield, Overguard
    const char* raw_reason = nullptr;    // ObservedRaw (UpgradedValue base)
};
inline CodecAdmission admit_codec(const BuildRegistration& build, const std::uint8_t* image,
    std::size_t size) noexcept {
    CodecAdmission admission;
    if (count_integer_accessors(image, size, build.integer_codec, 1) == 0)
        admission.pool_reason = "integer-codec-not-present-in-image";
    const auto eval_len = value_evaluator_size_for(build.float_codec);
    if (build.value_evaluator_rva + eval_len > size
        || !value_evaluator_matches(image + build.value_evaluator_rva, build.float_codec, build.layout))
        admission.raw_reason = "value-evaluator-codec-mismatch";
    return admission;
}
}
