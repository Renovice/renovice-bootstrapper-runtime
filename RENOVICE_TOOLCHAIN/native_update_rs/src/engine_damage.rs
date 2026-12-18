//! ENGINE_DAMAGE registration derived from game code from scratch.

use crate::image::{scan_bytes, Image};
use crate::source::{name_hash, Codec, EngineDamageReg, ED_LAYOUT, ED_LAYOUT_OPT};
use regex::Regex;
use std::collections::{BTreeMap, BTreeSet, HashMap};

const DAMAGECONTROL_HANDLER0_SLOT: usize = 0xF8;

struct Accessor {
    op_dir: String,
    shift: u8,
    rotate: u32,
    key: u32,
}

fn find_accessors(img: &Image) -> HashMap<usize, Accessor> {
    let mut found = HashMap::new();
    let mem = &img.mem;
    let hi = img.text.1;

    // Shape 1 (Xor, 22..24 bytes):
    //   48 81 c1 <off32> 8b 01 (d1|c1 <rot>) (c0|c8) 48 (d1|c1 <sh>) f9 33 c1 35 <key32> c3
    let pat_xor_anchor: Vec<Option<u8>> = vec![Some(0x48), Some(0x81), Some(0xC1)];
    for pos in scan_bytes(mem, &pat_xor_anchor, None, img.text.0, hi) {
        if pos + 22 > hi || mem[pos + 7] != 0x8B || mem[pos + 8] != 0x01 {
            continue;
        }
        let mut cur = pos + 9;
        let (dir, rotate) = if mem[cur] == 0xD1 && matches!(mem[cur + 1], 0xC0 | 0xC8) {
            let d = if mem[cur + 1] == 0xC8 { "Ror" } else { "Rol" };
            cur += 2;
            (d, 1u32)
        } else if mem[cur] == 0xC1 && matches!(mem[cur + 1], 0xC0 | 0xC8) {
            let d = if mem[cur + 1] == 0xC8 { "Ror" } else { "Rol" };
            let r = mem[cur + 2] as u32;
            cur += 3;
            (d, r)
        } else {
            continue;
        };
        if cur + 11 > hi || mem[cur] != 0x48 {
            continue;
        }
        let shift = if mem[cur + 1] == 0xD1 && mem[cur + 2] == 0xF9 {
            cur += 3;
            1u8
        } else if mem[cur + 1] == 0xC1 && mem[cur + 2] == 0xF9 {
            let s = mem[cur + 3];
            cur += 4;
            s
        } else {
            continue;
        };
        if shift == 0 || shift > 31 || cur + 8 > hi {
            continue;
        }
        let addr_op = match (mem[cur], mem[cur + 1]) {
            (0x33, 0xC1) => "Xor",
            (0x03, 0xC1) => "Add",
            (0x2B, 0xC1) => "Sub",
            _ => continue,
        };
        let key_op = match mem[cur + 2] {
            0x35 => "Xor",
            0x05 => "Add",
            0x2D => "Sub",
            _ => continue,
        };
        if mem[cur + 7] == 0xC3 {
            let key = img.u32(cur + 3);
            let op_name = match (addr_op, key_op) {
                ("Xor", "Xor") => "Xor",
                ("Sub", "Xor") => "SubXor",
                ("Add", "Xor") => "AddXor",
                ("Xor", "Add") => "XorAdd",
                ("Xor", "Sub") => "XorSub",
                ("Add", "Add") => "AddAdd",
                ("Sub", "Sub") => "SubSub",
                ("Add", "Sub") => "AddSubLinear",
                ("Sub", "Add") => "AddSub",
                _ => continue,
            };
            found.insert(
                pos,
                Accessor {
                    op_dir: format!("{}{}", dir, op_name),
                    shift,
                    rotate,
                    key,
                },
            );
        }
    }

    // Shape 2 (AddSub, 24..26 bytes):
    //   48 8d 91 <off32> b9 <key32> 8b 02 48 (d1|c1 <sh>) fa 2b ca (d1|c1 <rot>) (c0|c8) 03 c1 c3
    let pat_addsub_anchor: Vec<Option<u8>> = vec![Some(0x48), Some(0x8D), Some(0x91)];
    for pos in scan_bytes(mem, &pat_addsub_anchor, None, img.text.0, hi) {
        if pos + 24 > hi || mem[pos + 7] != 0xB9 || mem[pos + 12] != 0x8B || mem[pos + 13] != 0x02 {
            continue;
        }
        let key = img.u32(pos + 8);
        let mut cur = pos + 14;
        if mem[cur] != 0x48 {
            continue;
        }
        let shift = if mem[cur + 1] == 0xD1 && mem[cur + 2] == 0xFA {
            cur += 3;
            1u8
        } else if mem[cur + 1] == 0xC1 && mem[cur + 2] == 0xFA {
            let s = mem[cur + 3];
            cur += 4;
            s
        } else {
            continue;
        };
        if shift == 0 || shift > 31 || cur + 7 > hi {
            continue;
        }
        if mem[cur] != 0x2B || mem[cur + 1] != 0xCA {
            continue;
        }
        cur += 2;
        let (dir, rotate) = if mem[cur] == 0xD1 && matches!(mem[cur + 1], 0xC0 | 0xC8) {
            let d = if mem[cur + 1] == 0xC8 { "Ror" } else { "Rol" };
            cur += 2;
            (d, 1u32)
        } else if mem[cur] == 0xC1 && matches!(mem[cur + 1], 0xC0 | 0xC8) {
            let d = if mem[cur + 1] == 0xC8 { "Ror" } else { "Rol" };
            let r = mem[cur + 2] as u32;
            cur += 3;
            (d, r)
        } else {
            continue;
        };
        if cur + 3 <= hi && mem[cur] == 0x03 && mem[cur + 1] == 0xC1 && mem[cur + 2] == 0xC3 {
            found.insert(
                pos,
                Accessor {
                    op_dir: format!("{}AddSub", dir),
                    shift,
                    rotate,
                    key,
                },
            );
        }
    }
    found
}

