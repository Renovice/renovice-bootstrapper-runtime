//! ENGINE_PARAM_OVERRIDE registration (contract R16) relocated to a new image.

use crate::image::Image;
use crate::reloc::Relocator;
use crate::source::{EngineParamCheck, EngineParamsReg};
use std::collections::HashMap;

#[derive(Clone, Debug)]
pub struct RangeResult {
    pub rva: usize,
    pub reason: String,
    pub kind: &'static str,
    pub length: usize,
    pub status: String,
    pub new_rva: Option<usize>,
    pub evidence: Vec<String>,
    pub diffs: Vec<String>,
}

fn from_hex(s: &str) -> Result<Vec<u8>, String> {
    if s.len() % 2 != 0 {
        return Err(format!("odd hex length: {}", s.len()));
    }
    let mut out = Vec::with_capacity(s.len() / 2);
    for i in (0..s.len()).step_by(2) {
        let b = u8::from_str_radix(&s[i..i + 2], 16).map_err(|e| e.to_string())?;
        out.push(b);
    }
    Ok(out)
}

fn to_hex(bytes: &[u8]) -> String {
    let mut s = String::with_capacity(bytes.len() * 2);
    for b in bytes {
        use std::fmt::Write;
        let _ = write!(&mut s, "{:02x}", b);
    }
    s
}

fn is_table(img: &Image, rva: usize, data: &[u8]) -> bool {
    if data.is_empty() || data.len() % 4 != 0 {
        return false;
    }
    data.chunks_exact(4).all(|c| {
        let v = u32::from_le_bytes([c[0], c[1], c[2], c[3]]) as usize;
        img.is_code(v as u64) && v.abs_diff(rva) < 0x10000
    })
}

