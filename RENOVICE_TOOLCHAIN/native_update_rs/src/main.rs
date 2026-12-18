//! RENOVICE native update tool (Rust port of renovice_native_update.py).
//! Exit codes: 0 OK, 1 REVIEW, 2 BUILD FAILED, 3 TOOL ERROR.

mod apply;
mod checks;
mod engine_damage;
mod engine_params;
mod image;
mod reloc;
mod source;

use checks::Checker;
use chrono::Local;
use clap::Parser;
use image::Image;
use serde_json::{json, Map, Value};
use sha2::{Digest, Sha256};
use source::{EngineDamageReg, EngineParamsReg, SourceFacts};
use std::collections::{BTreeMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Instant;

const FORMAT: &str = "RENOVICE_NATIVE_UPDATE_REPORT_V1";
const TOOL_VERSION: &str = "1.0.0-rs";
const EXIT_OK: i32 = 0;
const EXIT_REVIEW: i32 = 1;
const EXIT_BUILD: i32 = 2;
const EXIT_ERROR: i32 = 3;

#[derive(Parser, Debug)]
#[command(name = "renovice-native-update")]
struct Args {
    #[arg(long)]
    game: PathBuf,
    #[arg(long)]
    exe: Option<PathBuf>,
    #[arg(long)]
    out: PathBuf,
    #[arg(long)]
    repo: Option<PathBuf>,
    #[arg(long)]
    reference: Vec<PathBuf>,
    #[arg(long)]
    reference_store: Option<PathBuf>,
    #[arg(long)]
    label: Option<String>,
    #[arg(long)]
    apply: bool,
    #[arg(long)]
    build: bool,
    #[arg(long)]
    inputs_from: Option<PathBuf>,
    #[arg(long)]
    no_snapshot: bool,
}

fn workspace_root(start: &Path) -> Option<PathBuf> {
    let mut cur = start.to_path_buf();
    loop {
        if cur.join("WORKSPACE.json").is_file() {
            return Some(cur);
        }
        if !cur.pop() {
            return None;
        }
    }
}

fn default_repo() -> PathBuf {
    let exe_path = std::env::current_exe().unwrap_or_else(|_| PathBuf::from("."));
    let mut cur = exe_path.parent().unwrap_or(Path::new(".")).to_path_buf();
    loop {
        if cur.join("OpenWF/tunables.json").is_file() {
            return cur;
        }
        if !cur.pop() {
            break;
        }
    }
    std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."))
}

fn store_images(store: &Path) -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Ok(entries) = fs::read_dir(store) {
        for entry in entries.flatten() {
            let p = entry.path().join("Warframe.x64.exe");
            if p.is_file() {
                out.push(p);
            }
        }
    }
    out.sort();
    out
}

fn summarize(items: &[Value]) -> Value {
    let mut counts = [0usize; 4]; // unchanged, auto, review, inactive
    let mut by_kind: BTreeMap<String, [usize; 4]> = BTreeMap::new();
    for it in items {
        let idx = match it["status"].as_str().unwrap_or("") {
            "unchanged" => 0,
            "auto" => 1,
            "review" => 2,
            _ => 3,
        };
        counts[idx] += 1;
        let kind = it["kind"].as_str().unwrap_or("other").to_string();
        by_kind.entry(kind).or_insert([0; 4])[idx] += 1;
    }
    let mut bk = Map::new();
    for (k, c) in by_kind {
        bk.insert(
            k,
            json!({"unchanged": c[0], "auto": c[1], "review": c[2], "inactive": c[3]}),
        );
    }
    json!({
        "unchanged": counts[0],
        "auto": counts[1],
        "review": counts[2],
        "inactive": counts[3],
        "by_kind": bk
    })
}