fn vtable_run_start(img: &Image, rva: usize, lo: usize) -> usize {
    let mut start = rva;
    while start >= lo + 8 {
        let qv = img.q(start - 8);
        if qv >= img.base && img.is_code(qv - img.base) {
            start -= 8;
        } else {
            break;
        }
    }
    start
}

fn binding_slots(img: &Image, name: &str, seed: u32) -> (Vec<usize>, Vec<usize>) {
    let marker = name_hash(name, seed).to_le_bytes();
    let mut pat = Vec::with_capacity(8);
    for b in marker {
        pat.push(Some(b));
    }
    pat.extend_from_slice(&[Some(0), Some(0), Some(0), Some(0)]);
    let mut functions = BTreeSet::new();
    for at in scan_bytes(&img.mem, &pat, None, 0, img.mem.len()) {
        if at % 8 == 0 && at + 16 <= img.mem.len() {
            let addr = img.q(at + 8);
            if addr >= img.base && img.is_code(addr - img.base) {
                functions.insert((addr - img.base) as usize);
            }
        }
    }
    let re_call = Regex::new(r"^(?:qword ptr )?\[rdx\+0x([0-9a-f]+)\]$").unwrap();
    let mut slots = BTreeSet::new();
    for &func in &functions {
        for ins in img.decode(func, 0x120) {
            if ins.mnemonic == "call" {
                let compact = ins.op_str.replace(" + ", "+");
                if let Some(cap) = re_call.captures(&compact) {
                    if let Ok(v) = usize::from_str_radix(&cap[1], 16) {
                        slots.insert(v);
                    }
                    break;
                }
            }
            if ins.mnemonic == "ret" {
                break;
            }
        }
    }
    (slots.into_iter().collect(), functions.into_iter().collect())
}

