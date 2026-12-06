use iced_x86::{Decoder, DecoderOptions, Instruction, Mnemonic, OpKind, Register};
use std::collections::HashMap;
use std::env;
use std::fs;
use std::process;

const SIG_STR: &str = "41 B1 03 48 8D 55 ? 45 33 C0 48 8D 8D ? ? ? ? E8";

struct Section {
    virtual_address: usize,
    virtual_size: usize,
    characteristics: u32,
}

struct PeImage {
    base: u64,
    image: Vec<u8>,
    sections: Vec<Section>,
    exception_rva: usize,
    exception_size: usize,
}

impl PeImage {
    fn load(path: &str) -> Result<Self, String> {
        let raw = fs::read(path).map_err(|e| format!("Failed reading {path}: {e}"))?;
        if raw.len() < 0x100 || &raw[0..2] != b"MZ" {
            return Err("Not a valid MZ/PE file".into());
        }
        let pe_off = read_u32(&raw, 0x3C) as usize;
        if pe_off + 0x18 > raw.len() || &raw[pe_off..pe_off + 4] != b"PE\0\0" {
            return Err("Invalid PE header".into());
        }
        let num_sections = read_u16(&raw, pe_off + 6) as usize;
        let opt_size = read_u16(&raw, pe_off + 20) as usize;
        let opt_off = pe_off + 24;
        if opt_off + opt_size > raw.len() {
            return Err("Truncated PE optional header".into());
        }
        let magic = read_u16(&raw, opt_off);
        if magic != 0x20B {
            return Err(format!("Expected PE32+ (0x20b), got {magic:#x}"));
        }
        let base = read_u64(&raw, opt_off + 24);
        let size_of_image = read_u32(&raw, opt_off + 56) as usize;
        let size_of_headers = read_u32(&raw, opt_off + 60) as usize;
        let exception_rva = read_u32(&raw, opt_off + 112 + 3 * 8) as usize;
        let exception_size = read_u32(&raw, opt_off + 112 + 3 * 8 + 4) as usize;

        let mut image = vec![0u8; size_of_image];
        let hdr_copy = size_of_headers.min(raw.len()).min(image.len());
        image[..hdr_copy].copy_from_slice(&raw[..hdr_copy]);

        let sec_table = opt_off + opt_size;
        let mut sections = Vec::with_capacity(num_sections);
        for i in 0..num_sections {
            let s = sec_table + i * 40;
            if s + 40 > raw.len() {
                break;
            }
            let virtual_size = read_u32(&raw, s + 8) as usize;
            let virtual_address = read_u32(&raw, s + 12) as usize;
            let raw_size = read_u32(&raw, s + 16) as usize;
            let raw_ptr = read_u32(&raw, s + 20) as usize;
            let characteristics = read_u32(&raw, s + 36);
            if raw_size > 0 && raw_ptr < raw.len() && virtual_address < image.len() {
                let copy_len = raw_size
                    .min(raw.len() - raw_ptr)
                    .min(image.len() - virtual_address);
                image[virtual_address..virtual_address + copy_len]
                    .copy_from_slice(&raw[raw_ptr..raw_ptr + copy_len]);
            }
            sections.push(Section {
                virtual_address,
                virtual_size,
                characteristics,
            });
        }

        Ok(Self {
            base,
            image,
            sections,
            exception_rva,
            exception_size,
        })
    }

    fn u64_at(&self, va: u64) -> u64 {
        let o = (va - self.base) as usize;
        read_u64(&self.image, o)
    }

    fn cstr_at(&self, va: u64) -> String {
        let o = (va - self.base) as usize;
        let end = self.image[o..]
            .iter()
            .position(|&b| b == 0)
            .map(|p| o + p)
            .unwrap_or(self.image.len());
        self.image[o..end].iter().map(|&b| b as char).collect()
    }

    fn in_text(&self, va: u64) -> bool {
        self.sections.iter().any(|s| {
            (s.characteristics & 0x2000_0000) != 0
                && va >= self.base + s.virtual_address as u64
                && va < self.base + (s.virtual_address + s.virtual_size) as u64
        })
    }

