//! Read-only PE32+ image model and x86-64 iced-x86 decoder for renovice-native-update.

use iced_x86::{Decoder, DecoderOptions, Formatter, IntelFormatter, MemorySize, OpKind, Register};
use memchr::memchr;
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::fs;
use std::path::Path;
use std::sync::OnceLock;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Field {
    pub offset: usize,
    pub size: usize,
    pub kind: &'static str, // "rel" | "rip" | "absrva"
    pub target: u64,
    pub opsize: usize,
}

#[derive(Clone, Debug)]
pub struct Insn {
    pub rva: usize,
    pub size: usize,
    pub mnemonic: String,
    pub op_str: String,
    pub raw: Vec<u8>,
    pub fields: Vec<Field>,
}

#[derive(Clone, Debug)]
pub struct Section {
    pub name: String,
    pub va: usize,
    pub vsize: usize,
}

pub fn pattern_tokens(pattern: &str) -> Vec<Option<u8>> {
    pattern
        .split_whitespace()
        .map(|t| {
            if t == "?" || t == "??" {
                None
            } else {
                Some(u8::from_str_radix(t, 16).unwrap_or(0))
            }
        })
        .collect()
}

pub fn tokens_pattern(tokens: &[Option<u8>]) -> String {
    tokens
        .iter()
        .map(|t| match t {
            None => "?".to_string(),
            Some(b) => format!("{:02X}", b),
        })
        .collect::<Vec<_>>()
        .join(" ")
}

pub fn scan_bytes(haystack: &[u8], tokens: &[Option<u8>], limit: Option<usize>, start: usize, end: usize) -> Vec<usize> {
    let mut hits = Vec::new();
    let pat_len = tokens.len();
    let end = end.min(haystack.len());
    if pat_len == 0 || start + pat_len > end {
        return hits;
    }
    let anchor = tokens.iter().enumerate().find_map(|(i, t)| t.map(|b| (i, b)));
    match anchor {
        Some((a_idx, a_byte)) => {
            let mut pos = start;
            let max_start = end - pat_len;
            while pos <= max_start {
                let search_slice = &haystack[pos + a_idx..end - (pat_len - 1 - a_idx)];
                let Some(rel) = memchr(a_byte, search_slice) else {
                    break;
                };
                let cand = pos + rel;
                let mut ok = true;
                for (k, tok) in tokens.iter().enumerate() {
                    if let Some(b) = tok {
                        if haystack[cand + k] != *b {
                            ok = false;
                            break;
                        }
                    }
                }
                if ok {
                    hits.push(cand);
                    if let Some(lim) = limit {
                        if hits.len() >= lim {
                            break;
                        }
                    }
                }
                pos = cand + 1;
            }
        }
        None => {
            for cand in start..=end - pat_len {
                hits.push(cand);
                if let Some(lim) = limit {
                    if hits.len() >= lim {
                        break;
                    }
                }
            }
        }
    }
    hits
}

pub struct Image {
    pub path: String,
    pub file: Vec<u8>,
    pub sha256: String,
    pub base: u64,
    pub mem: Vec<u8>,
    pub size: usize,
    pub sections: Vec<Section>,
    pub data_dirs: [(usize, usize); 16],
    pub text: (usize, usize),
    functions_cache: OnceLock<Vec<(usize, usize)>>,
    imports_cache: OnceLock<HashMap<String, Vec<(Option<String>, usize)>>>,
    slot_names_cache: OnceLock<HashMap<usize, String>>,
    rel_index_cache: OnceLock<HashMap<usize, Vec<(usize, u8)>>>,
}

fn u16_le(d: &[u8], o: usize) -> u16 {
    u16::from_le_bytes([d[o], d[o + 1]])
}
fn u32_le(d: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([d[o], d[o + 1], d[o + 2], d[o + 3]])
}
fn i32_le(d: &[u8], o: usize) -> i32 {
    i32::from_le_bytes([d[o], d[o + 1], d[o + 2], d[o + 3]])
}
fn u64_le(d: &[u8], o: usize) -> u64 {
    u64::from_le_bytes([
        d[o], d[o + 1], d[o + 2], d[o + 3], d[o + 4], d[o + 5], d[o + 6], d[o + 7],
    ])
}

fn sha256_hex(bytes: &[u8]) -> String {
    let mut h = Sha256::new();
    h.update(bytes);
    let d = h.finalize();
    let mut s = String::with_capacity(64);
    for b in d {
        use std::fmt::Write;
        let _ = write!(&mut s, "{:02x}", b);
    }
    s
}