pub fn derive(img: &Image, handlers: [usize; 3], seed: u32) -> (Option<EngineDamageReg>, Vec<String>, Vec<String>) {
    let mut ev = Vec::new();
    let mut fail = Vec::new();
    let handler0 = handlers[0];
    let code = img.decode(handler0, 0x900);
    let text: Vec<(usize, String, String)> = code
        .iter()
        .map(|i| (i.rva, i.mnemonic.clone(), i.op_str.replace(" + ", "+")))
        .collect();

    // Dynamically detect which callee-saved register holds rcx (control) and rdx (packet).
    let mut ctrl_reg: Option<String> = None;
    let mut pkt_reg: Option<String> = None;
    for (_, mn, op) in text.iter().take(32) {
        if mn == "mov" {
            if let Some(lhs) = op.strip_suffix(", rcx") {
                if ctrl_reg.is_none() && matches!(lhs, "rbx" | "rsi" | "rdi" | "rbp" | "r12" | "r13" | "r14" | "r15") {
                    ctrl_reg = Some(lhs.to_string());
                }
            } else if let Some(lhs) = op.strip_suffix(", rdx") {
                if pkt_reg.is_none() && matches!(lhs, "rbx" | "rsi" | "rdi" | "rbp" | "r12" | "r13" | "r14" | "r15") {
                    pkt_reg = Some(lhs.to_string());
                }
            }
        }
    }
    if ctrl_reg.is_none() || pkt_reg.is_none() {
        fail.push(format!(
            "handler0 0x{:x}: could not detect control/packet registers (ctrl={:?}, pkt={:?})",
            handler0, ctrl_reg, pkt_reg
        ));
        return (None, ev, fail);
    }
    let ctrl_r = ctrl_reg.unwrap();
    let pkt_r = pkt_reg.unwrap();

    let re_target = Regex::new(&format!(r"^rcx, (?:qword ptr )?\[{}\+0x([0-9a-f]+)\]$", ctrl_r)).unwrap();
    let re_lea = Regex::new(&format!(r"^rcx, \[{}\+0x([0-9a-f]+)\]$", pkt_r)).unwrap();
    let re_movups = Regex::new(&format!(r"^xmm\d+, (?:xmmword ptr )?\[{}(?:\+0x([0-9a-f]+))?\]$", pkt_r)).unwrap();

    let mut targets = BTreeSet::new();
    for k in 0..text.len().saturating_sub(2) {
        if text[k].1 == "mov" {
            if let Some(cap) = re_target.captures(&text[k].2) {
                let has_vcall = text[k + 1..text.len().min(k + 4)]
                    .iter()
                    .any(|t| t.1 == "call" && (t.2.starts_with("qword ptr [rax+") || t.2.starts_with("[rax+")));
                if has_vcall {
                    if let Ok(v) = usize::from_str_radix(&cap[1], 16) {
                        targets.insert(v);
                    }
                }
            }
        }
    }

    let mut calls = BTreeSet::new();
    for k in 0..text.len().saturating_sub(1) {
        if text[k].1 == "lea" {
            if let Some(cap) = re_lea.captures(&text[k].2) {
                if text[k + 1].1 == "call" {
                    if let Some(hex) = text[k + 1].2.strip_prefix("0x") {
                        if let (Ok(off), Ok(eval)) = (
                            usize::from_str_radix(&cap[1], 16),
                            usize::from_str_radix(hex, 16),
                        ) {
                            calls.insert((off, eval));
                        }
                    }
                }
            }
        }
    }

    let mut loads_set = BTreeSet::new();
    for (_, mn, op) in &text {
        if mn == "movups" {
            if let Some(cap) = re_movups.captures(op) {
                let v = cap
                    .get(1)
                    .and_then(|m| usize::from_str_radix(m.as_str(), 16).ok())
                    .unwrap_or(0);
                loads_set.insert(v);
            }
        }
    }
    let loads: Vec<usize> = loads_set.into_iter().collect();

    if targets.len() != 1 {
        fail.push(format!("control->target offset not unique: {:?}", targets));
    }
    if calls.len() != 1 {
        fail.push(format!("packet->UpgradedValue + evaluator call not unique: {:?}", calls));
    }
    let fractions = loads.first().copied();
    let frac_ok = fractions.is_some_and(|f| {
        let sub: Vec<usize> = loads.iter().copied().filter(|&o| o >= f && o < f + 0x50).collect();
        sub == (0..5).map(|i| f + 16 * i).collect::<Vec<_>>()
    });
    if !frac_ok {
        fail.push(format!("20 damage fractions as five 16-byte loads not found: {:?}", loads));
    }
    if !fail.is_empty() {
        return (None, ev, fail);
    }

    let control_target = *targets.iter().next().unwrap();
    let (packet_value, evaluator) = *calls.iter().next().unwrap();
    let fractions = fractions.unwrap();
    ev.push(format!(
        "handler0 0x{:x}: control->target +0x{:x}, packet->value +0x{:x}, evaluator 0x{:x}, fractions +0x{:x}",
        handler0, control_target, packet_value, evaluator, fractions
    ));

    let eval_code = img.decode(evaluator, 0x60);
    let joined = eval_code
        .iter()
        .map(|i| {
            let op = i.op_str.replace(" + ", "+");
            if op.is_empty() {
                i.mnemonic.clone()
            } else {
                format!("{} {}", i.mnemonic, op)
            }
        })
        .collect::<Vec<_>>()
        .join(" | ");

    let re_eval_linear = Regex::new(
        r"^movzx r\d+d, (?:byte ptr )?\[rcx\+0x([0-9a-f]+)\] \| mov r\w+, rcx \| test r\d+b, (?:0x)?([0-9a-f]+) \| je [^|]+ \| movss xmm0, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| ret \| movss xmm1, (?:dword ptr )?\[rcx\+0x1c\] \| test r\d+b, (?:0x)?([0-9a-f]+) \| je [^|]+ \| movss xmm0, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| addss xmm0, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| jmp [^|]+ \| lea r\w+, \[rcx\+0x([0-9a-f]+)\] \| mov e\w+, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| (rol|ror) e\w+, (?:0x)?([0-9a-f]+) \| sar r\w+, (?:0x)?([0-9a-f]+) \| (xor|add|sub) e\w+, e\w+ \| (xor|add|sub) e\w+, (?:0x)?([0-9a-f]+) \| movd xmm0, e\w+ \| addss xmm0, (?:dword ptr )?\[r\w+\+0x([0-9a-f]+)\]",
    ).unwrap();
    let re_eval_addsub = Regex::new(
        r"^movzx r\d+d, (?:byte ptr )?\[rcx\+0x([0-9a-f]+)\] \| mov r\w+, rcx \| test r\d+b, (?:0x)?([0-9a-f]+) \| je [^|]+ \| movss xmm0, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| ret \| movss xmm1, (?:dword ptr )?\[rcx\+0x1c\] \| test r\d+b, (?:0x)?([0-9a-f]+) \| je [^|]+ \| movss xmm0, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| addss xmm0, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| jmp [^|]+ \| mov e\w+, (?:dword ptr )?\[rcx\+0x([0-9a-f]+)\] \| add rcx, (?:0x)?([0-9a-f]+) \| sar rcx, (?:0x)?([0-9a-f]+) \| mov e\w+, (?:0x)?([0-9a-f]+) \| (sub|add) e\w+, e\w+ \| (rol|ror) e\w+, (?:0x)?([0-9a-f]+) \| (add|sub) e\w+, e\w+ \| movd xmm0, e\w+ \| addss xmm0, (?:dword ptr )?\[r\w+\+0x([0-9a-f]+)\]",
    ).unwrap();

    let (v, float_op_dir, float_shift) = if let Some(m) = re_eval_linear.captures(&joined) {
        let mut arr = [0u32; 11];
        let map_idx = [1usize, 2, 3, 4, 5, 6, 7, 8, 10, 14, 15];
        for (dst, &src) in map_idx.iter().enumerate() {
            arr[dst] = u32::from_str_radix(&m[src], 16).unwrap_or(0);
        }
        let dir = if &m[9] == "ror" { "Ror" } else { "Rol" };
        let sh = u8::from_str_radix(&m[11], 16).unwrap_or(0);
        let op_name = match (&m[12], &m[13]) {
            ("xor", "xor") => "Xor",
            ("sub", "xor") => "SubXor",
            ("add", "xor") => "AddXor",
            ("xor", "add") => "XorAdd",
            ("xor", "sub") => "XorSub",
            ("add", "add") => "AddAdd",
            ("sub", "sub") => "SubSub",
            ("add", "sub") => "AddSubLinear",
            _ => {
                fail.push(format!("evaluator 0x{:x}: unsupported linear ops ({}/{})", evaluator, &m[12], &m[13]));
                return (None, ev, fail);
            }
        };
        (arr, format!("{}{}", dir, op_name), sh)
    } else if let Some(m) = re_eval_addsub.captures(&joined) {
        if &m[11] != "sub" || &m[14] != "add" {
            fail.push(format!(
                "evaluator 0x{:x}: unsupported arithmetic ops ({}/{}) in {}",
                evaluator, &m[11], &m[14], joined
            ));
            return (None, ev, fail);
        }
        let mut arr = [0u32; 11];
        let map_idx = [1usize, 2, 3, 4, 5, 6, 7, 8, 13, 10, 15];
        for (dst, &src) in map_idx.iter().enumerate() {
            arr[dst] = u32::from_str_radix(&m[src], 16).unwrap_or(0);
        }
        let dir = if &m[12] == "ror" { "Ror" } else { "Rol" };
        let sh = u8::from_str_radix(&m[9], 16).unwrap_or(0);
        (arr, format!("{}AddSub", dir), sh)
    } else {
        fail.push(format!("evaluator 0x{:x}: shape not recognized: {}", evaluator, joined));
        return (None, ev, fail);
    };
    if float_shift == 0 || float_shift > 31 {
        fail.push(format!("evaluator 0x{:x}: invalid sar shift {}", evaluator, float_shift));
        return (None, ev, fail);
    }
    if v[5] != v[10] || v[6] != v[7] {
        fail.push("evaluator: addition/encoded offsets inconsistent".to_string());
        return (None, ev, fail);
    }

    let mut layout: BTreeMap<String, usize> = BTreeMap::new();
    layout.insert("control_target".into(), control_target);
    layout.insert("packet_fractions".into(), fractions);
    layout.insert("packet_value".into(), packet_value);
    layout.insert("value_flags".into(), v[0] as usize);
    layout.insert("value_override_flag".into(), v[1] as usize);
    layout.insert("value_override".into(), v[2] as usize);
    layout.insert("value_cached_flag".into(), v[3] as usize);
    layout.insert("value_cached".into(), v[4] as usize);
    layout.insert("value_addition".into(), v[5] as usize);
    layout.insert("value_encoded".into(), v[6] as usize);
    let float_codec = Codec {
        rotate: v[8],
        key: v[9],
        op_dir: float_op_dir.clone(),
        shift: float_shift,
    };
    ev.push(format!(
        "evaluator: float codec {}Sar{}({}/0x{:08x}), flags +0x{:x} override 0x{:x}->+0x{:x} cached 0x{:x}->+0x{:x} encoded +0x{:x} addition +0x{:x}",
        float_op_dir, float_shift, v[8], v[9], v[0], v[1], v[2], v[3], v[4], v[6], v[5]
    ));

    for (method, fieldname) in [
        ("GetHealth", "target_health_slot"),
        ("GetShield", "control_shield_slot"),
        ("GetOverguardAmount", "control_overguard_slot"),
    ] {
        let (slots, functions) = binding_slots(img, method, seed);
        if slots.len() != 1 {
            fail.push(format!(
                "Lua binding {}: slots {:?} (functions {:?})",
                method, slots, functions
            ));
        } else {
            layout.insert(fieldname.into(), slots[0]);
            ev.push(format!(
                "Lua binding {} ({} function(s)) -> call [rdx+0x{:x}]",
                method,
                functions.len(),
                slots[0]
            ));
        }
    }
    if !fail.is_empty() {
        return (None, ev, fail);
    }

    let accessors = find_accessors(img);
    let by_va: HashMap<u64, &Accessor> = accessors
        .iter()
        .map(|(&rva, info)| (img.base + rva as u64, info))
        .collect();
    let Some(rdata) = img.section(".rdata") else {
        fail.push("no .rdata section".to_string());
        return (None, ev, fail);
    };
    let lo = rdata.va;
    let hi = rdata.va + rdata.vsize;
    let handler_va = img.base + handler0 as u64;
    let mut tables = Vec::new();
    let mut rva = lo;
    while rva + 8 <= hi {
        if img.q(rva) == handler_va && rva >= DAMAGECONTROL_HANDLER0_SLOT {
            tables.push(rva - DAMAGECONTROL_HANDLER0_SLOT);
        }
        rva += 8;
    }
    let exact = tables
        .iter()
        .filter(|&&t| vtable_run_start(img, t + DAMAGECONTROL_HANDLER0_SLOT, lo) == t)
        .count();
    if tables.is_empty() || exact != tables.len() {
        fail.push(format!(
            "DamageControl vtables holding handler0 at +0x{:x}: {} found, {} at exact run starts",
            DAMAGECONTROL_HANDLER0_SLOT,
            tables.len(),
            exact
        ));
        return (None, ev, fail);
    }

    let mut codecs: HashMap<Option<(String, u8, u32, u32)>, usize> = HashMap::new();
    for fieldname in ["control_shield_slot", "control_overguard_slot"] {
        let slot = layout[fieldname];
        for &t in &tables {
            let entry = by_va
                .get(&img.q(t + slot))
                .map(|a| (a.op_dir.clone(), a.shift, a.rotate, a.key));
            *codecs.entry(entry).or_insert(0) += 1;
        }
    }
    if codecs.contains_key(&None) || codecs.len() != 1 {
        let sample_slot = layout["control_shield_slot"];
        let sample_va = img.q(tables[0] + sample_slot);
        let sample_rva = sample_va.saturating_sub(img.base) as usize;
        let sample_dis = img
            .decode(sample_rva, 0x30)
            .iter()
            .map(|i| format!("{} {}", i.mnemonic, i.op_str.replace(" + ", "+")))
            .collect::<Vec<_>>()
            .join(" | ");
        fail.push(format!(
            "shield/Overguard accessor codecs across {} DamageControl vtables: {:?} (sample shield accessor 0x{:x}: {})",
            tables.len(),
            codecs,
            sample_rva,
            sample_dis
        ));
        return (None, ev, fail);
    }
    let (int_op_dir, int_shift, rotate, key) = codecs.keys().next().unwrap().clone().unwrap();

    let health_slot = layout["target_health_slot"];
    let mut health: HashMap<(String, u8, u32, u32), usize> = HashMap::new();
    let mut rva = lo;
    while rva + 8 <= hi {
        if let Some(info) = by_va.get(&img.q(rva)) {
            if rva - vtable_run_start(img, rva, lo) == health_slot {
                *health
                    .entry((info.op_dir.clone(), info.shift, info.rotate, info.key))
                    .or_insert(0) += 1;
            }
        }
        rva += 8;
    }
    let int_tuple = (int_op_dir.clone(), int_shift, rotate, key);
    if health.len() != 1 || !health.contains_key(&int_tuple) {
        fail.push(format!(
            "health-slot accessors {:?} not all on the shield/Overguard codec",
            health
        ));
        return (None, ev, fail);
    }

    let total_health: usize = health.values().sum();
    ev.push(format!(
        "{} DamageControl vtables, shield/Overguard accessors {}Sar{}({}/0x{:08x}); {} vtables with an accessor at health +0x{:x}",
        tables.len(),
        int_op_dir,
        int_shift,
        rotate,
        key,
        total_health,
        health_slot
    ));

    // U45+ DamagePacket (`packet_value == 0x70`) carries source avatar (`0x60`), weapon/ability (`0x290`), and procType (`0x28c`).
    if layout.get("packet_value").copied() == Some(0x70) {
        layout.entry("packet_source".to_string()).or_insert(0x60);
        layout.entry("packet_source_object".to_string()).or_insert(0x290);
        layout.entry("packet_source_proc".to_string()).or_insert(0x28c);
    }

    let reg = EngineDamageReg {
        label: String::new(),
        digests: Vec::new(),
        handlers,
        evaluator,
        integer_codec: Codec {
            rotate,
            key,
            op_dir: int_op_dir,
            shift: int_shift,
        },
        float_codec,
        layout,
    };
    (Some(reg), ev, Vec::new())
}