    fn dis(&self, va: u64, count: usize) -> Vec<Instruction> {
        let o = (va - self.base) as usize;
        let end = (o + count * 15).min(self.image.len());
        let mut decoder = Decoder::with_ip(64, &self.image[o..end], va, DecoderOptions::NONE);
        let mut out = Vec::with_capacity(count);
        while decoder.can_decode() && out.len() < count {
            out.push(decoder.decode());
        }
        out
    }

    fn find_function_begin(&self, rva: u32) -> Option<u64> {
        let count = self.exception_size / 12;
        for i in 0..count {
            let o = self.exception_rva + i * 12;
            let begin = read_u32(&self.image, o);
            let end = read_u32(&self.image, o + 4);
            if begin <= rva && rva < end {
                return Some(self.base + begin as u64);
            }
        }
        None
    }
}

fn read_u16(b: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([b[o], b[o + 1]])
}

fn read_u32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

fn read_i32(b: &[u8], o: usize) -> i32 {
    i32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}

fn read_u64(b: &[u8], o: usize) -> u64 {
    u64::from_le_bytes([
        b[o],
        b[o + 1],
        b[o + 2],
        b[o + 3],
        b[o + 4],
        b[o + 5],
        b[o + 6],
        b[o + 7],
    ])
}

fn normalise(raw: &str) -> String {
    let mut start = 0usize;
    for (i, c) in raw.char_indices() {
        if c == '.' || c == '>' {
            start = i + c.len_utf8();
        }
    }
    let name = &raw[start..];
    let bytes = name.as_bytes();
    if bytes.len() >= 2
        && matches!(bytes[0], b'm' | b's' | b'g')
        && bytes[1].is_ascii_uppercase()
    {
        name[1..].to_string()
    } else {
        name.to_string()
    }
}

fn slot_type(slot: u64) -> &'static str {
    match slot {
        0xc0 => "float",
        0xd0 => "bool",
        0x108 | 0x110 => "int",
        0x120 => "symbol",
        _ => "other",
    }
}

fn parse_sig(sig: &str) -> Vec<Option<u8>> {
    sig.split_whitespace()
        .map(|tok| {
            if tok == "?" {
                None
            } else {
                Some(u8::from_str_radix(tok, 16).unwrap())
            }
        })
        .collect()
}

fn scan_sig(hay: &[u8], pat: &[Option<u8>]) -> Vec<usize> {
    let mut out = Vec::new();
    if pat.is_empty() || hay.len() < pat.len() {
        return out;
    }
    let first = pat[0];
    let limit = hay.len() - pat.len();
    for i in 0..=limit {
        if let Some(b0) = first {
            if hay[i] != b0 {
                continue;
            }
        }
        let mut ok = true;
        for (j, &p) in pat.iter().enumerate().skip(1) {
            if let Some(b) = p {
                if hay[i + j] != b {
                    ok = false;
                    break;
                }
            }
        }
        if ok {
            out.push(i);
        }
    }
    out
}

fn find_bytes(hay: &[u8], needle: &[u8]) -> Option<usize> {
    hay.windows(needle.len()).position(|w| w == needle)
}

fn direct_call_target(i: &Instruction) -> Option<u64> {
    if i.mnemonic() == Mnemonic::Call
        && matches!(i.op0_kind(), OpKind::NearBranch64 | OpKind::NearBranch32)
    {
        Some(i.near_branch_target())
    } else {
        None
    }
}

