//! Writes `auto` items into a bootstrapper source tree, preserving line endings.

use crate::engine_damage;
use crate::engine_params;
use crate::source::{EngineDamageReg, EngineParamsReg};
use regex::Regex;
use serde_json::Value;
use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::path::Path;

const VERIFIER_DUPLICATES: [&str; 1] = ["RENOVICE_TOOLCHAIN/verify-client-rs/src/scanner.rs"];

struct Tree<'a> {
    repo: &'a Path,
    changed: BTreeMap<String, String>,
    eol: HashMap<String, &'static str>,
}

impl<'a> Tree<'a> {
    fn new(repo: &'a Path) -> Self {
        Self {
            repo,
            changed: BTreeMap::new(),
            eol: HashMap::new(),
        }
    }

    fn read(&mut self, rel: &str) -> Result<String, String> {
        if let Some(s) = self.changed.get(rel) {
            return Ok(s.clone());
        }
        let raw = fs::read_to_string(self.repo.join(rel))
            .map_err(|e| format!("read {}: {}", rel, e))?;
        let eol = if raw.contains("\r\n") { "\r\n" } else { "\n" };
        let norm = raw.replace("\r\n", "\n");
        self.eol.insert(rel.to_string(), eol);
        self.changed.insert(rel.to_string(), norm.clone());
        Ok(norm)
    }

    fn write(&mut self, rel: &str, text: String) -> Result<(), String> {
        let _ = self.read(rel)?;
        self.changed.insert(rel.to_string(), text);
        Ok(())
    }

    fn flush(&self) -> Result<Vec<String>, String> {
        let mut written = Vec::new();
        for (rel, text) in &self.changed {
            let orig = fs::read_to_string(self.repo.join(rel))
                .map_err(|e| format!("read {}: {}", rel, e))?
                .replace("\r\n", "\n");
            if &orig == text {
                continue;
            }
            let eol = self.eol.get(rel).copied().unwrap_or("\n");
            let out = if eol == "\r\n" {
                text.replace('\n', "\r\n")
            } else {
                text.clone()
            };
            fs::write(self.repo.join(rel), out.as_bytes())
                .map_err(|e| format!("write {}: {}", rel, e))?;
            written.push(rel.clone());
        }
        written.sort();
        Ok(written)
    }
}

fn append_row(tree: &mut Tree, rel: &str, row: &str) -> Result<(), String> {
    let mut text = tree.read(rel)?;
    let re = Regex::new(r"std::array<BuildRegistration, (\d+)> registered_builds\{\{").unwrap();
    let cap = re
        .captures(&text)
        .ok_or_else(|| format!("{}: registered_builds array not found", rel))?;
    let m1 = cap.get(1).unwrap();
    let next_n = m1.as_str().parse::<usize>().unwrap() + 1;
    let m_end = cap.get(0).unwrap().end();
    let end = text[m_end..]
        .find("\n}};")
        .map(|i| m_end + i)
        .ok_or_else(|| format!("{}: closing '}};' not found", rel))?;
    let mut updated = String::with_capacity(text.len() + row.len() + 16);
    updated.push_str(&text[..m1.start()]);
    updated.push_str(&next_n.to_string());
    updated.push_str(&text[m1.end()..end]);
    updated.push('\n');
    updated.push_str(row);
    updated.push_str(&text[end..]);
    text = updated;
    tree.write(rel, text)
}

