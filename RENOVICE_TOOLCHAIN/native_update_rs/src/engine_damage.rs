//! ENGINE_DAMAGE registration derived from game code from scratch.

use crate::image::{scan_bytes, Image};
use crate::source::{name_hash, Codec, EngineDamageReg, ED_LAYOUT};
use regex::Regex;
use std::collections::{BTreeMap, BTreeSet, HashMap};

const DAMAGECONTROL_HANDLER0_SLOT: usize = 0xF8;

struct Accessor {
    rotate: u32,
    key: u32,
}

fn find_accessors(img: &Image) -> HashMap<usize, Accessor> {
    // 48 81 c1 ?? ?? ?? ?? 8b 01 c1 c0 ?? 48 c1 f9 03 33 c1 35 ?? ?? ?? ?? c3
    let pat: Vec<Option<u8>> = vec![
        Some(0x48), Some(0x81), Some(0xC1), None, None, None, None,
        Some(0x8B), Some(0x01), Some(0xC1), Some(0xC0), None,
        Some(0x48), Some(0xC1), Some(0xF9), Some(0x03), Some(0x33), Some(0xC1), Some(0x35),
        None, None, None, None, Some(0xC3),
    ];
    let mut found = HashMap::new();
    for pos in scan_bytes(&img.mem, &pat, None, img.text.0, img.text.1) {
        let rotate = img.mem[pos + 11] as u32;
        let key = img.u32(pos + 19);
        found.insert(pos, Accessor { rotate, key });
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
    let re_call = Regex::new(r"^qword ptr \[rdx\+0x([0-9a-f]+)\]$").unwrap();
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

    let mut roles = BTreeSet::new();
    for (_, mn, op) in text.iter().take(24) {
        if mn == "mov" && (op == "r12, rcx" || op == "r14, rdx") {
            roles.insert(op.as_str());
        }
    }
    if roles.len() != 2 {
        fail.push(format!(
            "handler0 0x{:x}: register roles {:?} (expected r12=control, r14=packet)",
            handler0, roles
        ));
    }

    let re_target = Regex::new(r"^rcx, qword ptr \[r12\+0x([0-9a-f]+)\]$").unwrap();
    let re_lea = Regex::new(r"^rcx, \[r14\+0x([0-9a-f]+)\]$").unwrap();
    let re_movups = Regex::new(r"^xmm\d+, xmmword ptr \[r14(?:\+0x([0-9a-f]+))?\]$").unwrap();

    let mut targets = BTreeSet::new();
    for k in 0..text.len().saturating_sub(2) {
        if text[k].1 == "mov" {
            if let Some(cap) = re_target.captures(&text[k].2) {
                let has_vcall = text[k + 1..text.len().min(k + 3)]
                    .iter()
                    .any(|t| t.1 == "call" && t.2.starts_with("qword ptr [rax+"));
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

    let re_eval = Regex::new(
        r"^movzx r8d, byte ptr \[rcx\+0x([0-9a-f]+)\] \| mov rdx, rcx \| test r8b, (?:0x)?([0-9a-f]+) \| je [^|]+ \| movss xmm0, dword ptr \[rcx\+0x([0-9a-f]+)\] \| ret \| movss xmm1, dword ptr \[rcx\+0x1c\] \| test r8b, (?:0x)?([0-9a-f]+) \| je [^|]+ \| movss xmm0, dword ptr \[rcx\+0x([0-9a-f]+)\] \| addss xmm0, dword ptr \[rcx\+0x([0-9a-f]+)\] \| jmp [^|]+ \| lea rax, \[rcx\+0x([0-9a-f]+)\] \| mov ecx, dword ptr \[rcx\+0x([0-9a-f]+)\] \| rol ecx, (?:0x)?([0-9a-f]+) \| sar rax, (?:0x)?3 \| xor ecx, eax \| xor ecx, (?:0x)?([0-9a-f]+) \| movd xmm0, ecx \| addss xmm0, dword ptr \[rdx\+0x([0-9a-f]+)\]",
    )
    .unwrap();

    let Some(m) = re_eval.captures(&joined) else {
        fail.push(format!("evaluator 0x{:x}: shape not recognized", evaluator));
        return (None, ev, fail);
    };
    let mut v = [0u32; 11];
    for idx in 0..11 {
        let s = &m[idx + 1];
        v[idx] = u32::from_str_radix(s, 16).unwrap_or(0);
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
    };
    ev.push(format!(
        "evaluator: float codec rol{}/0x{:08x}, flags +0x{:x} override 0x{:x}->+0x{:x} cached 0x{:x}->+0x{:x} encoded +0x{:x} addition +0x{:x}",
        v[8], v[9], v[0], v[1], v[2], v[3], v[4], v[6], v[5]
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

    let mut codecs: HashMap<Option<(u32, u32)>, usize> = HashMap::new();
    for fieldname in ["control_shield_slot", "control_overguard_slot"] {
        let slot = layout[fieldname];
        for &t in &tables {
            let entry = by_va.get(&img.q(t + slot)).map(|a| (a.rotate, a.key));
            *codecs.entry(entry).or_insert(0) += 1;
        }
    }
    if codecs.contains_key(&None) || codecs.len() != 1 {
        fail.push(format!(
            "shield/Overguard accessor codecs across {} DamageControl vtables: {:?} (expected one codec)",
            tables.len(),
            codecs
        ));
        return (None, ev, fail);
    }
    let (rotate, key) = codecs.keys().next().unwrap().unwrap();

    let health_slot = layout["target_health_slot"];
    let mut health: HashMap<(u32, u32), usize> = HashMap::new();
    let mut rva = lo;
    while rva + 8 <= hi {
        if let Some(info) = by_va.get(&img.q(rva)) {
            if rva - vtable_run_start(img, rva, lo) == health_slot {
                *health.entry((info.rotate, info.key)).or_insert(0) += 1;
            }
        }
        rva += 8;
    }
    if health.len() != 1 || !health.contains_key(&(rotate, key)) {
        fail.push(format!(
            "health-slot accessors {:?} not all on the shield/Overguard codec",
            health
        ));
        return (None, ev, fail);
    }

    let total_health: usize = health.values().sum();
    ev.push(format!(
        "{} DamageControl vtables, shield/Overguard accessors rol{}/0x{:08x}; {} vtables with an accessor at health +0x{:x}",
        tables.len(),
        rotate,
        key,
        total_health,
        health_slot
    ));

    let reg = EngineDamageReg {
        label: String::new(),
        digests: Vec::new(),
        handlers,
        evaluator,
        integer_codec: Codec { rotate, key },
        float_codec,
        layout,
    };
    (Some(reg), ev, Vec::new())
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
            "integer_codec rol{}/0x{:08x} -> rol{}/0x{:08x}",
            prev.integer_codec.rotate, prev.integer_codec.key, new.integer_codec.rotate, new.integer_codec.key
        ));
    }
    if prev.float_codec != new.float_codec {
        out.push(format!(
            "float_codec rol{}/0x{:08x} -> rol{}/0x{:08x}",
            prev.float_codec.rotate, prev.float_codec.key, new.float_codec.rotate, new.float_codec.key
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
        format!(
            "        {{{}, 0x{:08x}}},",
            reg.integer_codec.rotate, reg.integer_codec.key
        ),
        format!(
            "        {{{}, 0x{:08x}}},",
            reg.float_codec.rotate, reg.float_codec.key
        ),
        "        {".to_string(),
    ];
    for k in ED_LAYOUT {
        let v = reg.layout.get(k).copied().unwrap_or(0);
        lines.push(format!("            0x{:02x},", v));
    }
    lines.push("        },".to_string());
    lines.push("    },".to_string());
    lines.join("\n")
}