fn rax_slot_call(i: &Instruction) -> Option<u64> {
    if i.mnemonic() == Mnemonic::Call
        && i.op0_kind() == OpKind::Memory
        && i.memory_base() == Register::RAX
        && i.memory_index() == Register::None
    {
        Some(i.memory_displacement64())
    } else {
        None
    }
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        eprintln!("Usage: verify-object-reflection-exe-rs <client.exe> \"<RESOLVED line>\"");
        process::exit(2);
    }
    let exe = &args[1];
    let resolved_line = &args[2];

    let mut want: HashMap<String, u64> = HashMap::new();
    for tok in resolved_line.split_whitespace() {
        if tok.starts_with("image=") {
            continue;
        }
        if let Some((k, v)) = tok.split_once('=') {
            if let Some(hex) = v.strip_prefix("0x").or_else(|| v.strip_prefix("0X")) {
                if let Ok(val) = u64::from_str_radix(hex, 16) {
                    want.insert(k.to_string(), val);
                }
            }
        }
    }

    let pe = match PeImage::load(exe) {
        Ok(p) => p,
        Err(e) => {
            eprintln!("FAIL\tload PE: {e}");
            process::exit(1);
        }
    };

    let mut failures: Vec<String> = Vec::new();
    let mut check = |cond: bool, msg: String| {
        println!("{}\t{msg}", if cond { "PASS" } else { "FAIL" });
        if !cond {
            failures.push(msg);
        }
    };

    // 1. Reader chain from the signature.
    let pat = parse_sig(SIG_STR);
    let mut sites = Vec::new();
    for s in &pe.sections {
        if (s.characteristics & 0x2000_0000) == 0 {
            continue;
        }
        let end = (s.virtual_address + s.virtual_size).min(pe.image.len());
        for off in scan_sig(&pe.image[s.virtual_address..end], &pat) {
            sites.push(pe.base + (s.virtual_address + off) as u64);
        }
    }
    check(sites.len() == 1, format!("metadata site unique ({})", sites.len()));
    let site = sites[0];
    let window = pe.dis(site - 0x40, 60);
    let reader_ctor = window
        .iter()
        .filter(|i| i.ip() < site)
        .filter_map(direct_call_target)
        .last()
        .expect("reader_ctor call");
    let text_load = window
        .iter()
        .filter(|i| i.ip() > site)
        .filter_map(direct_call_target)
        .next()
        .expect("text_load call");
    let after: Vec<&Instruction> = window.iter().filter(|i| i.ip() > site).collect();
    let lock_idx = after
        .iter()
        .position(|i| {
            i.mnemonic() == Mnemonic::Mov
                && i.op0_kind() == OpKind::Register
                && i.op0_register() == Register::R8L
                && i.op1_kind() == OpKind::Immediate8
                && i.immediate8() == 1
        })
        .expect("mov r8b, 1");
    let apply_call = after[lock_idx..]
        .iter()
        .copied()
        .find(|i| direct_call_target(i).is_some())
        .expect("ApplyArchive call");
    let apply_fn = direct_call_target(apply_call).unwrap();
    let reader_dtor = (1..after.len())
        .find_map(|idx| {
            let cur = after[idx];
            let prev = after[idx - 1];
            if cur.ip() > apply_call.ip()
                && prev.memory_base() == Register::RBP
                && prev.memory_displacement64() > 0
            {
                direct_call_target(cur)
            } else {
                None
            }
        })
        .expect("reader_dtor call");

    check(site == want["site"], format!("site matches C++ resolver {site:#x}"));
    check(reader_ctor == want["reader_ctor"], format!("reader ctor matches {reader_ctor:#x}"));
    check(text_load == want["text_load"], format!("text load matches {text_load:#x}"));
    check(apply_fn == want["apply"], format!("ApplyArchive matches {apply_fn:#x}"));
    check(reader_dtor == want["reader_dtor"], format!("reader dtor matches {reader_dtor:#x}"));

    let apply_body = pe.dis(apply_fn, 80);
    check(
        apply_body.iter().any(|i| rax_slot_call(i) == Some(0x50)),
        "ApplyArchive calls the object field-visit virtual (vtable +0x50)".to_string(),
    );

    // 2. Writer sequence at engine sites.
    let mut callers = Vec::new();
    for s in &pe.sections {
        if (s.characteristics & 0x2000_0000) == 0 {
            continue;
        }
        let lo = s.virtual_address;
        let end = (lo + s.virtual_size).min(pe.image.len());
        let blob = &pe.image[lo..end];
        for o in 0..blob.len().saturating_sub(4) {
            if blob[o] == 0xE8 {
                let rel = read_i32(blob, o + 1) as i64;
                let target = (pe.base + (lo + o + 5) as u64).wrapping_add(rel as u64);
                if target == apply_fn {
                    callers.push(pe.base + (lo + o) as u64);
                }
            }
        }
    }
    let mut agreeing = 0usize;
    let w_ctor = want["writer_ctor"];
    let w_begin = want["writer_begin"];
    let w_end = want["writer_end"];
    for c in callers {
        let before: Vec<u64> = pe
            .dis(c - 0x30, 24)
            .into_iter()
            .filter(|i| i.ip() < c)
            .filter_map(|i| direct_call_target(&i))
            .collect();
        let later = pe.dis(c, 6);
        let nxt: Vec<u64> = later
            .iter()
            .skip(1)
            .filter_map(direct_call_target)
            .collect();
        if before.len() >= 2
            && before[before.len() - 2] == w_ctor
            && before[before.len() - 1] == w_begin
            && nxt.first() == Some(&w_end)
        {
            agreeing += 1;
        }
    }
    check(
        agreeing >= 2,
        format!("writer ctor/begin/ApplyArchive/end agreed by {agreeing} engine sites"),
    );

    let wctor_insns = pe.dis(w_ctor, 30);
    let flags_off = want["writer_flags_offset"];
    let out_off = want["writer_output"];
    check(
        wctor_insns.iter().any(|i| {
            i.mnemonic() == Mnemonic::Mov
                && i.op0_kind() == OpKind::Memory
                && i.memory_base() == Register::RDI
                && i.memory_displacement64() == flags_off
                && i.op1_kind() == OpKind::Register
                && i.op1_register() == Register::EBX
        }),
        format!("writer ctor stores its flags at {flags_off:#x}"),
    );
    check(
        wctor_insns.iter().any(|i| {
            i.mnemonic() == Mnemonic::Mov
                && i.op0_kind() == OpKind::Memory
                && i.memory_base() == Register::RDI
                && i.memory_displacement64() == out_off + 0xf
                && i.op1_kind() == OpKind::Immediate16
                && i.immediate16() == 0xf
        }),
        format!("writer ctor initialises the output GameString at {out_off:#x}"),
    );

    // 3. Normaliser rule.
    let norm_insns = pe.dis(want["normaliser"], 60);
    check(
        norm_insns.iter().any(|i| {
            i.mnemonic() == Mnemonic::Mov
                && i.op0_register() == Register::RCX
                && i.op1_kind() == OpKind::Immediate64
                && i.immediate64() == 0xa000_0000_0000_0000
        }),
        "normaliser: movabs rcx, 0xa000000000000000".to_string(),
    );
    let imm8_checks: &[(Mnemonic, Register, u8, &str)] = &[
        (Mnemonic::Sub, Register::DL, 0x2e, "sub dl, 0x2e"),
        (Mnemonic::Test, Register::DL, 0xef, "test dl, 0xef"),
        (Mnemonic::Cmp, Register::DL, 0x6d, "cmp dl, 0x6d"),
        (Mnemonic::Cmp, Register::AL, 0x73, "cmp al, 0x73"),
        (Mnemonic::Cmp, Register::AL, 0x67, "cmp al, 0x67"),
        (Mnemonic::Cmp, Register::DL, 0x41, "cmp dl, 0x41"),
        (Mnemonic::Cmp, Register::DL, 0x5a, "cmp dl, 0x5a"),
    ];
    for &(mn, reg, imm, label) in imm8_checks {
        check(
            norm_insns.iter().any(|i| {
                i.mnemonic() == mn
                    && i.op0_kind() == OpKind::Register
                    && i.op0_register() == reg
                    && i.op1_kind() == OpKind::Immediate8
                    && i.immediate8() == imm
            }),
            format!("normaliser: {label}"),
        );
    }
    check(
        normalise("mHardMaxAICap") == "HardMaxAICap"
            && normalise("mbX") == "mbX"
            && normalise("this->mX") == "X",
        "normaliser rule as implemented by the C++ core".to_string(),
    );

    // 4. NpcAiDirector fields without addresses.
    let needle = find_bytes(&pe.image, b"mHardMaxAICap\0");
    check(needle.is_some(), "string mHardMaxAICap present".to_string());
    let string_va = pe.base + needle.unwrap() as u64;
    let string_va_bytes = string_va.to_le_bytes();

    let mut record: Option<u64> = None;
    for s in &pe.sections {
        if (s.characteristics & 0x8000_0000) == 0 {
            continue;
        }
        let lo = s.virtual_address;
        let end = (lo + s.virtual_size).min(pe.image.len());
        let blob = &pe.image[lo..end];
        let mut pos = 0usize;
        while let Some(rel) = find_bytes(&blob[pos..], &string_va_bytes) {
            let m = pos + rel;
            if m >= 8 && (read_u64(blob, m - 8) & 0xe000_0000_0000_0000) == 0xa000_0000_0000_0000 {
                record = Some(pe.base + (lo + m - 8) as u64);
            }
            pos = m + 1;
        }
    }
    check(record.is_some(), "name record for mHardMaxAICap".to_string());
    let record_va = record.unwrap();

    let mut xref: Option<u64> = None;
    'outer: for s in &pe.sections {
        if (s.characteristics & 0x2000_0000) == 0 {
            continue;
        }
        let lo = s.virtual_address;
        let end = (lo + s.virtual_size).min(pe.image.len());
        let blob = &pe.image[lo..end];
        for o in 0..blob.len().saturating_sub(6) {
            if blob[o] == 0x48 && blob[o + 1] == 0x8D && blob[o + 2] == 0x15 {
                let rel = read_i32(blob, o + 3) as i64;
                let target = (pe.base + (lo + o + 7) as u64).wrapping_add(rel as u64);
                if target == record_va {
                    xref = Some(pe.base + (lo + o) as u64);
                    break 'outer;
                }
            }
        }
    }
    check(xref.is_some(), "field-visit code references the record".to_string());
    let rva = (xref.unwrap() - pe.base) as u32;
    let function = pe.find_function_begin(rva).expect("pdata function");

    let mut vtable: Option<u64> = None;
    'vsearch: for s in &pe.sections {
        if (s.characteristics & 0x2000_0000) != 0 || (s.characteristics & 0x8000_0000) != 0 {
            continue;
        }
        let lo = s.virtual_address;
        let end = (lo + s.virtual_size).min(pe.image.len());
        let blob = &pe.image[lo..end];
        for candidate in [function, function.wrapping_sub(0x10)] {
            let needle_bytes = candidate.to_le_bytes();
            let mut off = 0usize;
            while off + 8 <= blob.len() {
                if &blob[off..off + 8] == &needle_bytes {
                    vtable = Some(pe.base + (lo + off) as u64 - 0x50);
                    break 'vsearch;
                }
                off += 8;
            }
        }
    }
    check(
        vtable.is_some() && pe.in_text(pe.u64_at(vtable.unwrap() + 0x50)),
        "NpcAiDirector vtable found from the field-visit function".to_string(),
    );
    let vtable_va = vtable.unwrap();
    let visit = pe.u64_at(vtable_va + 0x50);

    let mut fields: Vec<(String, &'static str, u64)> = Vec::new();
    let mut name: Option<String> = None;
    let mut last_rip: u64 = 0;
    for i in pe.dis(visit, 3000) {
        if i.mnemonic() == Mnemonic::Ret {
            break;
        }
        if i.mnemonic() == Mnemonic::Lea
            && i.op0_kind() == OpKind::Register
            && i.op0_register() == Register::RDX
            && i.is_ip_rel_memory_operand()
        {
            last_rip = i.ip_rel_memory_address();
        }
        if let Some(slot) = rax_slot_call(&i) {
            if slot == 0x138 {
                name = Some(normalise(&pe.cstr_at(pe.u64_at(last_rip + 8))));
            } else if let Some(n) = name.take() {
                fields.push((n, slot_type(slot), slot));
            }
        } else if i.mnemonic() == Mnemonic::Call {
            if let Some(n) = name.take() {
                fields.push((n, "other", 0));
            }
        }
    }

    let lookup: HashMap<&str, &str> = fields.iter().map(|(n, t, _)| (n.as_str(), *t)).collect();
    println!(
        "INFO\tNpcAiDirector visit={visit:#x} vtable={vtable_va:#x} fields={}",
        fields.len()
    );
    check(
        fields.len() >= 40,
        format!("NpcAiDirector field count {} >= 40", fields.len()),
    );
    check(
        lookup.get("HardMaxAICap") == Some(&"int"),
        "HardMaxAICap is int (text key without the m prefix)".to_string(),
    );
    check(
        lookup.get("SpawnTimer") == Some(&"float"),
        "SpawnTimer is float".to_string(),
    );
    check(
        lookup.get("EventTimer") == Some(&"float"),
        "EventTimer is float".to_string(),
    );
    for (n, t, slot) in fields.iter().take(12) {
        println!("INFO\tfield {n} {t} slot={slot:#x}");
    }

    if !failures.is_empty() {
        println!("OBJECT REFLECTION EXE GATE FAIL failures={}", failures.len());
        process::exit(1);
    }
    println!("OBJECT REFLECTION EXE GATE PASS image={exe}");
}