pub fn relocate(
    ref_img: &Image,
    new_img: &Image,
    prev: &EngineParamsReg,
    rel: &Relocator,
    expected_seed: Option<u32>,
    family: u64,
) -> (Option<EngineParamsReg>, Vec<String>, Vec<String>, Vec<RangeResult>) {
    let mut ev = Vec::new();
    let mut fail = Vec::new();
    let mut kinds = Vec::new();
    for c in &prev.checks {
        let Ok(data) = from_hex(&c.hex) else {
            return (None, ev, vec![format!("invalid hex for 0x{:x}", c.rva)], vec![]);
        };
        if c.rva + data.len() > ref_img.mem.len() || &ref_img.mem[c.rva..c.rva + data.len()] != data.as_slice() {
            return (
                None,
                ev,
                vec![format!("reference image does not carry range 0x{:x} (wrong reference)", c.rva)],
                vec![],
            );
        }
        kinds.push(if is_table(ref_img, c.rva, &data) { "table" } else { "code" });
    }

    let mut located: HashMap<usize, usize> = HashMap::new();
    let mut results: HashMap<usize, RangeResult> = HashMap::new();
    for (c, &kind) in prev.checks.iter().zip(kinds.iter()) {
        if kind != "code" {
            continue;
        }
        let data = from_hex(&c.hex).unwrap();
        let is_seed_fn = c.hex.starts_with("b8") && c.reason.contains("seed");
        let mut tokens: Vec<Option<u8>> = data.iter().map(|&b| Some(b)).collect();
        if is_seed_fn && expected_seed.is_some_and(|s| s != prev.seed) && tokens.len() >= 5 {
            for t in &mut tokens[1..5] {
                *t = None;
            }
        }
        let got = rel.locate(c.rva, &tokens, None, false);
        if let Some(nrva) = got.rva {
            located.insert(c.rva, nrva);
        }
        results.insert(
            c.rva,
            RangeResult {
                rva: c.rva,
                reason: c.reason.clone(),
                kind: "code",
                length: data.len(),
                status: got.status,
                new_rva: got.rva,
                evidence: got.evidence,
                diffs: got.diffs,
            },
        );
    }

    for r in results.values_mut() {
        if let Some(nrva) = r.new_rva {
            let is_seed_fn = r.reason.contains("seed") && expected_seed.is_some_and(|s| s != prev.seed);
            let diffs = if is_seed_fn {
                // Compare everything after the 5-byte `mov eax, seed` instruction strictly.
                rel.strict(r.rva + 5, nrva + 5, r.length.saturating_sub(5), Some(&located), false)
            } else {
                rel.strict(r.rva, nrva, r.length, Some(&located), false)
            };
            if !diffs.is_empty() {
                r.status = "anchor-mismatch".to_string();
                r.diffs = diffs;
            }
        }
    }

    let loc_snapshot = located.clone();
    for (c, &kind) in prev.checks.iter().zip(kinds.iter()) {
        if kind != "table" {
            continue;
        }
        let data = from_hex(&c.hex).unwrap();
        let mut r = RangeResult {
            rva: c.rva,
            reason: c.reason.clone(),
            kind: "table",
            length: data.len(),
            status: "none".to_string(),
            new_rva: None,
            evidence: Vec::new(),
            diffs: Vec::new(),
        };
        for (&s, &ns) in &loc_snapshot {
            let st = &results[&s].status;
            if !matches!(st.as_str(), "exact" | "masked" | "masked+callee") {
                continue;
            }
            let found_insn = ref_img.decode(s, 0x1000).into_iter().find(|i| {
                i.fields
                    .iter()
                    .any(|f| f.kind == "absrva" && f.target as usize == c.rva)
            });
            let Some(insn) = found_insn else { continue };
            let prefix = insn.rva + insn.size - s;
            let diffs = rel.strict(s, ns, prefix, Some(&loc_snapshot), false);
            if !diffs.is_empty() {
                r.status = "indexing-code-differs".to_string();
                r.diffs = diffs;
                break;
            }
            let ninsns = new_img.decode(ns + (insn.rva - s), insn.size);
            let Some(table) = ninsns
                .first()
                .and_then(|ni| ni.fields.iter().find(|f| f.kind == "absrva"))
                .map(|f| f.target as usize)
            else {
                r.status = "indexing-code-differs".to_string();
                break;
            };
            let ref_entries: Vec<usize> = data
                .chunks_exact(4)
                .map(|ch| u32::from_le_bytes([ch[0], ch[1], ch[2], ch[3]]) as usize)
                .collect();
            let expected: Vec<usize> = ref_entries.iter().map(|&e| ns + (e - s)).collect();
            let actual: Vec<usize> = new_img.mem[table..table + data.len()]
                .chunks_exact(4)
                .map(|ch| u32::from_le_bytes([ch[0], ch[1], ch[2], ch[3]]) as usize)
                .collect();
            r.evidence.push(format!(
                "indexed by `{} {}` at +0x{:x} of range 0x{:x}",
                insn.mnemonic,
                insn.op_str,
                insn.rva - s,
                s
            ));
            if actual != expected {
                r.status = "table-entries-differ".to_string();
                r.diffs = vec![format!("entries {:?} expected {:?}", actual, expected)];
            } else {
                r.status = "table".to_string();
                r.new_rva = Some(table);
                located.insert(c.rva, table);
            }
            break;
        }
        if r.status == "none" {
            r.diffs = vec!["no relocated range indexes this table".to_string()];
        }
        results.insert(c.rva, r);
    }

    let mut ranges = Vec::new();
    for c in &prev.checks {
        let r = results[&c.rva].clone();
        if !matches!(r.status.as_str(), "exact" | "masked" | "masked+callee" | "table") {
            fail.push(format!(
                "range 0x{:x} ({}): {}; {}",
                c.rva,
                c.reason,
                r.status,
                r.diffs.iter().take(3).cloned().collect::<Vec<_>>().join("; ")
            ));
        }
        ranges.push(r);
    }
    if !fail.is_empty() {
        return (None, ev, fail, ranges);
    }

    let pv = prev.push_value_rva;
    let Some(&npv) = located.get(&pv) else {
        return (
            None,
            ev,
            vec![format!("push_value 0x{:x} is not a registered range start", pv)],
            ranges,
        );
    };
    let ref_sites = ref_img.callers(pv);
    let mut mapped = Vec::new();
    for site in ref_sites {
        let owner = results
            .values()
            .find(|r| r.kind == "code" && site >= r.rva && site < r.rva + r.length)
            .map(|r| r.rva);
        match owner {
            None => fail.push(format!(
                "reference caller 0x{:x} of push_value lies outside every registered range",
                site
            )),
            Some(o) => mapped.push(located[&o] + site - o),
        }
    }
    mapped.sort_unstable();
    let new_sites = new_img.callers(npv);
    if mapped != new_sites {
        fail.push(format!(
            "push_value callers: new {:?}, expected {:?}",
            new_sites, mapped
        ));
    }
    let jmps = new_img.jumpers(npv);
    let leas = new_img.lea_refs(npv);
    let qws = new_img.qword_refs(npv);
    if !jmps.is_empty() || !leas.is_empty() || !qws.is_empty() {
        fail.push(format!(
            "push_value is reached by other references: jmp={:?} lea={:?} qword={:?}",
            jmps, leas, qws
        ));
    }
    ev.push(format!(
        "push_value 0x{:x} -> 0x{:x}: called only at {:?} (inside the relocated apply_param range), no JMP/LEA/absolute reference",
        pv, npv, new_sites
    ));
    let seed_range = prev
        .checks
        .iter()
        .find(|c| c.hex.starts_with("b8") && c.reason.contains("seed"))
        .and_then(|c| located.get(&c.rva).copied());
    let seed = seed_range.map(|sr| new_img.u32(sr + 1));
    let want_seed = expected_seed.unwrap_or(prev.seed);
    if seed != Some(want_seed) {
        fail.push(format!(
            "name-hash seed {:?} != expected 0x{:x}",
            seed, want_seed
        ));
    }
    if !fail.is_empty() {
        return (None, ev, fail, ranges);
    }
    let new_checks: Vec<EngineParamCheck> = prev
        .checks
        .iter()
        .map(|c| {
            let nrva = located[&c.rva];
            let byte_len = c.hex.len() / 2;
            EngineParamCheck {
                rva: nrva,
                hex: to_hex(&new_img.mem[nrva..nrva + byte_len]),
                reason: c.reason.clone(),
            }
        })
        .collect();
    let mut layout = prev.layout.clone();
    if family >= 45 && layout.len() > 12 {
        layout[12] = 15; // U45 Proto GC tag
    }
    let reg = EngineParamsReg {
        label: String::new(),
        digests: Vec::new(),
        push_value_rva: npv,
        seed: seed.unwrap(),
        layout,
        checks: new_checks,
    };
    (Some(reg), ev, Vec::new(), ranges)
}