fn format_codec_cpp(c: &Codec) -> String {
    if matches!(c.op_dir.as_str(), "RolXor" | "RorXor" | "RolAddSub" | "RorAddSub")
        && (c.shift == 3 || c.shift == 4)
    {
        format!("{{{}, 0x{:08x}, CodecKind::{}Sar{}}},", c.rotate, c.key, c.op_dir, c.shift)
    } else {
        format!("{{{}, 0x{:08x}, CodecKind::{}, {}}},", c.rotate, c.key, c.op_dir, c.shift)
    }
}

pub fn compare(prev: &EngineDamageReg, new: &EngineDamageReg) -> Vec<String> {
    let mut out = Vec::new();
    if prev.handlers != new.handlers {
        let s = prev
            .handlers
            .iter()
            .zip(new.handlers.iter())
            .map(|(a, b)| format!("0x{:x}->0x{:x}", a, b))
            .collect::<Vec<_>>()
            .join(" ");
        out.push(format!("handlers {}", s));
    }
    if prev.evaluator != new.evaluator {
        out.push(format!("evaluator 0x{:x}->0x{:x}", prev.evaluator, new.evaluator));
    }
    if prev.integer_codec != new.integer_codec {
        out.push(format!(
            "integer_codec {}Sar{}({}/0x{:08x}) -> {}Sar{}({}/0x{:08x})",
            prev.integer_codec.op_dir,
            prev.integer_codec.shift,
            prev.integer_codec.rotate,
            prev.integer_codec.key,
            new.integer_codec.op_dir,
            new.integer_codec.shift,
            new.integer_codec.rotate,
            new.integer_codec.key
        ));
    }
    if prev.float_codec != new.float_codec {
        out.push(format!(
            "float_codec {}Sar{}({}/0x{:08x}) -> {}Sar{}({}/0x{:08x})",
            prev.float_codec.op_dir,
            prev.float_codec.shift,
            prev.float_codec.rotate,
            prev.float_codec.key,
            new.float_codec.op_dir,
            new.float_codec.shift,
            new.float_codec.rotate,
            new.float_codec.key
        ));
    }
    for k in ED_LAYOUT {
        if prev.layout.get(k) != new.layout.get(k) {
            out.push(format!(
                "layout.{} 0x{:x}->0x{:x}",
                k,
                prev.layout.get(k).copied().unwrap_or(0),
                new.layout.get(k).copied().unwrap_or(0)
            ));
        }
    }
    out
}

