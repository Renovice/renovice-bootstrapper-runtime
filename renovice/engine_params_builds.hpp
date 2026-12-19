#pragma once
// Per-build ENGINE_PARAM_OVERRIDE registration (contract R16, 2026-10-01).
//
// Everything the native parameter-override hook relies on is keyed to one
// exact executable here. There is no default entry and no fallback: an
// unregistered digest installs nothing, and a registered build whose loaded
// image does not carry every byte below installs nothing either (the R10 Lua
// entry lane then keeps the values; nothing is withheld from it).
//
// Evidence (read-only, 44.0.2 `Warframe.x64.exe` 0124f0b9...):
//   work/research/engine-param-override-2026-10-01/tools/native_param_writer.py
//   (32 asserted checks, output outputs/native_param_writer.txt):
//   - push_value (RVA 0x191A010) is `void (lua_State* L, Instance* instance,
//     const ParamRecord* record, intptr_t index)`: rcx = L, rdx = instance,
//     r8 = record, r9 = index (-1 = the scalar value, >= 0 = array element).
//     It pushes exactly one value. Its only references in the image are the
//     two rel32 CALLs at 0x181CB8C (array element) and 0x181CBBA (scalar),
//     both inside apply_param (0x181CAE0, `env[hash(name)] = value`); no JMP,
//     LEA or absolute pointer reaches it. Neither call site reads RAX after
//     the call (void for its callers).
//   - The record's type byte is [record+4] (0..14 through the jump table at
//     0x191A3C8). Types 0 and 1 share one handler that pushes the float32 at
//     [record+0x10] (scalar) or [[record+0x30] + index*0x20] (array element)
//     through lua_pushnumber (0x1817420: float at L->top, tag 3, top += 16).
//     Every other type (bool, string, enum, vectors, objects, ...) is
//     untouched by the override.
//   - apply_param pushes the key with 0x5FE2E0 (dword = U44 name hash, tag 1)
//     immediately before the value; for an array it creates the table first
//     and rawsets each element after its push. So at push_value entry the key
//     is at top-1 (scalar) or top-2 (array; the table at top-1).
//   - Every apply_param caller (0xC6DE79, 0x1280FCA, 0x14ADFE1, 0x175C799)
//     pushed lua_getfenv(thread, -1) of the instance thread first:
//     [.., function, env, key, (table)]. getfenv of a function (tag 8) pushes
//     closure->env (+0x10) with tag 7 (0x17B3C16..0x17B3C57).
//   - The U44 name hash at 0x131C120 has seed 0x768e5ed0 (FNV-1a 32, not,
//     rol 17); the override recipe's hashes are re-checked with it.
// RENOVICE_TOOLCHAIN/engine_params/verify_engine_params.ps1 re-checks every
// byte range below against the installed executable (read-only) and unit-tests
// the rules in engine_params_core.hpp.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace renovice::engine_params {
// DE Luau and parameter-record layout the hook reads (byte offsets).
struct Layout {
    // lua_State
    std::uint32_t state_top = 0;        // L->top (the next free slot)
    std::uint32_t state_global = 0;     // L->global (VM identity)
    std::uint32_t state_stack = 0;      // L->stack (slot 0)
    // TValue
    std::uint32_t value_size = 0;
    std::uint32_t value_tag = 0;
    // Type tags of this build
    std::uint32_t tag_hash_key = 0;
    std::uint32_t tag_number = 0;
    std::uint32_t tag_table = 0;
    std::uint32_t tag_function = 0;
    // Closure / Proto
    std::uint32_t closure_is_c = 0;
    std::uint32_t closure_env = 0;
    std::uint32_t closure_proto = 0;
    std::uint8_t proto_gc_tag = 0;
    std::uint32_t proto_code = 0;
    std::uint32_t proto_instructions = 0;
    std::uint32_t proto_bytecode_id = 0;
    // Parameter record
    std::uint32_t record_type = 0;
    std::uint32_t record_array = 0;
    std::uint32_t record_scalar = 0;
    std::uint32_t record_elements = 0;
    std::uint32_t record_element_bytes = 0;
    std::uint32_t element_stride = 0;
    std::array<std::uint8_t, 2> number_types{};
};

// One exact byte range of the loaded image (lower-case hex).
struct ByteCheck {
    std::uintptr_t rva = 0;
    std::string_view hex;
    std::string_view reason;   // the exact refusal when it differs
};