fn allowlist_decision(src: &SourceFacts, build_label: &str, family: u64, sha: &str, items: &[Value]) -> Value {
    let bkey = format!("supported_builds_{}", family);
    let skey = format!("supported_client_sha256_{}", family);
    let builds: Vec<&str> = src
        .tunables
        .get(&bkey)
        .and_then(|v| v.as_array())
        .map(|a| a.iter().filter_map(|x| x.as_str()).collect())
        .unwrap_or_default();
    let digests: Vec<&str> = src
        .tunables
        .get(&skey)
        .and_then(|v| v.as_array())
        .map(|a| a.iter().filter_map(|x| x.as_str()).collect())
        .unwrap_or_default();
    let blocking: Vec<String> = items
        .iter()
        .filter(|it| it["scope"].as_str() == Some("process") && it["status"].as_str() == Some("review"))
        .filter_map(|it| it["id"].as_str().map(String::from))
        .collect();
    let listed_label = builds.contains(&build_label);
    let listed_sha = digests.contains(&sha);
    let already = listed_label && listed_sha;
    let decision = if !blocking.is_empty() {
        "refused"
    } else if already {
        "already"
    } else {
        "add"
    };
    let reason = if !blocking.is_empty() {
        format!(
            "process-scope items need review: the build stays off supported_builds/supported_client_sha256_{}, so the DLL refuses this client (fail closed)",
            family
        )
    } else if already {
        "already allowlisted".to_string()
    } else {
        "every process-scope dependency resolved".to_string()
    };
    json!({
        "decision": decision,
        "build_label": build_label,
        "sha256": sha,
        "family": family,
        "blocking": blocking,
        "listed_label": listed_label,
        "listed_sha256": listed_sha,
        "reason": reason
    })
}

fn write_markdown(report: &Value, path: &Path) -> Result<(), String> {
    let s = &report["summary"];
    let mut lines = vec![
        format!("# RENOVICE native update report: {}", report["exe"]["build_label"].as_str().unwrap_or("")),
        String::new(),
        format!("- Executable: `{}` sha256 `{}`", report["exe"]["path"].as_str().unwrap_or(""), report["exe"]["sha256"].as_str().unwrap_or("")),
        format!("- Reference: {} `{}` ({})", report["reference"]["build_label"].as_str().unwrap_or(""), report["reference"]["sha256"].as_str().unwrap_or(""), report["reference"]["why"].as_str().unwrap_or("")),
        format!("- Result: **{}** (exit {}); allowlist: **{}** ({})", report["result"].as_str().unwrap_or(""), report["exit_code"], report["allowlist"]["decision"].as_str().unwrap_or(""), report["allowlist"]["reason"].as_str().unwrap_or("")),
        String::new(),
        "| Kind | unchanged | auto | review | inactive |".to_string(),
        "|---|---:|---:|---:|---:|".to_string(),
    ];
    if let Some(bk) = s["by_kind"].as_object() {
        for (kind, c) in bk {
            lines.push(format!(
                "| {} | {} | {} | {} | {} |",
                kind, c["unchanged"], c["auto"], c["review"], c["inactive"]
            ));
        }
    }
    lines.push(format!(
        "| **all** | {} | {} | {} | {} |",
        s["unchanged"], s["auto"], s["review"], s["inactive"]
    ));
    for (status, title) in [
        ("review", "Needs review (left out; the feature fails closed)"),
        ("auto", "Auto-relocated"),
    ] {
        let rows: Vec<&Value> = report["items"]
            .as_array()
            .map(|a| a.iter().filter(|it| it["status"].as_str() == Some(status)).collect())
            .unwrap_or_default();
        if rows.is_empty() {
            continue;
        }
        lines.push(String::new());
        lines.push(format!("## {}", title));
        lines.push(String::new());
        for it in rows {
            let where_f = it["source"]["file"].as_str().unwrap_or("");
            let reason = it["reason"].as_str().unwrap_or("");
            lines.push(format!(
                "- **{}** ({}, {}; {}) {} {} -> {} strategy `{}` edit `{}`{}",
                it["id"].as_str().unwrap_or(""),
                it["kind"].as_str().unwrap_or(""),
                it["scope"].as_str().unwrap_or(""),
                it["feature"].as_str().unwrap_or(""),
                where_f,
                it["ref_rva"].as_str().unwrap_or(""),
                it["new_rva"].as_str().unwrap_or(""),
                it["strategy"].as_str().unwrap_or(""),
                it["edit"].as_str().unwrap_or(""),
                if reason.is_empty() { String::new() } else { format!(" - {}", reason) }
            ));
            if let Some(evs) = it["evidence"].as_array() {
                for e in evs.iter().take(6) {
                    lines.push(format!("  - {}", e.as_str().unwrap_or("")));
                }
            }
        }
    }
    let text = lines.join("\n") + "\n";
    fs::write(path, text).map_err(|e| format!("write {}: {}", path.display(), e))
}

