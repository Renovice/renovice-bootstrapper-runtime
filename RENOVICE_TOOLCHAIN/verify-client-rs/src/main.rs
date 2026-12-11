mod headers;
mod pe;
mod scanner;

use clap::Parser;
use serde::Deserialize;
use sha2::{Digest, Sha256};
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::Instant;

#[derive(Parser, Debug)]
#[command(
    name = "verify_client",
    about = "Pure-Rust offline Warframe client & WTSAPI32.dll compatibility verifier (U44/U45+)"
)]
struct Cli {
    /// Path to Warframe.x64.exe (can also be passed as --exe)
    #[arg(value_name = "EXE_PATH")]
    exe_pos: Option<PathBuf>,

    /// Path to Warframe.x64.exe
    #[arg(long = "exe", alias = "ExePath", value_name = "PATH")]
    exe_flag: Option<PathBuf>,

    /// Path to WTSAPI32.dll proxy (defaults to <repo>/WTSAPI32.dll)
    #[arg(long = "proxy", alias = "ProxyDllPath", value_name = "PATH")]
    proxy_dll: Option<PathBuf>,

    /// Optional positional WTSAPI32.dll path
    #[arg(value_name = "PROXY_DLL")]
    proxy_pos: Option<PathBuf>,

    /// Path to bootstrapper-runtime repository root (auto-detected if omitted)
    #[arg(long = "repo", value_name = "DIR")]
    repo: Option<PathBuf>,

    /// Path to certified_clients.json (defaults to <repo>/RENOVICE_TOOLCHAIN/version44/certified_clients.json)
    #[arg(long = "certified", value_name = "FILE")]
    certified: Option<PathBuf>,
}

#[derive(Debug, Deserialize)]
struct CertifiedClient {
    version: String,
    sha256: String,
    undump_raw: String,
    undump_rva: String,
    #[serde(default = "default_family")]
    family: u32,
}

fn default_family() -> u32 {
    44
}

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    let mut out = String::with_capacity(64);
    for b in digest {
        out.push_str(&format!("{b:02x}"));
    }
    out
}