struct BuildRegistration {
    std::string_view label;
    std::array<std::string_view, 2> digests;   // Steam and sideloadified image (identical code)
    std::uintptr_t push_value_rva = 0;         // the detour target
    std::uint32_t name_hash_seed = 0;
    Layout layout;
    std::array<ByteCheck, 8> checks;
};

inline constexpr std::array<BuildRegistration, 13> registered_builds{{
    {
        "44.0.2 2026.09.28.13.06",
        {"00cf876132443b8e2bcb7450d05c89d0f8695ec51c5881976f784233dbc94374",
         "0124f0b93516e60ae362c59090809de24a42551143a6adf84963bd2120ab7d33"},
        0x191a010,
        0x768e5ed0,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            12, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },
        {{
            {0x191a010,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x191a3c8, "53a0910153a09101", "push-value-number-types-not-shared"},
            {0x191a053,
             "4883fbff741948c1e305488bcf49035830f30f100be8b3d3efffe93e030000f3410f104810498d5810488bcfe89cd3efffe927030000",
             "push-value-number-handler-mismatch"},
            {0x1817420, "488b4108f30f1108c7400c030000004883410810c3", "lua-pushnumber-mismatch"},
            {0x5fe2e0, "488b41088910c7400c010000004883410810c3", "hash-key-push-mismatch"},
            {0x131c120,
             "b8d05e8e764885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x181cb3d,
             "e8def5afff8bd0488bcbe89417defe807e06007458488bcee8e63bf5fe4533c08bd0488bcb488be8e8a6468cff488bcbe86e89c8ff"
             "33ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe87fd40f00448d4701418bd7488bcbe84037b1fe48ffc7483bfd72"
             "d8eb1549c7c1ffffffff4c8bc6498bd6488bcbe851d40f00",
             "apply-param-key-then-value-contract-mismatch"},
            {0x17b3c10,
             "8b480c4c8b0283f908742583f90a741741c7400c0000000048830210488b5c24304883c4205fc3488b00488b4858eb07488b00488b48"
             "10488b5c243041c7400c0700000049890848",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "44.x 2026.09.30.14.45",
        {"e546599b62d0574db955fc93a6434728625be72ca1a0731e475d1ffa350ccf05", ""},
        0x1919c90,
        0x768e5ed0,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            12, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 44.0.2 2026.09.28.13.06 (2026.09.30.14.45 (native update tool 2026-10-04))
        {{
            {0x1919c90,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x191a048,
             "d39c9101d39c9101",
             "push-value-number-types-not-shared"},
            {0x1919cd3,
             "4883fbff741948c1e305488bcf49035830f30f100be8d3fab5ffe93e030000f3410f104810498d5810488bcfe8bcfab5ffe927030000",
             "push-value-number-handler-mismatch"},
            {0x14797c0,
             "488b4108f30f1108c7400c030000004883410810c3",
             "lua-pushnumber-mismatch"},
            {0x5177c0,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x4bc3a0,
             "b8d05e8e764885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x12e707d,
             "e81e531dff8bd0488bcbe8340723ff807e06007458488bcee83691cbff4533c08bd0488bcb488be8e886a561ff488bcbe87eba130033"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe8bf2b6300448d4701418bd7488bcbe8c0b1f7fe48ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe8912b6300",
             "apply-param-key-then-value-contract-mismatch"},
            {0x1437650,
             "8b480c4c8b0283f908742583f90a741741c7400c0000000048830210488b5c24304883c4205fc3488b00488b4858eb07488b00488b48"
             "10488b5c243041c7400c0700000049890848",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "44.x 2026.09.30.14.45",
        {"ab759d955ee56d08be6f27e2a4272914d64f216196ece8e994393f4a5c92db4d", ""},
        0x1919c90,
        0x768e5ed0,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            12, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 44.x 2026.09.30.14.45 (2026.09.30.14.45 (native update tool 2026-10-04))
        {{
            {0x1919c90,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x191a048,
             "d39c9101d39c9101",
             "push-value-number-types-not-shared"},
            {0x1919cd3,
             "4883fbff741948c1e305488bcf49035830f30f100be8d3fab5ffe93e030000f3410f104810498d5810488bcfe8bcfab5ffe927030000",
             "push-value-number-handler-mismatch"},
            {0x14797c0,
             "488b4108f30f1108c7400c030000004883410810c3",
             "lua-pushnumber-mismatch"},
            {0x5177c0,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x4bc3a0,
             "b8d05e8e764885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x12e707d,
             "e81e531dff8bd0488bcbe8340723ff807e06007458488bcee83691cbff4533c08bd0488bcb488be8e886a561ff488bcbe87eba130033"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe8bf2b6300448d4701418bd7488bcbe8c0b1f7fe48ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe8912b6300",
             "apply-param-key-then-value-contract-mismatch"},
            {0x1437650,
             "8b480c4c8b0283f908742583f90a741741c7400c0000000048830210488b5c24304883c4205fc3488b00488b4858eb07488b00488b48"
             "10488b5c243041c7400c0700000049890848",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "44.x 2026.10.06.16.12",
        {"5802cf434999cdc563baab562e74999ebe55396d93f8f98d7d77c4b19e11cf77", ""},
        0x1919cb0,
        0x768e5ed0,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            12, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 44.x 2026.09.30.14.45 (2026.10.06.16.12 (native update tool 2026-10-08))
        {{
            {0x1919cb0,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x191a068,
             "f39c9101f39c9101",
             "push-value-number-types-not-shared"},
            {0x1919cf3,
             "4883fbff741948c1e305488bcf49035830f30f100be8932cbffee93e030000f3410f104810498d5810488bcfe87c2cbffee927030000",
             "push-value-number-handler-mismatch"},
            {0x50c9a0,
             "488b4108f30f1108c7400c030000004883410810c3",
             "lua-pushnumber-mismatch"},
            {0xc99ce0,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0xd6b460,
             "b8d05e8e764885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x174354d,
             "e80e7f62ff8bd0488bcbe8846755ff807e06007458488bcee8f6910bff4533c08bd0488bcb488be8e856ea13ff488bcbe80e1b00ff33"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe80f671d00448d4701418bd7488bcbe8e0c723ff48ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe8e1661d00",
             "apply-param-key-then-value-contract-mismatch"},
            {0x11328d0,
             "8b480c4c8b0283f908742583f90a741741c7400c0000000048830210488b5c24304883c4205fc3488b00488b4858eb07488b00488b48"
             "10488b5c243041c7400c0700000049890848",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "44.x 2026.10.08.13.05",
        {"5be8e18f2d1cc9a3c78365db2d6bde9ba073ef2020fbd562e9254433fb69e8c5", ""},
        0x19199c0,
        0x768e5ed0,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            12, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 44.x 2026.10.06.16.12 (2026.10.08.13.05 (native update tool 2026-10-09))
        {{
            {0x19199c0,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x1919d78,
             "039a9101039a9101",
             "push-value-number-types-not-shared"},
            {0x1919a03,
             "4883fbff741948c1e305488bcf49035830f30f100be84371fcfee93e030000f3410f104810498d5810488bcfe82c71fcfee927030000",
             "push-value-number-handler-mismatch"},
            {0x8e0b60,
             "488b4108f30f1108c7400c030000004883410810c3",
             "lua-pushnumber-mismatch"},
            {0x11fe5a0,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x91dc90,
             "b8d05e8e764885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x11dbbbd,
             "e8ce2074ff8bd0488bcbe8d4290200807e06007458488bcee806aed9ff4533c08bd0488bcb488be8e80673aaff488bcbe80ed4690033"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe8afdd7300448d4701418bd7488bcbe860800c0048ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe881dd7300",
             "apply-param-key-then-value-contract-mismatch"},
            {0xceb220,
             "8b480c4c8b0283f908742583f90a741741c7400c0000000048830210488b5c24304883c4205fc3488b00488b4858eb07488b00488b48"
             "10488b5c243041c7400c0700000049890848",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "44.x 2026.10.28.09.54",
        {"dae100202115919c89440c9ef320f691113ee8dcaf01205cbd180072c35aabdb", ""},
        0x1919ba0,
        0x768e5ed0,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            12, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 44.x 2026.10.08.13.05 (2026.10.28.09.54 (native update tool 2026-11-19))
        {{
            {0x1919ba0,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x1919f58,
             "e39b9101e39b9101",
             "push-value-number-types-not-shared"},
            {0x1919be3,
             "4883fbff741948c1e305488bcf49035830f30f100be8d3e926ffe93e030000f3410f104810498d5810488bcfe8bce926ffe927030000",
             "push-value-number-handler-mismatch"},
            {0xb885d0,
             "488b4108f30f1108c7400c030000004883410810c3",
             "lua-pushnumber-mismatch"},
            {0xdbab70,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x1ae060,
             "b8d05e8e764885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x988bad,
             "e8ae5482ff8bd0488bcbe8b41f4300807e06007458488bcee8b6c66e004533c08bd0488bcb488be8e8f61091ff488bcbe82eb4760033"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe89f0ff900448d4701418bd7488bcbe8e01ea60048ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe8710ff900",
             "apply-param-key-then-value-contract-mismatch"},
            {0x1412210,
             "8b480c4c8b0283f908742583f90a741741c7400c0000000048830210488b5c24304883c4205fc3488b00488b4858eb07488b00488b48"
             "10488b5c243041c7400c0700000049890848",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "45.0.0 2026.12.08.23.26",
        {"c9a5cbfebff77f1aa14d286b8aed26426d45d4bcd3455c03632472e34ac4219c", ""},
        0x1930820,
        0xaed008b8,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            15, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: U45 (Proto GC tag 15, seed 0xaed008b8)
        {{
            {0x1930820,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x1930bd8,
             "6308930163089301",
             "push-value-number-types-not-shared"},
            {0x1930863,
             "4883fbff741948c1e305488bcf49035830f30f100be8b36dc7fee93e030000f3410f104810498d5810488bcfe89c6dc7fee927030000",
             "push-value-number-handler-mismatch"},
            {0x5a76bd,
             "488b07488b5c2448f30f11300f28742420c7400c03000000488307104883c4305fc3",
             "lua-pushnumber-mismatch"},
            {0xd0e370,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x136d240,
             "b8b808d0ae4885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x14f802d,
             "e80e52e7ff8bd0488bcbe8346381ff807e06007458488bcee866632a004533c08bd0488bcb488be8e806131cff488bcbe85ebe3bff33"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe89f874300448d4701418bd7488bcbe8a0a8070048ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe871874300",
             "apply-param-key-then-value-contract-mismatch"},
            {0xef5fb2,
             "8b480c498b1283f908741783f90a7409c7420c00000000eb1a488b00488b4858eb07488b00488b4810c7420c0700000048890a49830210",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "45.0.1 2026.12.09.13.55",
        {
            "8a0623402d2d4c2c6d363510ec295c80558cdb2b32e963f239c1af256f8fadcd",
            "62ee408fbf604e06d331e0bc54384b89a7c2dc41a047608c48dcf302c69a88eb",
        },
        0x192f340,
        0xaed008b8,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            15, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },
        {{
            {0x192f340,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x192f6f8,
             "83f3920183f39201",
             "push-value-number-types-not-shared"},
            {0x192f383,
             "4883fbff741948c1e305488bcf49035830f30f100be8d35fe7ffe93e030000f3410f104810498d5810488bcfe8bc5fe7ffe927030000",
             "push-value-number-handler-mismatch"},
            {0x17a53fd,
             "488b07488b5c2448f30f11300f28742420c7400c03000000488307104883c4305fc3",
             "lua-pushnumber-mismatch"},
            {0x10e0a00,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0xd000d0,
             "b8b808d0ae4885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x10a1a0d,
             "e8bee6c5ff8bd0488bcbe8e4ef0300807e06007458488bcee806fb66004533c08bd0488bcb488be8e8a6743fff488bcbe8be826c0033"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe8dfd88800448d4701418bd7488bcbe890d8a0ff48ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe8b1d88800",
             "apply-param-key-then-value-contract-mismatch"},
            {0xe5ba22,
             "8b480c498b1283f908741783f90a7409c7420c00000000eb1a488b00488b4858eb07488b00488b4810c7420c0700000048890a49830210",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "45.0.2 2026.12.11.09.19",
        {
            "02aafc1912cc877cb1ffc4402337cae785874f2cf8f0fb5db84e73279046f160",
            "9f65d630e275315a6e3f4a91e94dcafac7d2e6ac24900816c6028b327d948976",
        },
        0x192ebe0,
        0xaed008b8,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            15, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },
        {{
            {0x192ebe0,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x192ef98,
             "23ec920123ec9201",
             "push-value-number-types-not-shared"},
            {0x192ec23,
             "4883fbff741948c1e305488bcf49035830f30f100be883e4e6ffe93e030000f3410f104810498d5810488bcfe86ce4e6ffe927030000",
             "push-value-number-handler-mismatch"},
            {0x179d14d,
             "488b07488b5c2448f30f11300f28742420c7400c03000000488307104883c4305fc3",
             "lua-pushnumber-mismatch"},
            {0x359c30,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x1867fc0,
             "b8b808d0ae4885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x751bfd,
             "e8be6311018bd0488bcbe82480c0ff807e06007458488bcee8965aafff4533c08bd0488bcb488be8e8b662beff488bcbe83e280f0133"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe88fcf1d01448d4701418bd7488bcbe83099a6ff48ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe861cf1d01",
             "apply-param-key-then-value-contract-mismatch"},
            {0xfcd872,
             "8b480c498b1283f908741783f90a7409c7420c00000000eb1a488b00488b4858eb07488b00488b4810c7420c0700000048890a49830210",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "45.x 2026.12.15.13.05",
        {"c91f130144736d495be3ae4447baa383973d8247947197c63357aa57136dfed5", "81f2d076fed8d73b031f3513c9f2fd0c4fb48daf3c69959cccf73337bdb1a14f"},
        0x192dd20,
        0xaed008b8,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            15, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 45.0.2 2026.12.11.09.19
        {{
            {0x192dd20,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x192e0d8,
             "63dd920163dd9201",
             "push-value-number-types-not-shared"},
            {0x192dd63,
             "4883fbff741948c1e305488bcf49035830f30f100be853b94bffe93e030000f3410f104810498d5810488bcfe83cb94bffe927030000",
             "push-value-number-handler-mismatch"},
            {0xde975d,
             "488b07488b5c2448f30f11300f28742420c7400c03000000488307104883c4305fc3",
             "lua-pushnumber-mismatch"},
            {0xedd0b0,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x43c9f0,
             "b8b808d0ae4885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x12e1e8d,
             "e85eab15ff8bd0488bcbe814b2bfff807e06007458488bcee8469000004533c08bd0488bcb488be8e816aba4ff488bcbe82ef40eff33"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe83fbe6400448d4701418bd7488bcbe8f0baeafe48ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe811be6400",
             "apply-param-key-then-value-contract-mismatch"},
            {0x12f36a2,
             "8b480c498b1283f908741783f90a7409c7420c00000000eb1a488b00488b4858eb07488b00488b4810c7420c0700000048890a498302"
             "10",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "45.x 2026.12.16.14.24",
        {"793a5433f75e80880eb5a86f656d8812b177fc127bd9a8547c663ed614a824ac", "ccf0f272646277c46c9741917f591823b3d33f557b9d3f053b5332bf2aa6c04d"},
        0x192d8b0,
        0xaed008b8,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            15, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 45.x 2026.12.15.13.05
        {{
            {0x192d8b0,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x192dc68,
             "f3d89201f3d89201",
             "push-value-number-types-not-shared"},
            {0x192d8f3,
             "4883fbff741948c1e305488bcf49035830f30f100be893caacffe93e030000f3410f104810498d5810488bcfe87ccaacffe927030000",
             "push-value-number-handler-mismatch"},
            {0x13fa42d,
             "488b07488b5c2448f30f11300f28742420c7400c03000000488307104883c4305fc3",
             "lua-pushnumber-mismatch"},
            {0x14a7060,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x276030,
             "b8b808d0ae4885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x7dab6d,
             "e8beb4a9ff8bd0488bcbe8e4c4cc00807e06007458488bcee88669ea004533c08bd0488bcb488be8e80677daff488bcbe81ec3c00033"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe8ef2c1501448d4701418bd7488bcbe8002efeff48ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe8c12c1501",
             "apply-param-key-then-value-contract-mismatch"},
            {0xd5aaa2,
             "8b480c498b1283f908741783f90a7409c7420c00000000eb1a488b00488b4858eb07488b00488b4810c7420c0700000048890a498302"
             "10",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "45.x 2026.12.17.14.04",
        {"325245591ba316e006ab37dc9bbd4134d40bc874a408ff1feacb07d4065b7fe9", "9683b645df02e17acd437e1942d868a733354e6a31565d3c900717fd1f2df1d2"},
        0x192f810,
        0xaed008b8,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            15, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 45.x 2026.12.16.14.24
        {{
            {0x192f810,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x192fbc8,
             "53f8920153f89201",
             "push-value-number-types-not-shared"},
            {0x192f853,
             "4883fbff741948c1e305488bcf49035830f30f100be8134dc4ffe93e030000f3410f104810498d5810488bcfe8fc4cc4ffe927030000",
             "push-value-number-handler-mismatch"},
            {0x157460d,
             "488b07488b5c2448f30f11300f28742420c7400c03000000488307104883c4305fc3",
             "lua-pushnumber-mismatch"},
            {0x42a400,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0x97b160,
             "b8b808d0ae4885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x140ff2d,
             "e82eb256ff8bd0488bcbe8c4a401ff807e06007458488bcee8e6de2dff4533c08bd0488bcb488be8e8e689d7ff488bcbe8ae3485ff33"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe88ff85100448d4701418bd7488bcbe860673e0048ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe861f85100",
             "apply-param-key-then-value-contract-mismatch"},
            {0x144ded2,
             "8b480c498b1283f908741783f90a7409c7420c00000000eb1a488b00488b4858eb07488b00488b4810c7420c0700000048890a498302"
             "10",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
    {
        "45.x 2026.12.18.12.51",
        {"889fb646affd885683ad1eb35e8661b9702c33d2063e3c0e6600d05ef6851135", "ac8967cb12a85d2cab0d610173d902fb0a627fca67c1c936350d0d01ed631735"},
        0x192f360,
        0xaed008b8,
        {
            0x08, 0x18, 0x30,
            0x10, 0x0c,
            1, 3, 7, 8,
            0x03, 0x10, 0x18,
            15, 0x10, 0x88, 0xa8,
            0x04, 0x06, 0x10, 0x30, 0x38, 0x20,
            {0, 1},
        },  // DE Luau / parameter-record layout: carried over from 45.x 2026.12.17.14.04
        {{
            {0x192f360,
             "48895c240848896c24104889742418574883ec30410fb64004498bd9498bf0488bea488bf983f80e0f87c3020000",
             "push-value-prologue-or-type-dispatch-mismatch"},
            {0x192f718,
             "a3f39201a3f39201",
             "push-value-number-types-not-shared"},
            {0x192f3a3,
             "4883fbff741948c1e305488bcf49035830f30f100be8334f01ffe93e030000f3410f104810498d5810488bcfe81c4f01ffe927030000",
             "push-value-number-handler-mismatch"},
            {0x94437d,
             "488b07488b5c2448f30f11300f28742420c7400c03000000488307104883c4305fc3",
             "lua-pushnumber-mismatch"},
            {0x1111320,
             "488b41088910c7400c010000004883410810c3",
             "hash-key-push-mismatch"},
            {0xccc6a0,
             "b8b808d0ae4885d2741e660f1f440000440fb601488d49014433c04169c0930100014883ea0175e8f7d0c1c011c3",
             "name-hash-seed-or-algorithm-mismatch"},
            {0x6c83fd,
             "e89e4260008bd0488bcbe8148fa400807e06007458488bcee8b67130004533c08bd0488bcb488be8e806997b00488bcbe81ee6790033"
             "ff448bf84885ed74430f1f40004c8bcf4c8bc6498bd6488bcbe80f6f2601448d4701418bd7488bcbe8c0f70d0048ffc7483bfd72d8eb"
             "1549c7c1ffffffff4c8bc6498bd6488bcbe8e16e2601",
             "apply-param-key-then-value-contract-mismatch"},
            {0x7b34b2,
             "8b480c498b1283f908741783f90a7409c7420c00000000eb1a488b00488b4858eb07488b00488b4810c7420c0700000048890a498302"
             "10",
             "getfenv-function-env-contract-mismatch"},
        }},
    },
}};

inline const BuildRegistration* registration_for_digest(std::string_view digest) noexcept {
    if (digest.empty()) return nullptr;
    for (const auto& build : registered_builds)
        for (const auto& known : build.digests)
            if (!known.empty() && known == digest) return &build;
    return nullptr;
}

namespace detail {
inline int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}
}

// nullptr when every registered byte range is present in [image, image+size);
// otherwise the exact reason of the first mismatch.
inline const char* admit_image(const BuildRegistration& build, const std::uint8_t* image, std::size_t size) noexcept {
    if (image == nullptr) return "image-unavailable";
    for (const auto& check : build.checks) {
        if (check.hex.size() % 2 != 0) return "registration-hex-invalid";
        const std::size_t count = check.hex.size() / 2;
        if (check.rva > size || count > size - check.rva) return "registered-range-outside-image";
        for (std::size_t i = 0; i != count; ++i) {
            const int high = detail::hex_digit(check.hex[2 * i]);
            const int low = detail::hex_digit(check.hex[2 * i + 1]);
            if (high < 0 || low < 0) return "registration-hex-invalid";
            if (image[check.rva + i] != static_cast<std::uint8_t>(high * 16 + low)) return check.reason.data();
        }
    }
    return nullptr;
}
}
