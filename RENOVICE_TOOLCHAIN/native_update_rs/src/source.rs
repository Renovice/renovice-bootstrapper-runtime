//! Bootstrapper source-tree facts, JSONC parser, and hex-signature census.

use regex::Regex;
use serde_json::{Map, Value};
use sha1::{Digest, Sha1};
use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

pub const CENSUS_TOKENS_MIN: usize = 4;

pub const ED_LAYOUT: [&str; 13] = [
    "control_target",
    "target_health_slot",
    "control_shield_slot",
    "control_overguard_slot",
    "packet_fractions",
    "packet_value",
    "value_encoded",
    "value_addition",
    "value_override",
    "value_cached",
    "value_flags",
    "value_override_flag",
    "value_cached_flag",
];

pub const ED_LAYOUT_OPT: [&str; 3] = [
    "packet_source",
    "packet_source_object",
    "packet_source_proc",
];

pub fn read_text(path: &Path) -> Result<String, String> {
    let bytes = fs::read(path).map_err(|e| format!("read {}: {}", path.display(), e))?;
    let s = String::from_utf8(bytes).map_err(|e| format!("utf8 {}: {}", path.display(), e))?;
    Ok(s.replace("\r\n", "\n"))
}

pub fn loads_jsonc(text: &str) -> Result<Value, String> {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    let n = bytes.len();
    let mut in_str = false;
    while i < n {
        let c = bytes[i] as char;
        if in_str {
            out.push(c);
            if c == '\\' && i + 1 < n {
                i += 1;
                out.push(bytes[i] as char);
            } else if c == '"' {
                in_str = false;
            }
            i += 1;
        } else if c == '"' {
            in_str = true;
            out.push(c);
            i += 1;
        } else if c == '/' && i + 1 < n && bytes[i + 1] == b'/' {
            while i < n && bytes[i] != b'\n' {
                i += 1;
            }
        } else {
            out.push(c);
            i += 1;
        }
    }
    let re_trailing = Regex::new(r",(\s*[}\]])").unwrap();
    let no_trailing = re_trailing.replace_all(&out, "$1");
    let re_hex = Regex::new(r#""(?:[^"\\]|\\.)*"|\b0x[0-9a-fA-F]+\b"#).unwrap();
    let cleaned = re_hex.replace_all(&no_trailing, |caps: &regex::Captures| {
        let s = &caps[0];
        if s.starts_with('"') {
            s.to_string()
        } else {
            u64::from_str_radix(&s[2..], 16)
                .map(|v| v.to_string())
                .unwrap_or_else(|_| s.to_string())
        }
    });
    serde_json::from_str(&cleaned).map_err(|e| format!("JSONC parse error: {}", e))
}

pub fn gv2n(ver: &str) -> u32 {
    let mut parts = ver
        .split('.')
        .filter_map(|p| p.parse::<u32>().ok())
        .collect::<Vec<_>>();
    while parts.len() < 3 {
        parts.push(0);
    }
    parts[0] * 10000 + parts[1] * 100 + parts[2]
}

pub fn name_hash(name: &str, seed: u32) -> u32 {
    let mut h = seed;
    for b in name.bytes() {
        h = (h ^ (b as u32)).wrapping_mul(0x0100_0193);
    }
    h = !h;
    h.rotate_left(17)
}

#[derive(Clone, Debug)]
pub struct SignatureRow {
    pub id: String,
    pub file: String,
    pub line: usize,
    pub context: String,
    pub pattern: String,
    pub commented: bool,
    pub span: Option<(usize, usize)>,
    pub json_key: Option<String>,
}

fn normal_pattern(pattern: &str) -> String {
    pattern
        .split_whitespace()
        .map(|t| if t == "??" { "?" } else { t })
        .collect::<Vec<_>>()
        .join(" ")
        .to_uppercase()
}

fn sha1_hex10(s: &str) -> String {
    let mut h = Sha1::new();
    h.update(s.as_bytes());
    let d = h.finalize();
    let mut out = String::with_capacity(10);
    for b in &d[..5] {
        use std::fmt::Write;
        let _ = write!(&mut out, "{:02x}", b);
    }
    out
}

pub fn census_rows(repo: &Path, game_version: u32) -> Result<Vec<SignatureRow>, String> {
    let re_run = Regex::new(
        r#""((?:[0-9A-Fa-f]{2}|\?\??)(?: +(?:[0-9A-Fa-f]{2}|\?\??))*\s*)"(?:\s*(?://[^\n]*\n\s*)?"((?:[0-9A-Fa-f]{2}|\?\??)(?: +(?:[0-9A-Fa-f]{2}|\?\??))*\s*)")*"#,
    )
    .unwrap();
    let re_one = Regex::new(r#""([^"]*)""#).unwrap();

    let mut files = vec!["main.cpp".to_string()];
    let mut renovice_files = Vec::new();
    if let Ok(entries) = fs::read_dir(repo.join("renovice")) {
        for entry in entries.flatten() {
            let p = entry.path();
            if matches!(p.extension().and_then(|e| e.to_str()), Some("cpp" | "hpp")) {
                if let Ok(rel) = p.strip_prefix(repo) {
                    renovice_files.push(rel.to_string_lossy().replace('\\', "/"));
                }
            }
        }
    }
    renovice_files.sort();
    files.extend(renovice_files);

    let mut rows = Vec::new();
    for f in files {
        let text = read_text(&repo.join(&f))?;
        let mut seen: HashMap<String, usize> = HashMap::new();
        for m in re_run.find_iter(&text) {
            let parts: Vec<String> = re_one
                .captures_iter(m.as_str())
                .map(|c| c[1].split_whitespace().collect::<Vec<_>>().join(" "))
                .collect();
            let pattern = normal_pattern(&parts.join(" "));
            if pattern.split_whitespace().count() < CENSUS_TOKENS_MIN {
                continue;
            }
            let line_start = text[..m.start()].rfind('\n').map(|i| i + 1).unwrap_or(0);
            let line_end = text[m.start()..]
                .find('\n')
                .map(|i| m.start() + i)
                .unwrap_or(text.len());
            let mut context = text[line_start..line_end].trim().to_string();
            if context.starts_with('"') || context.len() < 12 {
                let prev_start = if line_start > 1 {
                    text[..line_start - 1].rfind('\n').map(|i| i + 1).unwrap_or(0)
                } else {
                    0
                };
                context = format!("{} {}", text[prev_start..line_start].trim(), context);
            }
            let ordinal = *seen.get(&pattern).unwrap_or(&0);
            seen.insert(pattern.clone(), ordinal + 1);
            let line_num = text[..m.start()].bytes().filter(|&b| b == b'\n').count() + 1;
            let commented = text[line_start..m.start()].trim_start().starts_with("//");
            // Skip signatures strictly guarded by an immediately enclosing `game_version < GV(M, m, p)` below `game_version`.
            let re_lt_gv = Regex::new(r"game_version\s*<\s*GV\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*\)").unwrap();
            let prev_ctx_start = text[..line_start]
                .rmatch_indices('\n')
                .nth(3)
                .map(|(idx, _)| idx + 1)
                .unwrap_or(0);
            let prev_ctx = &text[prev_ctx_start..line_start];
            let dead_version_branch = re_lt_gv.captures(prev_ctx).is_some_and(|c| {
                let maj: u32 = c[1].parse().unwrap_or(0);
                let min: u32 = c[2].parse().unwrap_or(0);
                let pat: u32 = c[3].parse().unwrap_or(0);
                game_version >= maj * 10000 + min * 100 + pat
            });
            if dead_version_branch {
                continue;
            }
            rows.push(SignatureRow {
                id: format!("{}#{}#{}", f, sha1_hex10(&pattern), ordinal),
                file: f.clone(),
                line: line_num,
                context: context.chars().take(110).collect(),
                pattern,
                commented,
                span: Some((m.start(), m.end())),
                json_key: None,
            });
        }
    }

    let mut sig_files = Vec::new();
    if let Ok(entries) = fs::read_dir(repo.join("OpenWF/vv/sig")) {
        for entry in entries.flatten() {
            let p = entry.path();
            if p.extension().and_then(|e| e.to_str()) == Some("json") {
                sig_files.push(p);
            }
        }
    }
    sig_files.sort();
    for p in sig_files {
        let f = p
            .strip_prefix(repo)
            .unwrap()
            .to_string_lossy()
            .replace('\\', "/");
        let table = loads_jsonc(&read_text(&p)?)?;
        let Some(obj) = table.as_object() else {
            continue;
        };
        let mut best: Option<(String, String)> = None;
        for (ver, val) in obj {
            let Some(pat) = val.as_str() else { continue };
            if gv2n(ver) <= game_version
                && best.as_ref().map(|(bv, _)| gv2n(ver) > gv2n(bv)).unwrap_or(true)
            {
                best = Some((ver.clone(), pat.to_string()));
            }
        }
        if let Some((ver, pat)) = best {
            if !pat.is_empty() {
                let stem = p.file_stem().unwrap().to_string_lossy();
                rows.push(SignatureRow {
                    id: format!("{}@{}", f, ver),
                    file: f,
                    line: 0,
                    context: format!("{} (version {})", stem, ver),
                    pattern: normal_pattern(&pat),
                    commented: false,
                    span: None,
                    json_key: Some(ver),
                });
            }
        }
    }
    Ok(rows)
}

#[derive(Clone, Debug)]
enum Tok {
    Str(String),
    Int(u64),
    Ident(String),
}

fn tokenize_table(text: &str, anchor: &str) -> Result<Vec<Tok>, String> {
    let start = text
        .find(anchor)
        .ok_or_else(|| format!("anchor {} not found", anchor))?;
    let end = text[start..]
        .find("}};")
        .map(|i| start + i)
        .ok_or("table closing '}};' not found")?;
    let body_raw = &text[start + anchor.len()..end];
    let re_concat = Regex::new(r#""\s*\n\s*""#).unwrap();
    let body1 = re_concat.replace_all(body_raw, "");
    let re_comment = Regex::new(r"//[^\n]*").unwrap();
    let body = re_comment.replace_all(&body1, "");
    let re_tok = Regex::new(r#""((?:[^"\\]|\\.)*)"|(0x[0-9a-fA-F]+|\b\d+\b)|CodecKind::([A-Za-z0-9_]+)"#).unwrap();
    let mut out = Vec::new();
    for cap in re_tok.captures_iter(&body) {
        if let Some(s) = cap.get(1) {
            out.push(Tok::Str(s.as_str().to_string()));
        } else if let Some(n) = cap.get(2) {
            let ns = n.as_str();
            let v = if let Some(hex) = ns.strip_prefix("0x").or_else(|| ns.strip_prefix("0X")) {
                u64::from_str_radix(hex, 16).unwrap_or(0)
            } else {
                ns.parse::<u64>().unwrap_or(0)
            };
            out.push(Tok::Int(v));
        } else if let Some(id) = cap.get(3) {
            out.push(Tok::Ident(id.as_str().to_string()));
        }
    }
    Ok(out)
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Codec {
    pub rotate: u32,
    pub key: u32,
    pub op_dir: String,
    pub shift: u8,
}

fn parse_codec_kind(tok: &str) -> Result<(String, Option<u8>), String> {
    if let Some(base) = tok.strip_suffix("Sar3") {
        Ok((base.to_string(), Some(3)))
    } else if let Some(base) = tok.strip_suffix("Sar4") {
        Ok((base.to_string(), Some(4)))
    } else if matches!(
        tok,
        "RolXor"
            | "RorXor"
            | "RolAddSub"
            | "RorAddSub"
            | "RolSubXor"
            | "RorSubXor"
            | "RolAddXor"
            | "RorAddXor"
            | "RolXorAdd"
            | "RorXorAdd"
            | "RolXorSub"
            | "RorXorSub"
            | "RolAddAdd"
            | "RorAddAdd"
            | "RolSubSub"
            | "RorSubSub"
            | "RolAddSubLinear"
            | "RorAddSubLinear"
    ) {
        Ok((tok.to_string(), None))
    } else {
        Err(format!("unknown CodecKind::{tok}"))
    }
}

#[derive(Clone, Debug)]
pub struct EngineDamageReg {
    pub label: String,
    pub digests: Vec<String>,
    pub handlers: [usize; 3],
    pub evaluator: usize,
    pub integer_codec: Codec,
    pub float_codec: Codec,
    pub layout: BTreeMap<String, usize>,
}

pub fn parse_engine_damage_builds(text: &str) -> Result<Vec<EngineDamageReg>, String> {
    let t = tokenize_table(text, "registered_builds{{")?;
    let mut builds = Vec::new();
    let mut i = 0;
    let next_int = |t: &[Tok], i: &mut usize, ctx: &str| -> Result<u64, String> {
        match t.get(*i) {
            Some(Tok::Int(v)) => {
                *i += 1;
                Ok(*v)
            }
            other => Err(format!("engine_damage_builds: {}: expected int, got {:?}", ctx, other)),
        }
    };
    let parse_codec = |t: &[Tok], i: &mut usize, ctx: &str| -> Result<Codec, String> {
        let rotate = next_int(t, i, ctx)? as u32;
        let key = next_int(t, i, ctx)? as u32;
        let (op_dir, shift) = if let Some(Tok::Ident(k)) = t.get(*i) {
            *i += 1;
            let (base, sh_opt) = parse_codec_kind(k)?;
            let sh = match sh_opt {
                Some(s) => s,
                None => next_int(t, i, ctx)? as u8,
            };
            (base, sh)
        } else {
            ("RolXor".to_string(), 3)
        };
        Ok(Codec {
            rotate,
            key,
            op_dir,
            shift,
        })
    };
    while i < t.len() {
        let label = match t.get(i) {
            Some(Tok::Str(s)) => s.clone(),
            _ => return Err("expected label string in engine_damage_builds".to_string()),
        };
        let d1 = match t.get(i + 1) {
            Some(Tok::Str(s)) => s.clone(),
            _ => String::new(),
        };
        let d2 = match t.get(i + 2) {
            Some(Tok::Str(s)) => s.clone(),
            _ => String::new(),
        };
        i += 3;
        let h0 = next_int(&t, &mut i, &label)? as usize;
        let h1 = next_int(&t, &mut i, &label)? as usize;
        let h2 = next_int(&t, &mut i, &label)? as usize;
        let evaluator = next_int(&t, &mut i, &label)? as usize;
        let integer_codec = parse_codec(&t, &mut i, &label)?;
        let float_codec = parse_codec(&t, &mut i, &label)?;
        let mut layout = BTreeMap::new();
        for &k in &ED_LAYOUT {
            let v = next_int(&t, &mut i, &label)? as usize;
            layout.insert(k.to_string(), v);
        }
        for &k in &ED_LAYOUT_OPT {
            if let Some(Tok::Int(v)) = t.get(i) {
                layout.insert(k.to_string(), *v as usize);
                i += 1;
            } else {
                break;
            }
        }
        let digests = [d1, d2].into_iter().filter(|s| !s.is_empty()).collect();
        builds.push(EngineDamageReg {
            label,
            digests,
            handlers: [h0, h1, h2],
            evaluator,
            integer_codec,
            float_codec,
            layout,
        });
    }
    Ok(builds)
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct EngineParamCheck {
    pub rva: usize,
    pub hex: String,
    pub reason: String,
}

#[derive(Clone, Debug)]
pub struct EngineParamsReg {
    pub label: String,
    pub digests: Vec<String>,
    pub push_value_rva: usize,
    pub seed: u32,
    pub layout: Vec<u64>,
    pub checks: Vec<EngineParamCheck>,
}

pub fn parse_engine_params_builds(text: &str) -> Result<Vec<EngineParamsReg>, String> {
    let t = tokenize_table(text, "registered_builds{{")?;
    let mut builds = Vec::new();
    let mut i = 0;
    while i < t.len() {
        let label = match &t[i] {
            Tok::Str(s) => s.clone(),
            _ => return Err("expected label string in engine_params_builds".to_string()),
        };
        let d1 = match &t[i + 1] {
            Tok::Str(s) => s.clone(),
            _ => String::new(),
        };
        let d2 = match &t[i + 2] {
            Tok::Str(s) => s.clone(),
            _ => String::new(),
        };
        i += 3;
        let mut nums = Vec::new();
        while i < t.len() {
            if let Tok::Int(v) = t[i] {
                if i + 1 < t.len() && matches!(t[i + 1], Tok::Str(_)) {
                    break;
                }
                nums.push(v);
                i += 1;
            } else {
                break;
            }
        }
        let mut checks = Vec::new();
        while i + 2 < t.len() {
            if let (Tok::Int(rva), Tok::Str(hex), Tok::Str(reason)) = (&t[i], &t[i + 1], &t[i + 2])
            {
                checks.push(EngineParamCheck {
                    rva: *rva as usize,
                    hex: hex.clone(),
                    reason: reason.clone(),
                });
                i += 3;
            } else {
                break;
            }
        }
        let digests = [d1, d2].into_iter().filter(|s| !s.is_empty()).collect();
        builds.push(EngineParamsReg {
            label,
            digests,
            push_value_rva: nums[0] as usize,
            seed: nums[1] as u32,
            layout: nums[2..].to_vec(),
            checks,
        });
    }
    Ok(builds)
}

pub fn cpp_string(text: &str, name: &str) -> Result<String, String> {
    let re1 = Regex::new(&format!(r#"{}\[\]\s*=\s*((?:\s*"[^"]*")+)\s*;"#, regex::escape(name))).unwrap();
    let re2 = Regex::new(&format!(r#"{}\s*=\s*((?:\s*"[^"]*")+)\s*;"#, regex::escape(name))).unwrap();
    let cap = re1
        .captures(text)
        .or_else(|| re2.captures(text))
        .ok_or_else(|| format!("string constant {} not found", name))?;
    let re_lit = Regex::new(r#""([^"]*)""#).unwrap();
    Ok(re_lit
        .captures_iter(&cap[1])
        .map(|c| c[1].to_string())
        .collect::<Vec<_>>()
        .join(""))
}

pub fn cpp_int(text: &str, name: &str) -> Result<usize, String> {
    let re = Regex::new(&format!(r#"{}\s*=\s*(0x[0-9a-fA-F]+|\d+)"#, regex::escape(name))).unwrap();
    let cap = re
        .captures(text)
        .ok_or_else(|| format!("integer constant {} not found", name))?;
    let s = &cap[1];
    if let Some(hex) = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        usize::from_str_radix(hex, 16).map_err(|e| e.to_string())
    } else {
        s.parse::<usize>().map_err(|e| e.to_string())
    }
}

pub struct SourceFacts {
    pub repo: PathBuf,
    pub commit: String,
    pub dirty: Vec<String>,
    pub game_versions: Map<String, Value>,
    pub tunables: Map<String, Value>,
    pub seeds: Map<String, Value>,
    pub engine_damage: Vec<EngineDamageReg>,
    pub engine_params: Vec<EngineParamsReg>,
    texts: HashMap<String, String>,
}

impl SourceFacts {
    pub fn load(repo: &Path) -> Result<Self, String> {
        let git = |args: &[&str]| -> String {
            Command::new("git")
                .arg("-C")
                .arg(repo)
                .args(args)
                .output()
                .ok()
                .filter(|o| o.status.success())
                .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_string())
                .unwrap_or_default()
        };
        let commit = git(&["rev-parse", "HEAD"]);
        let dirty: Vec<String> = git(&["status", "--porcelain"])
            .lines()
            .filter(|l| l.len() >= 3)
            .map(|l| l[3..].to_string())
            .collect();
        let gv = loads_jsonc(&read_text(&repo.join("OpenWF/vv/game_versions.json"))?)?
            .as_object()
            .cloned()
            .ok_or("game_versions.json must be object")?;
        let tun = loads_jsonc(&read_text(&repo.join("OpenWF/tunables.json"))?)?
            .as_object()
            .cloned()
            .ok_or("tunables.json must be object")?;
        let seeds = loads_jsonc(&read_text(&repo.join("OpenWF/vv/wf_fnv_2_initial.json"))?)?
            .as_object()
            .cloned()
            .ok_or("wf_fnv_2_initial.json must be object")?;
        let ed = parse_engine_damage_builds(&read_text(&repo.join("renovice/engine_damage_builds.hpp"))?)?;
        let ep = parse_engine_params_builds(&read_text(&repo.join("renovice/engine_params_builds.hpp"))?)?;
        Ok(Self {
            repo: repo.to_path_buf(),
            commit,
            dirty,
            game_versions: gv,
            tunables: tun,
            seeds,
            engine_damage: ed,
            engine_params: ep,
            texts: HashMap::new(),
        })
    }

    pub fn text(&mut self, rel: &str) -> Result<String, String> {
        if let Some(s) = self.texts.get(rel) {
            return Ok(s.clone());
        }
        let s = read_text(&self.repo.join(rel))?;
        self.texts.insert(rel.to_string(), s.clone());
        Ok(s)
    }

    pub fn game_version_of(&self, build_label: &str) -> (Option<String>, u32) {
        let mut pairs: Vec<(&String, &Value)> = self.game_versions.iter().collect();
        pairs.sort_by_key(|(k, _)| *k);
        let mut gv: Option<String> = None;
        for (date, ver) in pairs {
            if date.as_str() <= build_label {
                if let Some(vs) = ver.as_str() {
                    gv = Some(vs.to_string());
                }
            }
        }
        let n = gv.as_deref().map(gv2n).unwrap_or(0);
        (gv, n)
    }

    pub fn seed_for(&self, game_version: u32) -> Option<u32> {
        let mut best: Option<(u32, u32)> = None;
        for (ver, val) in &self.seeds {
            let vn = gv2n(ver);
            if vn <= game_version {
                if let Some(sv) = val.as_u64() {
                    if best.map(|(bv, _)| vn > bv).unwrap_or(true) {
                        best = Some((vn, sv as u32));
                    }
                }
            }
        }
        best.map(|(_, s)| s)
    }
}
