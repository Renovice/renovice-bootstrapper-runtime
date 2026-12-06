//! Identity-preserving relocation of a byte span from reference image to new image.

use crate::image::{tokens_pattern, Field, Image, Insn};
use std::collections::{HashMap, HashSet};

const CODE_FINGERPRINT_BYTES: usize = 32;

#[derive(Clone, Debug, PartialEq, Eq)]
enum Identity {
    AbsRva(i64),
    Import(String),
    StringLit(Vec<u8>),
    RdataAddress,
    RdataCodePointer,
    Rdata(Vec<u8>),
    Code(Option<Vec<(String, Vec<u8>)>>),
    Data(String),
    Other(String),
}

impl Identity {
    fn tag(&self) -> &'static str {
        match self {
            Identity::AbsRva(_) => "absrva",
            Identity::Import(_) => "import",
            Identity::StringLit(_) => "string",
            Identity::RdataAddress => "rdata-address",
            Identity::RdataCodePointer => "rdata-code-pointer",
            Identity::Rdata(_) => "rdata",
            Identity::Code(_) => "code",
            Identity::Data(_) => "data",
            Identity::Other(_) => "other",
        }
    }
}

#[derive(Clone, Debug)]
pub struct Located {
    pub status: String,
    pub rva: Option<usize>,
    pub length: usize,
    pub strategy: String,
    pub evidence: Vec<String>,
    pub candidates: Vec<usize>,
    pub diffs: Vec<String>,
}

pub struct Relocator<'a> {
    pub ref_img: &'a Image,
    pub new_img: &'a Image,
}

impl<'a> Relocator<'a> {
    pub fn new(ref_img: &'a Image, new_img: &'a Image) -> Self {
        Self { ref_img, new_img }
    }

    fn code_fingerprint(img: &Image, rva: usize) -> Vec<(String, Vec<u8>)> {
        img.decode(rva, CODE_FINGERPRINT_BYTES)
            .into_iter()
            .map(|i| {
                let mut raw = i.raw;
                for f in &i.fields {
                    for b in &mut raw[f.offset..f.offset + f.size] {
                        *b = 0;
                    }
                }
                (i.mnemonic, raw)
            })
            .collect()
    }

    fn identity(img: &Image, insn: &Insn, f: &Field, deep: bool) -> Identity {
        let t = f.target as usize;
        if f.kind == "absrva" {
            return Identity::AbsRva(t as i64 - insn.rva as i64);
        }
        let sec = img.section_of(t).unwrap_or("");
        if f.kind == "rip" && sec == ".rdata" {
            if let Some(name) = img.import_name_at(t) {
                return Identity::Import(name.to_string());
            }
            if insn.mnemonic == "lea" {
                let end = (t + 64).min(img.mem.len());
                let slice = &img.mem[t..end];
                let nul = slice.iter().position(|&b| b == 0).unwrap_or(slice.len());
                let s = &slice[..nul];
                if s.len() >= 2 && s.iter().all(|&c| (32..127).contains(&c)) {
                    return Identity::StringLit(s.to_vec());
                }
                return Identity::RdataAddress;
            }
            let n = f.opsize.clamp(1, 16);
            let end = (t + n).min(img.mem.len());
            let raw = &img.mem[t..end];
            if n == 8 && raw.len() == 8 {
                let qv = u64::from_le_bytes(raw.try_into().unwrap());
                if qv >= img.base && img.is_code(qv - img.base) {
                    return Identity::RdataCodePointer;
                }
            }
            return Identity::Rdata(raw.to_vec());
        }
        if sec == ".text" {
            return Identity::Code(if deep {
                Some(Self::code_fingerprint(img, t))
            } else {
                None
            });
        }
        if matches!(sec, ".data" | ".bss" | ".shr" | "_RDATA" | ".fptable" | ".pdata") {
            return Identity::Data(sec.to_string());
        }
        Identity::Other(sec.to_string())
    }