fn proposed_rows(
    report: &Value,
    ed_auto: Option<&EngineDamageReg>,
    ep_auto: Option<(&EngineParamsReg, &str)>,
    label: &str,
) -> String {
    let mut out = Vec::new();
    let sha = report["exe"]["sha256"].as_str().unwrap_or("").to_string();
    if let Some(ed) = ed_auto {
        out.push("// renovice/engine_damage_builds.hpp".to_string());
        out.push(engine_damage::row_cpp(label, &[sha.clone()], ed));
        out.push(String::new());
    }
    if let Some((ep, from)) = ep_auto {
        out.push("// renovice/engine_params_builds.hpp".to_string());
        out.push(engine_params::row_cpp(
            label,
            &[sha.clone()],
            ep,
            &format!("carried over from {}", from),
        ));
        out.push(String::new());
    }
    if report["allowlist"]["decision"].as_str() == Some("add") {
        let fam = report["allowlist"]["family"].as_u64().unwrap_or(44);
        let bl = report["allowlist"]["build_label"].as_str().unwrap_or("");
        out.push("// OpenWF/tunables.json".to_string());
        out.push(format!("\"supported_builds_{}\" += \"{}\"", fam, bl));
        out.push(format!("\"supported_client_sha256_{}\" += \"{}\"", fam, sha));
        if let Some(u) = report["facts"].get("undump").filter(|v| v.is_object()) {
            out.push("// RENOVICE_TOOLCHAIN/version44/certified_clients.json".to_string());
            out.push(format!(
                "{{ \"version\": \"{}\", \"sha256\": \"{}\", \"undump_raw\": \"{:x}\", \"undump_rva\": \"{:x}\", \"family\": {} }}",
                bl,
                sha,
                u["raw"].as_u64().unwrap_or(0),
                u["rva"].as_u64().unwrap_or(0),
                fam
            ));
            out.push(String::new());
        }
    }
    if let Some(items) = report["items"].as_array() {
        for it in items {
            if it["status"].as_str() == Some("auto") && it["edit"].as_str() == Some("signature") {
                out.push(format!(
                    "// {}:{}",
                    it["source"]["file"].as_str().unwrap_or(""),
                    it["source"]["line"]
                ));
                out.push(format!("- \"{}\"", it["apply"]["old_pattern"].as_str().unwrap_or("")));
                out.push(format!("+ \"{}\"", it["apply"]["new_pattern"].as_str().unwrap_or("")));
                out.push(String::new());
            }
        }
    }
    out.join("\n") + "\n"
}

fn sha256_file(path: &Path) -> Result<(String, usize), String> {
    let data = fs::read(path).map_err(|e| format!("read {}: {}", path.display(), e))?;
    let mut h = Sha256::new();
    h.update(&data);
    let d = h.finalize();
    let mut s = String::with_capacity(64);
    for b in d {
        use std::fmt::Write;
        let _ = write!(&mut s, "{:02x}", b);
    }
    Ok((s, data.len()))
}

fn snapshot_reference(new_img: &Image, store: &Path) -> Result<String, String> {
    let label = new_img.product_version().unwrap_or_else(|| "unknown".to_string());
    let dest = store.join(format!("{}_{}", label, &new_img.sha256[..12]));
    let exe = dest.join("Warframe.x64.exe");
    if exe.is_file() {
        return Ok(format!("already stored: {}", exe.display()));
    }
    fs::create_dir_all(&dest).map_err(|e| e.to_string())?;
    fs::copy(&new_img.path, &exe).map_err(|e| e.to_string())?;
    let meta = json!({
        "format": "RENOVICE_NATIVE_REFERENCE_V1",
        "build_label": label,
        "sha256": new_img.sha256,
        "bytes": new_img.file.len(),
        "copied_from": new_img.path,
        "copied": Local::now().format("%Y-%m-%dT%H:%M:%S").to_string(),
        "purpose": "reference image for the next native update (read-only copy; never deployed)"
    });
    fs::write(
        dest.join("reference.json"),
        serde_json::to_string_pretty(&meta).unwrap() + "\n",
    )
    .map_err(|e| e.to_string())?;
    Ok(format!("stored {}", exe.display()))
}

