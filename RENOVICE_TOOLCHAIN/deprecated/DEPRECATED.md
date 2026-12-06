# Deprecated Legacy Scripts

Scripts moved here are superseded one-off or legacy Python helpers that are no longer invoked by `build-private-rs` or any active verification gate:

- `migrate_layout_v2.py` — one-time legacy V1 -> V2 LuaScripts folder migration helper (no longer called by any build or gate; V2 layout is verified natively by `RENOVICE_TOOLCHAIN/layout/verify_layout_v2.cpp`).

Active gates that still depend on Python (`verify_object_reflection_exe.py` for capstone PE disassembly and `native_update/synthetic/make_synthetic.py`) remain in place until lazily replaced on demand.