    pub fn strict(
        &self,
        ref_rva: usize,
        new_rva: usize,
        length: usize,
        anchors: Option<&HashMap<usize, usize>>,
        deep: bool,
    ) -> Vec<String> {
        let Some(ri) = self.ref_img.instructions_covering(ref_rva, length) else {
            return vec!["span does not decode as code (reference)".to_string()];
        };
        let Some(ni) = self.new_img.instructions_covering(new_rva, length) else {
            return vec!["span does not decode as code (new image)".to_string()];
        };
        let r_offs: Vec<isize> = ri.iter().map(|i| i.rva as isize - ref_rva as isize).collect();
        let n_offs: Vec<isize> = ni.iter().map(|i| i.rva as isize - new_rva as isize).collect();
        if r_offs != n_offs {
            let rs: Vec<usize> = ri.iter().map(|i| i.size).collect();
            let ns: Vec<usize> = ni.iter().map(|i| i.size).collect();
            return vec![format!(
                "instruction boundaries differ: reference {:?} new {:?}",
                rs, ns
            )];
        }
        let mut diffs = Vec::new();
        for (a, b) in ri.iter().zip(ni.iter()) {
            let rel = a.rva as isize - ref_rva as isize;
            if a.mnemonic != b.mnemonic || a.size != b.size {
                diffs.push(format!(
                    "+0x{:x}: `{} {}` -> `{} {}`",
                    rel, a.mnemonic, a.op_str, b.mnemonic, b.op_str
                ));
                continue;
            }
            let mut ma = a.raw.clone();
            let mut mb = b.raw.clone();
            for f in a.fields.iter().chain(b.fields.iter()) {
                for x in &mut ma[f.offset..f.offset + f.size] {
                    *x = 0;
                }
                for x in &mut mb[f.offset..f.offset + f.size] {
                    *x = 0;
                }
            }
            let fk_a: Vec<(usize, &str)> = a.fields.iter().map(|f| (f.offset, f.kind)).collect();
            let fk_b: Vec<(usize, &str)> = b.fields.iter().map(|f| (f.offset, f.kind)).collect();
            if ma != mb || fk_a != fk_b {
                diffs.push(format!(
                    "+0x{:x}: `{} {}` -> `{} {}`",
                    rel, a.mnemonic, a.op_str, b.mnemonic, b.op_str
                ));
                continue;
            }
            for (fa, fb) in a.fields.iter().zip(b.fields.iter()) {
                if let Some(anc) = anchors {
                    if let Some(&expected_t) = anc.get(&(fa.target as usize)) {
                        if expected_t != fb.target as usize {
                            diffs.push(format!(
                                "+0x{:x}: anchor 0x{:x} should be 0x{:x}, new code targets 0x{:x}",
                                rel, fa.target, expected_t, fb.target
                            ));
                        }
                        continue;
                    }
                }
                let ia = Self::identity(self.ref_img, a, fa, deep);
                let ib = Self::identity(self.new_img, b, fb, deep);
                if ia != ib {
                    diffs.push(format!(
                        "+0x{:x}: `{} {}` target identity {} differs",
                        rel,
                        a.mnemonic,
                        a.op_str,
                        ia.tag()
                    ));
                }
            }
        }
        diffs
    }

    pub fn masked_tokens(img: &Image, rva: usize, tokens: &[Option<u8>]) -> Option<Vec<Option<u8>>> {
        let mask = img.volatile_mask(rva, tokens.len())?;
        Some(
            tokens
                .iter()
                .zip(mask.iter())
                .map(|(&t, &m)| if m || t.is_none() { None } else { t })
                .collect(),
        )
    }

    pub fn boundary(&self, rva: usize, length: usize) -> Option<usize> {
        let ins = self.ref_img.instructions_covering(rva, length)?;
        if ins.len() < 2 {
            return None;
        }
        for k in 0..ins.len() - 1 {
            if (ins[k].mnemonic == "ret" || ins[k].mnemonic == "jmp")
                && ins[k + 1].mnemonic == "int3"
                && ins[k + 1].rva > rva
            {
                return Some(ins[k + 1].rva - rva);
            }
        }
        None
    }