fn is_branch_mnemonic(mn: &str) -> bool {
    mn == "call"
        || mn == "jmp"
        || mn == "jrcxz"
        || mn == "jecxz"
        || mn.starts_with("loop")
        || (mn.starts_with('j') && mn.len() >= 2 && mn.len() <= 4 && mn.bytes().all(|b| b.is_ascii_lowercase()))
}

fn mem_op_size(ms: MemorySize) -> usize {
    let sz = ms.size();
    if sz > 0 { sz } else { 8 }
}

impl Image {
    pub fn from_bytes(data: Vec<u8>, path: String) -> Result<Self, String> {
        if data.len() < 0x40 {
            return Err("file too small for PE header".to_string());
        }
        let nt = u32_le(&data, 0x3C) as usize;
        if nt + 24 > data.len() || &data[nt..nt + 4] != b"PE\0\0" {
            return Err("not a PE image".to_string());
        }
        let num_sections = u16_le(&data, nt + 6) as usize;
        let opt_size = u16_le(&data, nt + 20) as usize;
        let opt = nt + 24;
        if opt + 112 + 128 > data.len() || u16_le(&data, opt) != 0x20B {
            return Err("not PE32+".to_string());
        }
        let base = u64_le(&data, opt + 24);
        let image_size = u32_le(&data, opt + 56) as usize;
        let headers = u32_le(&data, opt + 60) as usize;
        let mut mem = vec![0u8; image_size];
        let hdr_copy = headers.min(data.len()).min(image_size);
        mem[..hdr_copy].copy_from_slice(&data[..hdr_copy]);

        let mut sections = Vec::with_capacity(num_sections);
        for i in 0..num_sections {
            let h = opt + opt_size + i * 40;
            let name_bytes = &data[h..h + 8];
            let end_n = name_bytes.iter().position(|&b| b == 0).unwrap_or(8);
            let name = String::from_utf8_lossy(&name_bytes[..end_n]).into_owned();
            let vsize = u32_le(&data, h + 8) as usize;
            let va = u32_le(&data, h + 12) as usize;
            let rsize = u32_le(&data, h + 16) as usize;
            let roff = u32_le(&data, h + 20) as usize;
            let copy = if rsize < vsize || vsize == 0 { rsize } else { vsize };
            if copy > 0 && roff + copy <= data.len() && va + copy <= image_size {
                mem[va..va + copy].copy_from_slice(&data[roff..roff + copy]);
            }
            sections.push(Section {
                name,
                va,
                vsize,
            });
        }
        let mut data_dirs = [(0usize, 0usize); 16];
        for i in 0..16 {
            data_dirs[i] = (
                u32_le(&data, opt + 112 + 8 * i) as usize,
                u32_le(&data, opt + 116 + 8 * i) as usize,
            );
        }
        let text_sec = sections
            .iter()
            .find(|s| s.name == ".text")
            .ok_or("no .text section")?;
        let text = (text_sec.va, text_sec.va + text_sec.vsize);
        let sha256 = sha256_hex(&data);
        Ok(Self {
            path,
            file: data,
            sha256,
            base,
            mem,
            size: image_size,
            sections,
            data_dirs,
            text,
            functions_cache: OnceLock::new(),
            imports_cache: OnceLock::new(),
            slot_names_cache: OnceLock::new(),
            rel_index_cache: OnceLock::new(),
        })
    }

    pub fn load(path: &Path) -> Result<Self, String> {
        let data = fs::read(path).map_err(|e| format!("read {}: {}", path.display(), e))?;
        Self::from_bytes(data, path.to_string_lossy().into_owned())
    }

    pub fn section(&self, name: &str) -> Option<&Section> {
        self.sections.iter().find(|s| s.name == name)
    }

    pub fn section_of(&self, rva: usize) -> Option<&str> {
        for s in &self.sections {
            if rva >= s.va && rva < s.va + s.vsize.max(1) {
                return Some(&s.name);
            }
        }
        None
    }

    pub fn is_code(&self, rva: u64) -> bool {
        let lo = self.text.0 as u64;
        let hi = self.text.1 as u64;
        rva >= lo && rva < hi
    }

