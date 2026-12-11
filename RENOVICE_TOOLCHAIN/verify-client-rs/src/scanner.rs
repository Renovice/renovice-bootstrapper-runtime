use crate::headers::HeaderSignatures;
use crate::pe::{find_import_slot_rva, read_u32, rip_target};
use memchr::memchr_iter;

#[derive(Debug, Clone)]
pub struct Pattern {
    bytes: Vec<u8>,
    wildcard: Vec<bool>,
    anchor_idx: Option<usize>,
}

impl Pattern {
    pub fn parse(text: &str) -> Result<Self, String> {
        let mut bytes = Vec::new();
        let mut wildcard = Vec::new();
        for token in text.split_ascii_whitespace() {
            if token == "?" || token == "??" {
                bytes.push(0);
                wildcard.push(true);
            } else {
                if token.len() != 2 {
                    return Err(format!("invalid pattern token `{token}` in `{text}`"));
                }
                let val = u8::from_str_radix(token, 16)
                    .map_err(|_| format!("invalid hex byte `{token}` in `{text}`"))?;
                bytes.push(val);
                wildcard.push(false);
            }
        }
        // Prefer a non-0x00, non-0x48 fixed byte as memchr anchor for maximum throughput on x64 code.
        let anchor_idx = bytes
            .iter()
            .enumerate()
            .filter(|&(i, _)| !wildcard[i])
            .find(|&(_, &b)| b != 0x00 && b != 0x48 && b != 0xFF)
            .or_else(|| bytes.iter().enumerate().find(|&(i, _)| !wildcard[i]))
            .map(|(i, _)| i);
        Ok(Self {
            bytes,
            wildcard,
            anchor_idx,
        })
    }

    pub fn scan(&self, data: &[u8]) -> Vec<usize> {
        let len = self.bytes.len();
        if len == 0 || len > data.len() {
            return Vec::new();
        }
        let Some(anchor) = self.anchor_idx else {
            return (0..=data.len() - len).collect();
        };
        let anchor_byte = self.bytes[anchor];
        let search_end = data.len() - len + anchor + 1;
        let mut hits = Vec::new();
        for pos in memchr_iter(anchor_byte, &data[anchor..search_end]) {
            let start = pos; // since slice starts at `anchor`, `start = (pos + anchor) - anchor`
            let mut matched = true;
            for i in 0..len {
                if !self.wildcard[i] && data[start + i] != self.bytes[i] {
                    matched = false;
                    break;
                }
            }
            if matched {
                hits.push(start);
            }
        }
        hits
    }
}

pub fn wf_hash(name: &str, seed: u32) -> u32 {
    let mut hash = seed;
    for &b in name.as_bytes() {
        hash ^= b as u32;
        hash = hash.wrapping_mul(16_777_619u32);
    }
    (!hash).rotate_left(17)
}

pub fn native_pattern(name: &str, seed: u32) -> String {
    let h = wf_hash(name, seed);
    format!(
        "{:02X} {:02X} {:02X} {:02X} 00 00 00 00",
        h & 0xFF,
        (h >> 8) & 0xFF,
        (h >> 16) & 0xFF,
        (h >> 24) & 0xFF
    )
}

fn expect_matches(
    data: &[u8],
    name: &str,
    pattern_text: &str,
    minimum: usize,
    maximum: usize,
) -> Result<bool, String> {
    let pat = Pattern::parse(pattern_text)?;
    let hits = pat.scan(data);
    let pass = hits.len() >= minimum && hits.len() <= maximum;
    if let Some(first) = hits.first() {
        println!(
            "{}\t{}\tmatches={} first_raw=0x{:x}",
            if pass { "PASS" } else { "FAIL" },
            name,
            hits.len(),
            first
        );
    } else {
        println!(
            "{}\t{}\tmatches=0",
            if pass { "PASS" } else { "FAIL" },
            name
        );
    }
    Ok(pass)
}

