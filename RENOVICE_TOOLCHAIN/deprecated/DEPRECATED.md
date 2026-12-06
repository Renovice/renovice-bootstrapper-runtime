# Deprecated Legacy Scripts

All Python scripts formerly in `RENOVICE_TOOLCHAIN/` have been retired or replaced with Rust:

- `migrate_layout_v2.py` — one-time legacy V1 -> V2 LuaScripts migration helper (superseded by `layout/verify_layout_v2.cpp`).
- `verify_object_reflection_exe.py` — replaced by native Rust + `iced-x86` gate `object_reflection/verify-object-reflection-exe-rs` (zero Python/capstone/pefile dependency, ~25x faster).
- `make_synthetic.py` — orphaned legacy synthetic generator whose Python `nu_image`/`test_native_update.py` harness was already retired.