fn run_build(repo: &Path, out: &Path, inputs_from: Option<&Path>, client_exe: &Path) -> Result<Value, String> {
    let stage = out.join("stage");
    let script = repo.join("RENOVICE_TOOLCHAIN/native_update/nu_build.ps1");
    let log_path = out.join("build.log");
    let log_file = fs::File::create(&log_path).map_err(|e| e.to_string())?;
    let log_err = log_file.try_clone().map_err(|e| e.to_string())?;
    let t0 = Instant::now();
    let mut cmd = Command::new("powershell.exe");
    cmd.args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-File"])
        .arg(&script)
        .args(["-Repo"])
        .arg(repo)
        .args(["-Stage"])
        .arg(&stage)
        .args(["-ClientExe"])
        .arg(client_exe);
    if let Some(inp) = inputs_from {
        cmd.arg("-InputsFrom").arg(inp);
    }
    let status = cmd
        .stdout(Stdio::from(log_file))
        .stderr(Stdio::from(log_err))
        .status()
        .map_err(|e| e.to_string())?;
    let rc = status.code().unwrap_or(1);
    let mut res = Map::new();
    res.insert("status".into(), json!(if rc == 0 { "PASS" } else { "FAIL" }));
    res.insert("exit".into(), json!(rc));
    res.insert("log".into(), json!(log_path.to_string_lossy()));
    res.insert("seconds".into(), json!(t0.elapsed().as_secs()));
    res.insert(
        "staged_dir".into(),
        if rc == 0 { json!(stage.to_string_lossy()) } else { Value::Null },
    );
    if let Ok(text) = fs::read_to_string(&log_path) {
        for line in text.lines() {
            if line.starts_with("PRIVATE BUILD PASS") {
                res.insert("build_line".into(), json!(line.trim()));
            }
            if line.starts_with("NATIVE UPDATE STAGE PASS") {
                for kv in line.split_whitespace().skip(4) {
                    if let Some((k, v)) = kv.split_once('=') {
                        res.insert(k.to_string(), json!(v));
                    }
                }
            }
        }
    }
    Ok(Value::Object(res))
}