pub fn row_cpp(label: &str, digests: &[String], reg: &EngineParamsReg, layout_source: &str) -> String {
    let d0 = digests.first().map(|s| s.as_str()).unwrap_or("");
    let d1 = digests.get(1).map(|s| s.as_str()).unwrap_or("");
    let digest_text = if d1.is_empty() {
        format!("{{\"{}\", \"\"}}", d0)
    } else {
        format!("{{\"{}\",\n         \"{}\"}}", d0, d1)
    };
    let fmt = |v: u64, k: usize| -> String {
        if matches!(k, 5 | 6 | 7 | 8 | 12) {
            v.to_string()
        } else {
            format!("0x{:02x}", v)
        }
    };
    let mut lines = vec![
        "    {".to_string(),
        format!("        \"{}\",", label),
        format!("        {},", digest_text),
        format!("        0x{:x},", reg.push_value_rva),
        format!("        0x{:08x},", reg.seed),
        "        {".to_string(),
    ];
    for (a, b) in [(0, 3), (3, 5), (5, 9), (9, 12), (12, 16), (16, 22)] {
        let row = (a..b)
            .map(|k| fmt(reg.layout[k], k))
            .collect::<Vec<_>>()
            .join(", ");
        lines.push(format!("            {},", row));
    }
    lines.push(format!("            {{{}, {}}},", reg.layout[22], reg.layout[23]));
    lines.push(format!(
        "        }},  // DE Luau / parameter-record layout: {}",
        layout_source
    ));
    lines.push("        {{".to_string());
    for c in &reg.checks {
        let chunks: Vec<&str> = c
            .hex
            .as_bytes()
            .chunks(108)
            .map(|ch| std::str::from_utf8(ch).unwrap())
            .collect();
        let lit = format!("\"{}\"", chunks.join("\"\n             \""));
        lines.push(format!(
            "            {{0x{:x},\n             {},\n             \"{}\"}},",
            c.rva, lit, c.reason
        ));
    }
    lines.push("        }},".to_string());
    lines.push("    },".to_string());
    lines.join("\n")
}