fn verify_de_vm_authority(image: &[u8], sigs: &HeaderSignatures) -> Result<bool, String> {
    let mut pass = true;
    let thunks = Pattern::parse(&sigs.sig_lock_thunk)?.scan(image);
    let thunk_capacity = thunks.len() < sigs.lock_thunk_scan_capacity;
    let mut resolved = [0usize; 2];
    let imports = [&sigs.sig_lock_enter_import, &sigs.sig_lock_leave_import];
    let labels = ["lock-enter", "lock-leave"];

    for k in 0..2 {
        let slot = find_import_slot_rva(image, &sigs.lock_import_module, imports[k]) as usize;
        let mut matches = 0usize;
        for &thunk in &thunks {
            if slot != 0
                && rip_target(image, thunk + sigs.lock_thunk_slot_displacement).unwrap_or(0) == slot
            {
                resolved[k] = thunk;
                matches += 1;
            }
        }
        let ok = slot != 0 && thunk_capacity && matches == 1;
        println!(
            "{}\tDE_VM_AUTHORITY {}\tmatches={} thunks={} import={}!{} slot_rva=0x{:x} rva=0x{:x}",
            if ok { "PASS" } else { "FAIL" },
            labels[k],
            matches,
            thunks.len(),
            sigs.lock_import_module,
            imports[k],
            slot,
            resolved[k]
        );
        pass &= ok;
    }

    let dispatchers = Pattern::parse(&sigs.sig_locked_dispatcher)?.scan(image);
    let mut dispatcher_ok = dispatchers.len() == 1;
    let mut dispatcher_enter = 0usize;
    let mut dispatcher_leave = 0usize;
    let mut epilogue_count = 0usize;
    if dispatcher_ok {
        let dispatcher = dispatchers[0];
        dispatcher_enter = rip_target(image, dispatcher + sigs.locked_dispatcher_enter_displacement)?;
        let window_end = (dispatcher + sigs.locked_dispatcher_epilogue_window).min(image.len());
        let window = &image[dispatcher..window_end];
        let epilogues = Pattern::parse(&sigs.sig_locked_dispatcher_epilogue)?.scan(window);
        epilogue_count = epilogues.len();
        if epilogue_count == 1 {
            dispatcher_leave = rip_target(
                image,
                dispatcher + epilogues[0] + sigs.locked_dispatcher_leave_displacement,
            )?;
        }
        dispatcher_ok = epilogue_count == 1
            && resolved[0] != 0
            && dispatcher_enter == resolved[0]
            && resolved[1] != 0
            && dispatcher_leave == resolved[1];
    }
    println!(
        "{}\tDE_VM_AUTHORITY locked-dispatcher\tmatches={} epilogues={} rva=0x{:x} enter=0x{:x} leave=0x{:x}",
        if dispatcher_ok { "PASS" } else { "FAIL" },
        dispatchers.len(),
        epilogue_count,
        dispatchers.first().copied().unwrap_or(0),
        dispatcher_enter,
        dispatcher_leave
    );
    pass &= dispatcher_ok;
    Ok(pass)
}