    pub fn functions(&self) -> &[(usize, usize)] {
        self.functions_cache.get_or_init(|| {
            let (rva, size) = self.data_dirs[3];
            let mut out = Vec::with_capacity(size / 12);
            if rva > 0 && rva + size <= self.mem.len() {
                for i in 0..(size / 12) {
                    let b = u32_le(&self.mem, rva + 12 * i) as usize;
                    let e = u32_le(&self.mem, rva + 12 * i + 4) as usize;
                    if b > 0 && e > b {
                        out.push((b, e));
                    }
                }
            }
            out.sort_unstable();
            out
        })
    }

    pub fn containing_function(&self, rva: usize) -> Option<(usize, usize)> {
        let funcs = self.functions();
        let idx = funcs.partition_point(|&(b, _)| b <= rva);
        if idx > 0 {
            let f = funcs[idx - 1];
            if rva >= f.0 && rva < f.1 {
                return Some(f);
            }
        }
        None
    }

    pub fn code_start_before(&self, rva: usize) -> usize {
        self.containing_function(rva).map(|(b, _)| b).unwrap_or(rva)
    }

    pub fn scan(&self, pattern: &str, limit: Option<usize>, start: usize, end: Option<usize>) -> Vec<usize> {
        let tokens = pattern_tokens(pattern);
        scan_bytes(&self.mem, &tokens, limit, start, end.unwrap_or(self.mem.len()))
    }

    pub fn scan_tokens(&self, tokens: &[Option<u8>], limit: Option<usize>) -> Vec<usize> {
        scan_bytes(&self.mem, tokens, limit, 0, self.mem.len())
    }

    pub fn scan_file(&self, pattern: &str) -> Vec<usize> {
        let tokens = pattern_tokens(pattern);
        scan_bytes(&self.file, &tokens, None, 0, self.file.len())
    }

    pub fn u32(&self, rva: usize) -> u32 {
        u32_le(&self.mem, rva)
    }

    pub fn q(&self, rva: usize) -> u64 {
        u64_le(&self.mem, rva)
    }

    pub fn rel32_target(&self, disp_rva: usize) -> usize {
        let rel = i32_le(&self.mem, disp_rva) as i64;
        ((disp_rva as i64) + 4 + rel) as usize
    }

    fn format_insn(instr: &iced_x86::Instruction) -> (String, String) {
        let mut fmt = IntelFormatter::new();
        fmt.options_mut().set_hex_prefix("0x");
        fmt.options_mut().set_hex_suffix("");
        fmt.options_mut().set_uppercase_hex(false);
        fmt.options_mut().set_space_after_operand_separator(true);
        fmt.options_mut().set_add_leading_zero_to_hex_numbers(false);
        let mut s = String::new();
        fmt.format(instr, &mut s);
        if let Some((mn, ops)) = s.split_once(' ') {
            (mn.to_string(), ops.trim().to_string())
        } else {
            (s, String::new())
        }
    }

    fn extract_fields(&self, instr: &iced_x86::Instruction, decoder: &Decoder, mn: &str) -> Vec<Field> {
        let mut fields = Vec::new();
        let offsets = decoder.get_constant_offsets(instr);
        if is_branch_mnemonic(mn)
            && offsets.has_immediate()
            && offsets.immediate_size() == 4
            && matches!(
                instr.op0_kind(),
                OpKind::NearBranch16 | OpKind::NearBranch32 | OpKind::NearBranch64
            )
        {
            fields.push(Field {
                offset: offsets.immediate_offset(),
                size: 4,
                kind: "rel",
                target: instr.near_branch_target(),
                opsize: 0,
            });
        }
        if offsets.has_displacement() && offsets.displacement_size() == 4 {
            for op_i in 0..instr.op_count() {
                if instr.op_kind(op_i) == OpKind::Memory {
                    let base = instr.memory_base();
                    let index = instr.memory_index();
                    let opsz = mem_op_size(instr.memory_size());
                    if base == Register::RIP {
                        fields.push(Field {
                            offset: offsets.displacement_offset(),
                            size: 4,
                            kind: "rip",
                            target: instr.ip_rel_memory_address(),
                            opsize: opsz,
                        });
                    } else if index != Register::None
                        && base != Register::RSP
                        && base != Register::RBP
                    {
                        let disp = instr.memory_displacement64();
                        if disp >= 0x1000 && (disp as usize) < self.size {
                            fields.push(Field {
                                offset: offsets.displacement_offset(),
                                size: 4,
                                kind: "absrva",
                                target: disp,
                                opsize: opsz,
                            });
                        }
                    }
                    break;
                }
            }
        }
        fields
    }