    fn filter_hits(
        &self,
        hits: &[usize],
        ref_rva: usize,
        length: usize,
        anchors: Option<&HashMap<usize, usize>>,
        ev: &[String],
        label: &str,
    ) -> Option<Located> {
        let passing: Vec<usize> = hits
            .iter()
            .copied()
            .filter(|&h| self.strict(ref_rva, h, length, anchors, false).is_empty())
            .collect();
        if passing.len() == 1 {
            let mut out_ev = ev.to_vec();
            out_ev.push(format!(
                "{}: {} hit(s), 1 passes strict verification at 0x{:x}",
                label,
                hits.len(),
                passing[0]
            ));
            return Some(Located {
                status: if label != "exact" { "masked" } else { "exact" }.to_string(),
                rva: Some(passing[0]),
                length,
                strategy: label.to_string(),
                evidence: out_ev,
                candidates: vec![],
                diffs: vec![],
            });
        }
        if passing.len() > 1 {
            let deep: Vec<usize> = passing
                .iter()
                .copied()
                .filter(|&h| self.strict(ref_rva, h, length, anchors, true).is_empty())
                .collect();
            if deep.len() == 1 {
                let mut out_ev = ev.to_vec();
                out_ev.push(format!(
                    "{}: {} hits pass strict verification; callee prologue identity selects 0x{:x}",
                    label,
                    passing.len(),
                    deep[0]
                ));
                return Some(Located {
                    status: "masked+callee".to_string(),
                    rva: Some(deep[0]),
                    length,
                    strategy: format!("{}+callee-identity", label),
                    evidence: out_ev,
                    candidates: vec![],
                    diffs: vec![],
                });
            }
            let mut out_ev = ev.to_vec();
            let list = passing
                .iter()
                .take(8)
                .map(|h| format!("0x{:x}", h))
                .collect::<Vec<_>>()
                .join(", ");
            out_ev.push(format!(
                "{}: {} hits pass strict verification: {}",
                label,
                passing.len(),
                list
            ));
            return Some(Located {
                status: "ambiguous".to_string(),
                rva: None,
                length,
                strategy: label.to_string(),
                evidence: out_ev,
                candidates: passing,
                diffs: vec![],
            });
        }
        None
    }

    pub fn locate(
        &self,
        ref_rva: usize,
        tokens: &[Option<u8>],
        anchors: Option<&HashMap<usize, usize>>,
        allow_trim: bool,
    ) -> Located {
        let length = tokens.len();
        let mut ev = Vec::new();
        let exact = self.new_img.scan_tokens(tokens, Some(64));
        ev.push(format!(
            "exact pattern: {} hit(s){}",
            exact.len(),
            exact
                .first()
                .map(|h| format!(" first 0x{:x}", h))
                .unwrap_or_default()
        ));
        if !exact.is_empty() {
            if let Some(got) = self.filter_hits(&exact, ref_rva, length, anchors, &ev, "exact") {
                return got;
            }
        }
        let Some(masked) = Self::masked_tokens(self.ref_img, ref_rva, tokens) else {
            ev.push("reference span does not decode as code".to_string());
            return Located {
                status: "undecodable".to_string(),
                rva: None,
                length,
                strategy: String::new(),
                evidence: ev,
                candidates: vec![],
                diffs: vec![],
            };
        };
        if masked != tokens {
            let hits = self.new_img.scan_tokens(&masked, Some(64));
            let added = masked.iter().filter(|t| t.is_none()).count()
                - tokens.iter().filter(|t| t.is_none()).count();
            ev.push(format!(
                "masked pattern ({} volatile bytes wildcarded): {} hit(s)",
                added,
                hits.len()
            ));
            if let Some(got) = self.filter_hits(&hits, ref_rva, length, anchors, &ev, "masked") {
                return got;
            }
        }
        if allow_trim {
            if let Some(b) = self.boundary(ref_rva, length) {
                if b >= 8 {
                    ev.push(format!(
                        "pattern runs {} byte(s) past its function end (ret/jmp + int3); trimmed to {}",
                        length - b,
                        b
                    ));
                    let mut got = self.locate(ref_rva, &tokens[..b], anchors, false);
                    if got.rva.is_some() {
                        got.status = "trimmed".to_string();
                        got.strategy = format!("trimmed+{}", got.strategy);
                        let mut combined = ev;
                        combined.extend(got.evidence);
                        got.evidence = combined;
                        return got;
                    }
                    ev.extend(got.evidence);
                }
            }
        }
        let cands = self.anchor_candidates(ref_rva, &masked);
        if let Some(best) = cands.first() {
            let diffs = self.strict(ref_rva, best.0, length, anchors, false);
            ev.push(format!(
                "anchor search: closest candidate 0x{:x} ({} masked byte(s) differ) via {}",
                best.0, best.1, best.2
            ));
            return Located {
                status: "none".to_string(),
                rva: None,
                length,
                strategy: "anchors".to_string(),
                evidence: ev,
                candidates: cands.iter().take(4).map(|c| c.0).collect(),
                diffs: diffs.into_iter().take(6).collect(),
            };
        }
        ev.push(
            "anchor search: no function of the new image shares an import or string constant with the reference function"
                .to_string(),
        );
        Located {
            status: "none".to_string(),
            rva: None,
            length,
            strategy: String::new(),
            evidence: ev,
            candidates: vec![],
            diffs: vec![],
        }
    }