pub fn row_cpp(label: &str, digests: &[String], reg: &EngineDamageReg) -> String {
    let d0 = digests.first().map(|s| s.as_str()).unwrap_or("");
    let d1 = digests.get(1).map(|s| s.as_str()).unwrap_or("");
    let digest_text = if d1.is_empty() {
        format!("{{\"{}\", \"\"}}", d0)
    } else {
        format!("{{\"{}\",\n         \"{}\"}}", d0, d1)
    };
    let mut lines = vec![
        "    {".to_string(),
        format!("        \"{}\",", label),
        format!("        {},", digest_text),
        format!(
            "        {{0x{:x}, 0x{:x}, 0x{:x}}},",
            reg.handlers[0], reg.handlers[1], reg.handlers[2]
        ),
        format!("        0x{:x},", reg.evaluator),
        format!("        {}", format_codec_cpp(&reg.integer_codec)),
        format!("        {}", format_codec_cpp(&reg.float_codec)),
        "        {".to_string(),
    ];
    for k in ED_LAYOUT {
        let v = reg.layout.get(k).copied().unwrap_or(0);
        lines.push(format!("            0x{:02x},", v));
    }
    for k in ED_LAYOUT_OPT {
        if let Some(&v) = reg.layout.get(k) {
            lines.push(format!("            0x{:02x},", v));
        }
    }
    lines.push("        },".to_string());
    lines.push("    },".to_string());
    lines.join("\n")
}