pub fn apply(
    repo: &Path,
    report: &Value,
    ed_auto: Option<&EngineDamageReg>,
    ep_auto: Option<(&EngineParamsReg, &str)>,
    row_label: &str,
    note: &str,
) -> Result<(Vec<String>, Vec<String>), String> {
    let mut tree = Tree::new(repo);
    let mut log = Vec::new();

    // 1. Signature edits
    let mut by_file: BTreeMap<String, Vec<&Value>> = BTreeMap::new();
    if let Some(items) = report["items"].as_array() {
        for it in items {
            if it["status"].as_str() == Some("auto") && it["edit"].as_str() == Some("signature") {
                let ap = &it["apply"];
                if ap["span"].is_null() && ap["json_key"].is_null() {
                    log.push(format!("{}: test-only row, not applied", it["id"].as_str().unwrap_or("")));
                    continue;
                }
                if let Some(f) = ap["file"].as_str() {
                    by_file.entry(f.to_string()).or_default().push(ap);
                }
            }
        }
    }
    let re_lit = Regex::new(r#""([^"]*)""#).unwrap();
    for (rel, mut edits) in by_file.clone() {
        let mut text = tree.read(&rel)?;
        if rel.starts_with("OpenWF/vv/sig/") {
            for e in edits {
                let jk = e["json_key"].as_str().unwrap();
                let old_p = e["old_pattern"].as_str().unwrap();
                let new_p = e["new_pattern"].as_str().unwrap();
                let rx = Regex::new(&format!(r#"("{}"\s*:\s*")([^"]*)(")"#, regex::escape(jk))).unwrap();
                let Some(cap) = rx.captures(&text) else {
                    return Err(format!("{}: version key {} not found", rel, jk));
                };
                let full = cap.get(0).unwrap();
                let rep = format!("{}{}{}", &cap[1], new_p, &cap[3]);
                text.replace_range(full.start()..full.end(), &rep);
                log.push(format!("{} [{}]: {} -> {}", rel, jk, old_p, new_p));
            }
        } else {
            edits.sort_by(|a, b| {
                let sa = a["span"][0].as_u64().unwrap_or(0);
                let sb = b["span"][0].as_u64().unwrap_or(0);
                sb.cmp(&sa)
            });
            for e in edits {
                let a = e["span"][0].as_u64().unwrap() as usize;
                let b = e["span"][1].as_u64().unwrap() as usize;
                let old_p = e["old_pattern"].as_str().unwrap();
                let new_p = e["new_pattern"].as_str().unwrap();
                let old = re_lit
                    .captures_iter(&text[a..b])
                    .map(|c| c[1].split_whitespace().collect::<Vec<_>>().join(" "))
                    .collect::<Vec<_>>()
                    .join(" ")
                    .to_uppercase();
                if old != old_p {
                    return Err(format!("{}: literal at {} is no longer the census pattern", rel, a));
                }
                let line = text[..a].bytes().filter(|&ch| ch == b'\n').count() + 1;
                text.replace_range(a..b, &format!("\"{}\"", new_p));
                log.push(format!("{}:{}: {} -> {}", rel, line, old_p, new_p));
            }
        }
        tree.write(&rel, text)?;
    }

    for rel in VERIFIER_DUPLICATES {
        let mut text = tree.read(rel)?;
        for edits in by_file.values() {
            for e in edits {
                let old_p = e["old_pattern"].as_str().unwrap();
                let new_p = e["new_pattern"].as_str().unwrap();
                let needle = format!("\"{}\"", old_p);
                if text.contains(&needle) {
                    text = text.replace(&needle, &format!("\"{}\"", new_p));
                    log.push(format!("{}: verifier copy of {} relaxed", rel, old_p));
                }
            }
        }
        tree.write(rel, text)?;
    }

    let sha = report["exe"]["sha256"].as_str().unwrap().to_string();
    if let Some(ed) = ed_auto {
        let row = engine_damage::row_cpp(row_label, &[sha.clone()], ed);
        append_row(&mut tree, "renovice/engine_damage_builds.hpp", &row)?;
        log.push(format!("renovice/engine_damage_builds.hpp: registration \"{}\"", row_label));
    }
    if let Some((ep, from_label)) = ep_auto {
        let row = engine_params::row_cpp(
            row_label,
            &[sha.clone()],
            ep,
            &format!("carried over from {} ({})", from_label, note),
        );
        append_row(&mut tree, "renovice/engine_params_builds.hpp", &row)?;
        log.push(format!("renovice/engine_params_builds.hpp: registration \"{}\"", row_label));
    }

    if report["allowlist"]["decision"].as_str() == Some("add") {
        let build_label = report["exe"]["build_label"].as_str().unwrap();
        let family = report["exe"]["family"].as_u64().unwrap();
        let rel = "OpenWF/tunables.json";
        let mut text = tree.read(rel)?;
        let key_b = format!("\"supported_builds_{}\"", family);
        let re_b = Regex::new(&format!(r"{}\s*:\s*\[([^\]]*)\]", regex::escape(&key_b))).unwrap();
        let cap_b = re_b.captures(&text).ok_or_else(|| format!("{}: {} not found", rel, key_b))?;
        let m_b = cap_b.get(1).unwrap();
        if !m_b.as_str().contains(&format!("\"{}\"", build_label)) {
            let trimmed = m_b.as_str().trim_end();
            let trail = &m_b.as_str()[trimmed.len()..];
            let sep = if trimmed.ends_with(',') || trimmed.trim().is_empty() { "" } else { ", " };
            let rep = format!("{}{}\"{}\"{}", trimmed, sep, build_label, trail);
            text.replace_range(m_b.start()..m_b.end(), &rep);
            log.push(format!("{}: supported_builds_{} += {}", rel, family, build_label));
        }
        let key_s = format!("\"supported_client_sha256_{}\"", family);
        let re_s = Regex::new(&format!(r"(?s){}\s*:\s*\[(.*?)\n(\s*)\]", regex::escape(&key_s))).unwrap();
        let cap_s = re_s.captures(&text).ok_or_else(|| format!("{}: {} not found", rel, key_s))?;
        let m_s = cap_s.get(1).unwrap();
        if !m_s.as_str().contains(&format!("\"{}\"", sha)) {
            let re_ind = Regex::new(r#"\n(\s*)""#).unwrap();
            let indent = re_ind
                .captures(m_s.as_str())
                .map(|c| c[1].to_string())
                .unwrap_or_else(|| "\t\t".to_string());
            let ins = format!("\n{}\"{}\", // {}", indent, sha, note);
            text.insert_str(m_s.end(), &ins);
            log.push(format!("{}: supported_client_sha256_{} += {}", rel, family, sha));
        }
        tree.write(rel, text)?;

        if let Some(u) = report["facts"].get("undump").filter(|v| v.is_object()) {
            let rel_c = "RENOVICE_TOOLCHAIN/version44/certified_clients.json";
            let ctext = tree.read(rel_c)?;
            let mut entries: Vec<Value> = serde_json::from_str(&ctext)
                .map_err(|e| format!("{}: parse error: {}", rel_c, e))?;
            let already = entries.iter().any(|e| {
                e.get("sha256")
                    .and_then(|v| v.as_str())
                    .map(|s| s.eq_ignore_ascii_case(&sha))
                    .unwrap_or(false)
            });
            if !already {
                let raw_u = u["raw"].as_u64().unwrap();
                let rva_u = u["rva"].as_u64().unwrap();
                entries.push(serde_json::json!({
                    "version": build_label,
                    "sha256": sha,
                    "undump_raw": format!("{:x}", raw_u),
                    "undump_rva": format!("{:x}", rva_u),
                    "family": family,
                    "note": note,
                }));
                let formatted = serde_json::to_string_pretty(&entries)
                    .map_err(|e| format!("{}: serialize error: {}", rel_c, e))?
                    + "\n";
                tree.write(rel_c, formatted)?;
                log.push(format!(
                    "{}: certified {} {} undump raw 0x{:x} rva 0x{:x}",
                    rel_c,
                    build_label,
                    &sha[..16],
                    raw_u,
                    rva_u
                ));
            }
        }
    }

    let files = tree.flush()?;
    Ok((files, log))
}