    fn function_string_anchors(img: &Image, start: usize, end: usize) -> Vec<Vec<u8>> {
        let mut strings: HashSet<Vec<u8>> = HashSet::new();
        for i in img.decode(start, (end - start).min(0x4000)) {
            for f in &i.fields {
                if f.kind != "rip" {
                    continue;
                }
                let t = f.target as usize;
                if img.import_name_at(t).is_some() {
                    continue;
                }
                if img.section_of(t) == Some(".rdata") {
                    let slice = &img.mem[t..(t + 48).min(img.mem.len())];
                    let nul = slice.iter().position(|&b| b == 0).unwrap_or(slice.len());
                    let s = &slice[..nul];
                    if s.len() >= 6 && s.iter().all(|&c| (32..127).contains(&c)) {
                        strings.insert(s.to_vec());
                    }
                }
            }
        }
        let mut out: Vec<Vec<u8>> = strings.into_iter().collect();
        out.sort_by(|a, b| b.len().cmp(&a.len()).then_with(|| a.cmp(b)));
        out.truncate(4);
        out
    }

    fn anchor_candidates(&self, ref_rva: usize, masked: &[Option<u8>]) -> Vec<(usize, usize, String)> {
        let Some((fs, fe)) = self.ref_img.containing_function(ref_rva) else {
            return Vec::new();
        };
        let strings = Self::function_string_anchors(self.ref_img, fs, fe);
        let mut funcs: HashMap<(usize, usize), String> = HashMap::new();
        for s in strings {
            let mut needle: Vec<Option<u8>> = s.iter().map(|&c| Some(c)).collect();
            needle.push(Some(0));
            for at in self.new_img.scan_tokens(&needle, Some(4)) {
                for site in self.new_img.lea_refs(at).into_iter().take(16) {
                    if let Some(g) = self.new_img.containing_function(site) {
                        let label = String::from_utf8_lossy(&s);
                        let short: String = label.chars().take(40).collect();
                        funcs.entry(g).or_insert_with(|| format!("string \"{}\"", short));
                    }
                }
            }
        }
        let offset = ref_rva - fs;
        let mut out = Vec::new();
        for ((gs, ge), why) in funcs {
            let lo = gs.max((gs + offset).saturating_sub(0x200));
            let hi = ge.min(gs + offset + 0x200);
            let mut best: Option<(usize, usize)> = None;
            for start in lo..hi {
                if start + masked.len() > self.new_img.mem.len() {
                    break;
                }
                let win = &self.new_img.mem[start..start + masked.len()];
                let d = masked
                    .iter()
                    .zip(win.iter())
                    .filter(|(t, c)| t.is_some_and(|b| b != **c))
                    .count();
                if best.map(|(_, bd)| d < bd).unwrap_or(true) {
                    best = Some((start, d));
                }
            }
            if let Some((bs, bd)) = best {
                out.push((bs, bd, why));
            }
        }
        out.sort_by_key(|c| c.1);
        out
    }

    pub fn relaxed_pattern(
        &self,
        old_tokens: &[Option<u8>],
        new_rva: usize,
        length: usize,
        references: &[(&Image, usize)],
    ) -> (Option<String>, Vec<String>) {
        let tokens = &old_tokens[..length];
        let new_bytes = &self.new_img.mem[new_rva..new_rva + length];
        let mut notes = Vec::new();
        let full = Self::masked_tokens(self.new_img, new_rva, tokens);
        let minimal: Vec<Option<u8>> = tokens
            .iter()
            .zip(new_bytes.iter())
            .map(|(&t, &c)| if t.is_some_and(|b| b != c) { None } else { t })
            .collect();
        for (label, cand_opt) in [
            ("volatile fields wildcarded", full),
            ("changed bytes wildcarded", Some(minimal)),
        ] {
            let Some(cand) = cand_opt else { continue };
            if cand.iter().zip(new_bytes.iter()).any(|(t, c)| t.is_some_and(|b| b != *c)) {
                continue;
            }
            let pattern = tokens_pattern(&cand);
            let hits = self.new_img.scan_tokens(&cand, Some(3));
            let mut ok = hits == [new_rva];
            let mut detail = vec![format!("{}: new image {} hit(s)", label, hits.len())];
            for &(img, site) in references {
                let rh = img.scan_tokens(&cand, Some(3));
                detail.push(format!(
                    "{} {} {} hit(s)",
                    img.product_version().unwrap_or_else(|| "?".to_string()),
                    &img.sha256[..8],
                    rh.len()
                ));
                ok = ok && rh == [site];
            }
            notes.push(detail.join("; "));
            if ok {
                return (Some(pattern), notes);
            }
        }
        (None, notes)
    }
}