fn main_inner(args: Args) -> Result<(i32, Value), String> {
    let out = fs::canonicalize(&args.out).unwrap_or_else(|_| args.out.clone());
    let game = fs::canonicalize(&args.game).unwrap_or_else(|_| args.game.clone());
    let exe = args
        .exe
        .clone()
        .unwrap_or_else(|| game.join("Warframe.x64.exe"));
    if !exe.is_file() {
        return Err(format!("no client executable at {}", exe.display()));
    }
    if out == game || out.starts_with(&game) {
        return Err("the output folder must not be inside the game folder".to_string());
    }
    fs::create_dir_all(&out).map_err(|e| e.to_string())?;

    let repo = args.repo.clone().unwrap_or_else(default_repo);
    let store = args.reference_store.clone().unwrap_or_else(|| {
        workspace_root(&repo)
            .unwrap_or_else(|| repo.clone())
            .join("work/native-update/reference")
    });

    let t0 = Instant::now();
    let new_img = Image::load(&exe)?;
    let mut src = SourceFacts::load(&repo)?;

    let mut certified: HashSet<String> = HashSet::new();
    for (k, v) in &src.tunables {
        if k.starts_with("supported_client_sha256_") {
            if let Some(arr) = v.as_array() {
                for d in arr.iter().filter_map(|x| x.as_str()) {
                    certified.insert(d.to_string());
                }
            }
        }
    }

    let mut candidate_paths = args.reference.clone();
    for p in store_images(&store) {
        if !candidate_paths.contains(&p) {
            candidate_paths.push(p);
        }
    }
    let mut loaded_refs: Vec<Image> = Vec::new();
    let exe_canon = fs::canonicalize(&exe).ok();
    for p in &candidate_paths {
        let p_canon = fs::canonicalize(p).ok();
        if exe_canon.is_some() && p_canon == exe_canon {
            loaded_refs.push(Image::from_bytes(new_img.file.clone(), new_img.path.clone())?);
        } else if let Ok(img) = Image::load(p) {
            loaded_refs.push(img);
        }
    }

    let (ref_idx, why) = if !args.reference.is_empty() {
        if loaded_refs.is_empty() {
            return Err(format!("failed to load --reference {}", args.reference[0].display()));
        }
        (0usize, format!("--reference {}", args.reference[0].display()))
    } else {
        let reg_ep: HashSet<&str> = src
            .engine_params
            .iter()
            .flat_map(|b| b.digests.iter().map(|s| s.as_str()))
            .collect();
        if let Some(i) = loaded_refs
            .iter()
            .position(|img| img.sha256 == new_img.sha256 && certified.contains(&img.sha256))
        {
            (i, "the installed image itself is a stored certified reference".to_string())
        } else {
            let best = loaded_refs
                .iter()
                .enumerate()
                .filter(|(_, img)| certified.contains(&img.sha256))
                .max_by(|(_, a), (_, b)| {
                    let ka = (reg_ep.contains(a.sha256.as_str()), a.product_version().unwrap_or_default());
                    let kb = (reg_ep.contains(b.sha256.as_str()), b.product_version().unwrap_or_default());
                    ka.cmp(&kb)
                })
                .map(|(i, _)| i);
            match best {
                Some(i) => (i, format!("newest certified image in {}", store.display())),
                None => {
                    return Err(format!(
                        "no reference image: no certified image in {}",
                        store.display()
                    ));
                }
            }
        }
    };

    let ref_img = loaded_refs.remove(ref_idx);
    let extra_refs: Vec<Image> = loaded_refs
        .into_iter()
        .filter(|img| img.sha256 != ref_img.sha256 && certified.contains(&img.sha256))
        .collect();

    let check_out = Checker::new(&mut src, &ref_img, &new_img, &extra_refs, &[]).run()?;
    let summary = summarize(&check_out.items);
    let allowlist = allowlist_decision(&src, &check_out.build_label, check_out.family, &new_img.sha256, &check_out.items);
    let has_review = check_out
        .items
        .iter()
        .any(|it| it["status"].as_str() == Some("review"));
    let mut exit_code = if has_review { EXIT_REVIEW } else { EXIT_OK };
    let mut result_str = if has_review { "REVIEW" } else { "OK" };
    let label = args
        .label
        .clone()
        .unwrap_or_else(|| format!("{}.x {}", check_out.family, check_out.build_label));

    let also_checked: Vec<Value> = extra_refs
        .iter()
        .map(|i| json!({"path": i.path, "sha256": i.sha256}))
        .collect();

    let mut report = json!({
        "format": FORMAT,
        "tool_version": TOOL_VERSION,
        "generated": Local::now().format("%Y-%m-%dT%H:%M:%S").to_string(),
        "game_dir": game.to_string_lossy(),
        "exe": {
            "path": exe.to_string_lossy(),
            "sha256": new_img.sha256,
            "bytes": new_img.file.len(),
            "build_label": check_out.build_label,
            "game_version": check_out.game_version,
            "family": check_out.family,
            "seed": check_out.seed.map(|s| format!("0x{:08x}", s))
        },
        "reference": {
            "path": ref_img.path,
            "sha256": ref_img.sha256,
            "build_label": ref_img.product_version(),
            "why": why,
            "also_checked": also_checked
        },
        "repo": {
            "path": repo.to_string_lossy(),
            "commit": src.commit,
            "dirty": src.dirty
        },
        "facts": check_out.facts,
        "items": check_out.items,
        "tables": check_out.tables,
        "summary": summary,
        "allowlist": allowlist,
        "exe_sha256": new_img.sha256,
        "counts": {
            "unchanged": summary["unchanged"],
            "auto": summary["auto"],
            "review": summary["review"],
            "inactive": summary["inactive"]
        },
        "exit_code": exit_code,
        "result": result_str,
        "seconds": (t0.elapsed().as_secs_f64() * 10.0).round() / 10.0,
        "row_label": label
    });

    let ep_ref = check_out
        .ep_auto
        .as_ref()
        .map(|(r, from)| (r, from.as_str()));
    fs::write(
        out.join("proposed_rows.txt"),
        proposed_rows(&report, check_out.ed_auto.as_ref(), ep_ref, &label),
    )
    .map_err(|e| e.to_string())?;

    let note = format!(
        "{} (native update tool {})",
        check_out.build_label,
        Local::now().format("%Y-%m-%d")
    );
    if args.apply {
        let (files, log) = apply::apply(
            &repo,
            &report,
            check_out.ed_auto.as_ref(),
            ep_ref,
            &label,
            &note,
        )?;
        report["applied"] = json!({"files": files, "log": log});
    }
    if args.build {
        if !args.apply {
            return Err("--build requires --apply".to_string());
        }
        let b = run_build(&repo, &out, args.inputs_from.as_deref(), &exe)?;
        if b["status"].as_str() != Some("PASS") {
            exit_code = EXIT_BUILD;
            result_str = "BUILD FAILED";
            report["exit_code"] = json!(exit_code);
            report["result"] = json!(result_str);
        } else {
            let mut staged = Vec::new();
            for (rel, inst) in [
                ("stage/wtsapi32.dll", "WTSAPI32.dll"),
                ("stage/OpenWF/Hotfix.owf", "OpenWF/Hotfix.owf"),
            ] {
                let (sha, bytes) = sha256_file(&out.join(rel))?;
                staged.push(json!({"path": rel, "install_path": inst, "sha256": sha, "bytes": bytes}));
            }
            report["staged_files"] = Value::Array(staged);
        }
        report["build"] = b;
    }
    if !args.no_snapshot
        && matches!(report["allowlist"]["decision"].as_str(), Some("add" | "already"))
        && (exit_code == EXIT_OK || exit_code == EXIT_REVIEW)
    {
        if let Ok(snap) = snapshot_reference(&new_img, &store) {
            report["reference_snapshot"] = json!(snap);
        }
    }

    fs::write(
        out.join("native_update_report.json"),
        serde_json::to_string_pretty(&report).unwrap() + "\n",
    )
    .map_err(|e| e.to_string())?;
    write_markdown(&report, &out.join("native_update_report.md"))?;

    println!(
        "NATIVE UPDATE {} build={} unchanged={} auto={} review={} inactive={} allowlist={} report={}",
        result_str,
        report["exe"]["build_label"].as_str().unwrap_or(""),
        summary["unchanged"],
        summary["auto"],
        summary["review"],
        summary["inactive"],
        report["allowlist"]["decision"].as_str().unwrap_or(""),
        out.join("native_update_report.json").display()
    );
    Ok((exit_code, report))
}