pub fn run_client_scan(
    data: &[u8],
    mapped_image: &[u8],
    sigs: &HeaderSignatures,
    expected_undump_raw: usize,
    expected_undump_rva: usize,
    family: u32,
) -> Result<bool, String> {
    let u45 = family >= 45;
    let seed: u32 = if u45 { 0xAED0_08B8 } else { 0x768E_5ED0 };
    let mut pass = true;

    let exact = |name: &str, pattern: &str| -> Result<bool, String> {
        expect_matches(data, name, pattern, 1, 1)
    };

    pass &= exact("Application frame loop", &sigs.app_frame_current_u43)?;
    pass &= exact(
        "GameHttpRequest caller",
        if u45 {
            "48 8D 53 18 E8 ? ? ? ? 33 C9 E8 ? ? ? ? 48 8D 8F 88 00 00 00"
        } else {
            "48 8D 53 18 E8 ? ? ? ? 48 8D 8B"
        },
    )?;
    pass &= exact(
        "encrypted string append",
        "40 53 57 41 54 48 83 EC 20 44 8B E2 48 8B F9 48 85 C9",
    )?;
    pass &= exact(
        "encrypted string discharge",
        "48 8B C4 48 89 50 10 53 41 56 48 83 EC 58 48 89 68 18 48 8B D9 48 8B 09 4C 8B F2",
    )?;
    pass &= exact(
        "Curl resolver",
        "48 89 5C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 8D 6C 24 ? 48 81 EC ? ? ? ? 48 8B 05 ? ? ? ? 48 33 C4 48 89 45 0F 48 8B 45 7F 48 8B F9",
    )?;
    pass &= exact("SSL verify caller", "49 8B D5 48 8B CB E8 ? ? ? ? 85 C0 7F")?;
    pass &= exact(
        "Curl verify host",
        "40 53 55 56 57 41 54 41 55 41 57 48 83 EC 70 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 60 49 8B 18 4C 8B F9",
    )?;
    pass &= exact(
        "worldstate integrity",
        "48 89 5C 24 ? 48 89 74 24 ? 48 89 7C 24 ? 55 41 56 41 57 48 8B EC 48 83 EC ? 48 8B 05 ? ? ? ? 48 33 C4 48 89 45 ? 48 8B F9 84 D2",
    )?;
    pass &= exact(
        "Lua set-global-by-hash",
        "49 8B 4E 20 BA ? ? ? ? E8 ? ? ? ? 49 8B 4E 20 E8",
    )?;
    pass &= exact(
        "Lua set-global",
        if u45 {
            "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B FA 48 8B D9 BA EE D8 FF FF E8"
        } else {
            "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 F6 41 01 04 48 8B FA"
        },
    )?;

    pass &= exact("inject module loader", &sigs.sig_module_loader)?;
    pass &= exact("inject name-key builder", &sigs.sig_name_key_builder)?;
    pass &= exact(
        "inject getfield",
        if u45 {
            &sigs.sig_getfield_u45
        } else {
            &sigs.sig_getfield
        },
    )?;
    pass &= exact("inject setfield", &sigs.sig_setfield)?;
    pass &= exact("inject checkstack", &sigs.sig_checkstack)?;
    pass &= exact("U43 native stack GC barrier", &sigs.sig_gc_barrierback_u43)?;

    // native lua_pushvalue + body check (guard against lua_insert collision)
    {
        let pv_sig = if u45 {
            &sigs.sig_lua_pushvalue_u45
        } else {
            &sigs.sig_lua_pushvalue_u43
        };
        let pv_hits = Pattern::parse(pv_sig)?.scan(data);
        let mut pv_body_ok = pv_hits.len() == 1;
        if pv_body_ok {
            let start = pv_hits[0];
            let end = (start + 0x140).min(data.len());
            let window = &data[start..end];
            let has_insert_shift = !Pattern::parse("48 83 E9 10")?.scan(window).is_empty();
            let has_push_tail =
                !u45 || !Pattern::parse("0F 11 01 49 83 02 10")?.scan(window).is_empty();
            pv_body_ok = !has_insert_shift && has_push_tail;
        }
        if let Some(first) = pv_hits.first() {
            println!(
                "{}\tnative lua_pushvalue\tmatches={} first_raw=0x{:x} body_ok={}",
                if pv_body_ok { "PASS" } else { "FAIL" },
                pv_hits.len(),
                first,
                if pv_body_ok { 1 } else { 0 }
            );
        } else {
            println!(
                "FAIL\tnative lua_pushvalue\tmatches=0 body_ok=0"
            );
        }
        pass &= pv_body_ok;
    }

    pass &= exact("inject game allocator", &sigs.sig_game_allocator)?;
    pass &= exact(
        "inject protected call",
        if u45 {
            &sigs.sig_protected_call_u45
        } else {
            &sigs.sig_protected_call
        },
    )?;
    pass &= exact(
        "inject Luau VM execute",
        if u45 {
            &sigs.sig_vm_execute_u45
        } else {
            &sigs.sig_vm_execute
        },
    )?;

    pass &= verify_de_vm_authority(mapped_image, sigs)?;

    pass &= exact("SWF Oodle decompressor", &sigs.sig_oodle_decompress)?;
    pass &= exact("SWF parser boundary", &sigs.sig_swf_parser_u44)?;
    pass &= exact("Riven GFx dispatcher", &sigs.sig_riven_gfx_dispatch)?;
    pass &= exact("Riven SetStringVariable", &sigs.sig_riven_set_string_variable)?;
    pass &= exact(
        "Riven movie argument",
        if u45 {
            &sigs.sig_riven_movie_argument_u45
        } else {
            &sigs.sig_riven_movie_argument
        },
    )?;
    pass &= exact("Riven string argument", &sigs.sig_riven_string_argument)?;
    pass &= exact("Riven type argument", &sigs.sig_riven_type_argument_u44)?;

    let undump_pat = Pattern::parse(if u45 {
        "40 53 55 56 57 41 54 41 55 41 56 48 81 EC 20 02 00 00 48 8B 05 ? ? ? ? 48 33 C4"
    } else {
        "40 53 55 56 57 41 55 41 56 41 57 48 81 EC F0 01 00 00 48 8B 05 ? ? ? ? 48 33"
    })?;
    let undump_hits = undump_pat.scan(data);
    let undump_pass = undump_hits.len() == 1 && undump_hits[0] == expected_undump_raw;
    println!(
        "{}\tDE Luau undump\tmatches={} raw_offset=0x{:x} expected_raw=0x{:x} expected_rva=0x{:x}",
        if undump_pass { "PASS" } else { "FAIL" },
        undump_hits.len(),
        undump_hits.first().copied().unwrap_or(0),
        expected_undump_raw,
        expected_undump_rva
    );
    pass &= undump_pass;

    pass &= exact(
        "pause allowed",
        "48 89 5C 24 10 48 89 74 24 18 57 48 81 EC 80 00 00 00 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 ? 48 8B D9 E8 ? ? ? ? 48 8B C8",
    )?;

    for name in [
        "UpdateFlashMarkers",
        "GetStringVariable",
        "OpenWebBrowser",
        "excludedFromSimulacrum",
    ] {
        let label = format!("native {name}");
        let pat = native_pattern(name, seed);
        pass &= exact(&label, &pat)?;
    }

    let config_pair = format!(
        "{} ? ? ? ? ? ? ? ? {}",
        native_pattern("GetConfigBool", seed),
        native_pattern("SetConfigBool", seed)
    );
    pass &= expect_matches(
        data,
        "native GetConfigBool/SetConfigBool pair",
        &config_pair,
        1,
        8,
    )?;

    let profile_pat = Pattern::parse(
        "40 55 53 56 48 8D AC 24 ? ? ? ? 48 81 EC ? ? ? ? 48 8B 05 ? ? ? ? 48 33 C4 48 89 85 ? ? ? ? 48 8D 99 ? ? ? ? 48 8B F1",
    )?;
    let profile_hits = profile_pat.scan(data);
    let profile_value = if profile_hits.len() == 1 {
        read_u32(data, profile_hits[0] + 0x27)?
    } else {
        0
    };
    let expected_profile = if u45 { 0x2B0u32 } else { 0x2B8u32 };
    let profile_pass = profile_hits.len() == 1 && profile_value == expected_profile;
    println!(
        "{}\tprofile-dir displacement\tmatches={} value=0x{:x}",
        if profile_pass { "PASS" } else { "FAIL" },
        profile_hits.len(),
        profile_value
    );
    pass &= profile_pass;

    let enum_pat = Pattern::parse(
        "49 8D 43 D8 49 89 43 F0 E8 ? ? ? ? 48 8D 0D ? ? ? ? 48 83 C4 58 E9",
    )?;
    let enum_hits = enum_pat.scan(data);
    let mut enum_pass = !enum_hits.is_empty();
    let mut first_target: Option<i64> = None;
    for &hit in &enum_hits {
        let rel = read_u32(data, hit + 9)? as i32 as i64;
        let target = (hit as i64) + 13 + rel;
        match first_target {
            None => first_target = Some(target),
            Some(prev) if prev != target => enum_pass = false,
            _ => {}
        }
    }
    let unique_targets = if enum_pass {
        if enum_hits.is_empty() { 0 } else { 1 }
    } else {
        2
    };
    println!(
        "{}\tregister-enum callsites\tmatches={} unique_targets={}",
        if enum_pass { "PASS" } else { "FAIL" },
        enum_hits.len(),
        unique_targets
    );
    pass &= enum_pass;

    println!(
        "{}",
        if pass {
            "V44 CLIENT SCAN PASS"
        } else {
            "V44 CLIENT SCAN FAIL"
        }
    );
    Ok(pass)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wf_hash_matches_known_u43_selftest() {
        // Known DE FNV self-test from de-luau-toolchain: U43 seed 0x7e5af8e9 -> GetConfigBool == 0x4aec2dac
        assert_eq!(wf_hash("GetConfigBool", 0x7E5A_F8E9), 0x4AEC_2DAC);
    }

    #[test]
    fn pattern_scan_with_wildcards() {
        let hay = [0x00, 0x48, 0x8B, 0xAA, 0xCC, 0x48, 0x8B, 0xBB, 0xCC];
        let pat = Pattern::parse("48 8B ? CC").unwrap();
        assert_eq!(pat.scan(&hay), vec![1, 5]);
    }
}