    pub fn decode(&self, rva: usize, size: usize) -> Vec<Insn> {
        let end = (rva + size + 16).min(self.mem.len());
        if rva >= self.mem.len() {
            return Vec::new();
        }
        let mut decoder = Decoder::with_ip(64, &self.mem[rva..end], rva as u64, DecoderOptions::NONE);
        let mut out = Vec::new();
        while decoder.can_decode() {
            let instr = decoder.decode();
            if instr.is_invalid() {
                break;
            }
            let addr = instr.ip() as usize;
            if addr >= rva + size {
                break;
            }
            let sz = instr.len();
            let (mn, ops) = Self::format_insn(&instr);
            let fields = self.extract_fields(&instr, &decoder, &mn);
            out.push(Insn {
                rva: addr,
                size: sz,
                mnemonic: mn,
                op_str: ops,
                raw: self.mem[addr..addr + sz].to_vec(),
                fields,
            });
        }
        out
    }

    pub fn instructions_covering(&self, rva: usize, length: usize) -> Option<Vec<Insn>> {
        let mut start = self.code_start_before(rva);
        if rva.saturating_sub(start) > 0x20000 {
            start = rva;
        }
        let mut out = Vec::new();
        let mut pos = start;
        while pos < rva + length {
            let end = (pos + 0x400).min(self.mem.len());
            if pos >= end {
                return None;
            }
            let mut decoder = Decoder::with_ip(64, &self.mem[pos..end], pos as u64, DecoderOptions::NONE);
            let mut progressed = false;
            while decoder.can_decode() {
                let instr = decoder.decode();
                if instr.is_invalid() {
                    break;
                }
                let addr = instr.ip() as usize;
                if addr >= rva + length {
                    break;
                }
                let sz = instr.len();
                if addr + sz > rva {
                    let (mn, ops) = Self::format_insn(&instr);
                    let fields = self.extract_fields(&instr, &decoder, &mn);
                    out.push(Insn {
                        rva: addr,
                        size: sz,
                        mnemonic: mn,
                        op_str: ops,
                        raw: self.mem[addr..addr + sz].to_vec(),
                        fields,
                    });
                }
                pos = addr + sz;
                progressed = true;
            }
            if !progressed {
                return None;
            }
        }
        if out.is_empty() || out[0].rva > rva {
            return None;
        }
        Some(out)
    }

    pub fn volatile_mask(&self, rva: usize, length: usize) -> Option<Vec<bool>> {
        let ins = self.instructions_covering(rva, length)?;
        let mut mask = vec![false; length];
        for i in &ins {
            for f in &i.fields {
                for k in 0..f.size {
                    let abs = i.rva + f.offset + k;
                    if abs >= rva && abs < rva + length {
                        mask[abs - rva] = true;
                    }
                }
            }
        }
        Some(mask)
    }

    fn cstr(&self, rva: usize) -> String {
        if rva >= self.mem.len() {
            return String::new();
        }
        let slice = &self.mem[rva..];
        let nul = memchr(0, slice).unwrap_or(slice.len());
        String::from_utf8_lossy(&slice[..nul]).into_owned()
    }

    pub fn imports(&self) -> &HashMap<String, Vec<(Option<String>, usize)>> {
        self.imports_cache.get_or_init(|| {
            let (rva, _size) = self.data_dirs[1];
            let mut out: HashMap<String, Vec<(Option<String>, usize)>> = HashMap::new();
            if rva == 0 {
                return out;
            }
            let mut off = rva;
            while off + 20 <= self.mem.len() {
                let ilt = u32_le(&self.mem, off) as usize;
                let name_rva = u32_le(&self.mem, off + 12) as usize;
                let iat = u32_le(&self.mem, off + 16) as usize;
                if ilt == 0 && name_rva == 0 && iat == 0 {
                    break;
                }
                let dll = self.cstr(name_rva);
                let entries = out.entry(dll).or_default();
                let table = if ilt != 0 { ilt } else { iat };
                let mut k = 0usize;
                while table + 8 * k + 8 <= self.mem.len() {
                    let thunk = u64_le(&self.mem, table + 8 * k);
                    if thunk == 0 {
                        break;
                    }
                    let fn_name = if (thunk & (1u64 << 63)) != 0 {
                        None
                    } else {
                        Some(self.cstr(((thunk & 0x7FFF_FFFF) as usize) + 2))
                    };
                    entries.push((fn_name, iat + 8 * k));
                    k += 1;
                }
                off += 20;
            }
            out
        })
    }