fn main() {
    let args = Args::parse();
    match main_inner(args) {
        Ok((code, _)) => std::process::exit(code),
        Err(e) => {
            eprintln!("NATIVE UPDATE TOOL ERROR {}", e);
            std::process::exit(EXIT_ERROR);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_gv2n_and_name_hash() {
        assert_eq!(source::gv2n("44.1.3"), 440103);
        assert_eq!(source::gv2n("44"), 440000);
        // Deterministic DE name hash check
        let h1 = source::name_hash("GetHealth", 0x768E_5ED0);
        let h2 = source::name_hash("GetHealth", 0x768E_5ED0);
        assert_eq!(h1, h2);
        assert_ne!(h1, 0);
    }

    #[test]
    fn test_jsonc_parser() {
        let j = source::loads_jsonc("{\n // comment\n \"a\": 0x10,\n \"b\": [1, 2,],\n}").unwrap();
        assert_eq!(j["a"].as_u64(), Some(16));
        assert_eq!(j["b"][1].as_u64(), Some(2));
    }

    #[test]
    fn test_scan_bytes_wildcards() {
        let hay = [0x48u8, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10];
        let pat = image::pattern_tokens("48 89 ? 24");
        let hits = image::scan_bytes(&hay, &pat, None, 0, hay.len());
        assert_eq!(hits, vec![0, 5]);
    }
}