fn detect_repo_root(explicit: Option<PathBuf>) -> Result<PathBuf, String> {
    if let Some(dir) = explicit {
        if dir.join("main.cpp").is_file() && dir.join("renovice/injection_core.hpp").is_file() {
            return Ok(dir);
        }
        return Err(format!(
            "explicit --repo `{}` does not look like bootstrapper-runtime",
            dir.display()
        ));
    }
    let mut seeds = Vec::new();
    if let Ok(exe) = std::env::current_exe() {
        if let Some(p) = exe.parent() {
            seeds.push(p.to_path_buf());
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        seeds.push(cwd);
    }
    for seed in seeds {
        let mut cur: Option<&Path> = Some(seed.as_path());
        while let Some(dir) = cur {
            if dir.join("main.cpp").is_file() && dir.join("renovice/injection_core.hpp").is_file() {
                return Ok(dir.to_path_buf());
            }
            cur = dir.parent();
        }
    }
    Err("could not auto-detect bootstrapper-runtime root; pass --repo <DIR>".to_string())
}

fn run() -> Result<(), String> {
    let started = Instant::now();
    let cli = Cli::parse();

    let exe_path = cli
        .exe_flag
        .or(cli.exe_pos)
        .ok_or_else(|| "missing Warframe.x64.exe path (pass <EXE_PATH> or --exe <PATH>)".to_string())?;
    let repo_root = detect_repo_root(cli.repo)?;
    let proxy_path = cli
        .proxy_dll
        .or(cli.proxy_pos)
        .unwrap_or_else(|| repo_root.join("WTSAPI32.dll"));
    let certified_path = cli
        .certified
        .unwrap_or_else(|| repo_root.join("RENOVICE_TOOLCHAIN/version44/certified_clients.json"));

    // 1. Load certified clients registry.
    let certified_text = fs::read_to_string(&certified_path)
        .map_err(|e| format!("failed to read {}: {e}", certified_path.display()))?;
    let certified: Vec<CertifiedClient> = serde_json::from_str(&certified_text)
        .map_err(|e| format!("invalid {}: {e}", certified_path.display()))?;

    // 2. Read & map Warframe.x64.exe, check ProductVersion + SHA-256 certification.
    let exe_bytes = fs::read(&exe_path)
        .map_err(|e| format!("failed to read {}: {e}", exe_path.display()))?;
    let actual_sha256 = sha256_hex(&exe_bytes);
    let mapped_exe = pe::map_image(&exe_bytes)?;
    let actual_version = pe::read_product_version(&mapped_exe)?;

    let version_candidates: Vec<&CertifiedClient> = certified
        .iter()
        .filter(|c| c.version == actual_version)
        .collect();
    if version_candidates.is_empty() {
        let known: Vec<String> = certified
            .iter()
            .map(|c| c.version.clone())
            .collect::<BTreeSet<_>>()
            .into_iter()
            .collect();
        return Err(format!(
            "Client version is not certified: actual={actual_version} certified={}",
            known.join(",")
        ));
    }
    let expected = version_candidates
        .iter()
        .copied()
        .find(|c| c.sha256.eq_ignore_ascii_case(&actual_sha256))
        .ok_or_else(|| {
            let expected_list: Vec<&str> =
                version_candidates.iter().map(|c| c.sha256.as_str()).collect();
            format!(
                "Client SHA256 mismatch for version {actual_version}: expected one of {} actual={actual_sha256}",
                expected_list.join(",")
            )
        })?;

    // 3. Pure-Rust PE WTS import / proxy export coverage check (replaces dumpbin).
    let proxy_bytes = fs::read(&proxy_path)
        .map_err(|e| format!("failed to read proxy DLL {}: {e}", proxy_path.display()))?;
    let mapped_proxy = pe::map_image(&proxy_bytes)?;
    let client_wts_imports: Vec<String> = pe::list_named_imports(&mapped_exe, "wtsapi32.dll")?
        .into_iter()
        .filter(|name| name.starts_with("WTS"))
        .collect();
    if client_wts_imports.is_empty() {
        return Err("Client WTS import scan returned no named WTS* imports".to_string());
    }
    let proxy_exports: BTreeSet<String> = pe::list_named_exports(&mapped_proxy)?
        .into_iter()
        .collect();
    let missing: Vec<&str> = client_wts_imports
        .iter()
        .filter(|name| !proxy_exports.contains(name.as_str()))
        .map(|s| s.as_str())
        .collect();
    if !missing.is_empty() {
        return Err(format!(
            "Proxy is missing client-required WTS exports: {}",
            missing.join(", ")
        ));
    }
    println!(
        "PASS\tWTS proxy export coverage imports={} names={}",
        client_wts_imports.len(),
        client_wts_imports.join(",")
    );

    // 4. Parse C++ header signatures live and run full executable scan.
    let sigs = headers::HeaderSignatures::load_from_repo(&repo_root)?;
    let undump_raw = usize::from_str_radix(&expected.undump_raw, 16)
        .map_err(|e| format!("invalid undump_raw `{}`: {e}", expected.undump_raw))?;
    let undump_rva = usize::from_str_radix(&expected.undump_rva, 16)
        .map_err(|e| format!("invalid undump_rva `{}`: {e}", expected.undump_rva))?;

    let scan_ok = scanner::run_client_scan(
        &exe_bytes,
        &mapped_exe,
        &sigs,
        undump_raw,
        undump_rva,
        expected.family,
    )?;
    if !scan_ok {
        return Err("Version 44/45 executable scan failed".to_string());
    }

    // 5. Source-data checks (10 checks matching verify_client_44.ps1).
    let seed_data = fs::read_to_string(repo_root.join("OpenWF/vv/wf_fnv_2_initial.json"))
        .map_err(|e| format!("failed to read wf_fnv_2_initial.json: {e}"))?;
    let tunable_data = fs::read_to_string(repo_root.join("OpenWF/tunables.json"))
        .map_err(|e| format!("failed to read tunables.json: {e}"))?;
    let main_source = fs::read_to_string(repo_root.join("main.cpp"))
        .map_err(|e| format!("failed to read main.cpp: {e}"))?;

    let data_checks: [(&str, bool); 10] = [
        ("U44 seed", seed_data.contains("\"44.0.0\": 1989041872")),
        ("U45 seed", seed_data.contains("\"45.0.0\": 2932869304")),
        (
            "U46 coarse cutoff",
            tunable_data.contains("\"toonew\": { \"$gv\": \"46.0.0\" }"),
        ),
        ("U44 exact build", tunable_data.contains("\"2026.09.24.13.29\"")),
        (
            "U44 exact executable hash",
            tunable_data
                .contains("\"45fa6ad0769cc8ca7fa7e0ffdee65c0c0932e11744146781ad18c45b16e4a81c\""),
        ),
        ("U45 exact build", tunable_data.contains("\"2026.12.08.23.26\"")),
        (
            "U45 exact executable hash",
            tunable_data
                .contains("\"c9a5cbfebff77f1aa14d286b8aed26426d45d4bcd3455c03632472e34ac4219c\""),
        ),
        (
            "Source exact build gate",
            main_source.contains("supported_builds_44")
                && main_source.contains("supported_builds_45")
                && main_source.contains("joaat::hashRange(build_version, 16)"),
        ),
        (
            "Source exact hash gate",
            main_source.contains("supported_client_sha256_44")
                && main_source.contains("supported_client_sha256_45")
                && main_source.contains("sha256::hash(executable_reader)"),
        ),
        (
            "Existing U43 gate retained",
            main_source.contains("supported_client_sha256_43"),
        ),
    ];

    let mut failed = 0usize;
    for (label, ok) in &data_checks {
        println!("{}\t{}", if *ok { "PASS" } else { "FAIL" }, label);
        if !*ok {
            failed += 1;
        }
    }
    if failed != 0 {
        return Err(format!("Version 44/45 source-data gate failed: failures={failed}"));
    }

    println!(
        "V44 COMPATIBILITY PASS version={} sha256={} undump_rva=0x{} data_checks={} elapsed_ms={}",
        actual_version,
        actual_sha256,
        expected.undump_rva,
        data_checks.len(),
        started.elapsed().as_millis()
    );
    Ok(())
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("VERIFY CLIENT FAIL: {msg}");
            ExitCode::FAILURE
        }
    }
}