    pub fn import_slot(&self, dll: &str, function: &str) -> usize {
        let mut slots = Vec::new();
        for (name, entries) in self.imports() {
            if name.eq_ignore_ascii_case(dll) {
                for (fn_name, slot) in entries {
                    if fn_name.as_deref() == Some(function) {
                        slots.push(*slot);
                    }
                }
            }
        }
        if slots.len() == 1 { slots[0] } else { 0 }
    }

    pub fn import_name_at(&self, slot: usize) -> Option<&str> {
        let map = self.slot_names_cache.get_or_init(|| {
            let mut m = HashMap::new();
            for (dll, entries) in self.imports() {
                let dll_l = dll.to_lowercase();
                for (fn_name, s) in entries {
                    let fname = fn_name.as_deref().unwrap_or("None");
                    m.insert(*s, format!("{}!{}", dll_l, fname));
                }
            }
            m
        });
        map.get(&slot).map(|s| s.as_str())
    }

    pub fn rel_index(&self) -> &HashMap<usize, Vec<(usize, u8)>> {
        self.rel_index_cache.get_or_init(|| {
            let mut idx: HashMap<usize, Vec<(usize, u8)>> = HashMap::new();
            let (lo, hi) = self.text;
            let mem = &self.mem;
            for j in lo..hi.saturating_sub(5) {
                let op = mem[j];
                if op == 0xE8 || op == 0xE9 {
                    let rel = i32_le(mem, j + 1) as i64;
                    let t = (j as i64) + 5 + rel;
                    if t >= lo as i64 && t < hi as i64 {
                        idx.entry(t as usize).or_default().push((j, op));
                    }
                }
            }
            idx
        })
    }

    pub fn callers(&self, target: usize) -> Vec<usize> {
        let mut out: Vec<usize> = self
            .rel_index()
            .get(&target)
            .map(|v| v.iter().filter(|&&(_, op)| op == 0xE8).map(|&(s, _)| s).collect())
            .unwrap_or_default();
        out.sort_unstable();
        out
    }

    pub fn jumpers(&self, target: usize) -> Vec<usize> {
        let mut out: Vec<usize> = self
            .rel_index()
            .get(&target)
            .map(|v| v.iter().filter(|&&(_, op)| op == 0xE9).map(|&(s, _)| s).collect())
            .unwrap_or_default();
        out.sort_unstable();
        out
    }

    pub fn lea_refs(&self, target: usize) -> Vec<usize> {
        let (lo, hi) = self.text;
        let mem = &self.mem;
        let mut res = Vec::new();
        for j in lo..hi.saturating_sub(7) {
            let b0 = mem[j];
            if (b0 == 0x48 || b0 == 0x4C)
                && mem[j + 1] == 0x8D
                && (mem[j + 2] & 0xC7) == 0x05
            {
                let rel = i32_le(mem, j + 3) as i64;
                if (j as i64) + 7 + rel == target as i64 {
                    res.push(j);
                }
            }
        }
        res
    }

    pub fn qword_refs(&self, target: usize) -> Vec<usize> {
        let needle = (self.base + target as u64).to_le_bytes();
        let tokens: Vec<Option<u8>> = needle.iter().map(|&b| Some(b)).collect();
        scan_bytes(&self.mem, &tokens, None, 0, self.mem.len())
    }

    pub fn product_version(&self) -> Option<String> {
        let mut key: Vec<u8> = "ProductVersion"
            .encode_utf16()
            .flat_map(|u| u.to_le_bytes())
            .collect();
        key.extend_from_slice(&[0, 0]);
        let (rva, size) = self.data_dirs[2];
        let blob = if rva > 0 && rva + size <= self.mem.len() {
            &self.mem[rva..rva + size]
        } else {
            &self.file[..]
        };
        let pos = blob.windows(key.len()).position(|w| w == key.as_slice())?;
        let mut j = pos + key.len();
        if rva > 0 {
            let rem = j % 4;
            if rem != 0 {
                j += 4 - rem;
            }
        }
        while j + 2 <= blob.len() && blob[j] == 0 && blob[j + 1] == 0 {
            j += 2;
        }
        let mut end = j;
        while end + 2 <= blob.len() {
            if blob[end] == 0 && blob[end + 1] == 0 {
                break;
            }
            end += 2;
        }
        if end >= blob.len() {
            return None;
        }
        let u16s: Vec<u16> = blob[j..end]
            .chunks_exact(2)
            .map(|c| u16::from_le_bytes([c[0], c[1]]))
            .collect();
        Some(String::from_utf16_lossy(&u16s))
    }
}
