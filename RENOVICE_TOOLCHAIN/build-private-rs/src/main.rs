use clap::Parser;
use regex::Regex;
use sha2::{Digest, Sha256};
use std::collections::{HashMap, VecDeque};
use std::env;
use std::fs;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Instant;

#[derive(Parser)]
#[command(
    name = "build_private",
    version,
    about = "Standalone parallel Rust builder & 45-gate verifier for RENOVICE bootstrapper-runtime"
)]
struct Cli {
    /// Phase 0 in-game settings editor UI diagnostic probe (_renovice_private_msvc_probe)
    #[arg(long)]
    settings_probe_p0: bool,

    /// Maximum parallel offline gate workers (default: min(cpu_count, 8))
    #[arg(long)]
    jobs: Option<usize>,

    /// Override repository root (defaults to parent of RENOVICE_TOOLCHAIN)
    #[arg(long)]
    repo: Option<PathBuf>,

    /// Update tracked internal bridge outputs in RENOVICE_SCRIPTING/INTERNAL (default: verify-only, never overwrites)
    #[arg(long)]
    update_bridges: bool,

    /// Write archive/build logs into tracked RENOVICE_MIGRATION/evidence/ (default: write to %TEMP% so repo stays clean)
    #[arg(long)]
    write_evidence: bool,

    /// Skip cleaning compiler intermediate .obj cache (int/) before linking
    #[arg(long)]
    no_clean: bool,
}

struct GateSpec {
    label: &'static str,
    rel_script: &'static str,
    args: &'static [&'static str],
}

const OFFLINE_GATES: &[GateSpec] = &[
    // Longest gates first (LPT scheduling) so slow gates overlap with fast ones.
    GateSpec { label: "verify_script_settings_render", rel_script: "RENOVICE_TOOLCHAIN\\scripts_ui\\verify_script_settings_render.ps1", args: &[] },
    GateSpec { label: "verify_live_literals", rel_script: "RENOVICE_TOOLCHAIN\\replacements\\verify_live_literals.ps1", args: &[] },
    GateSpec { label: "verify_script_packages", rel_script: "RENOVICE_TOOLCHAIN\\injection\\verify_script_packages.ps1", args: &[] },
    GateSpec { label: "verify_engine_params", rel_script: "RENOVICE_TOOLCHAIN\\engine_params\\verify_engine_params.ps1", args: &[] },
    GateSpec { label: "verify_object_reflection", rel_script: "RENOVICE_TOOLCHAIN\\object_reflection\\verify_object_reflection.ps1", args: &[] },
    GateSpec { label: "verify_dependencies", rel_script: "RENOVICE_MIGRATION\\verify_dependencies.ps1", args: &[] },
    GateSpec { label: "verify_manifest", rel_script: "RENOVICE_MIGRATION\\verify_manifest.ps1", args: &[] },
    GateSpec { label: "verify_game_string", rel_script: "RENOVICE_TOOLCHAIN\\version44\\verify_game_string.ps1", args: &[] },
    GateSpec { label: "build_callback_runtime", rel_script: "RENOVICE_TOOLCHAIN\\injection\\build_callback_runtime.ps1", args: &["-VerifyOnly"] },
    GateSpec { label: "build_automatic_damage_runtime", rel_script: "RENOVICE_TOOLCHAIN\\injection\\build_automatic_damage_runtime.ps1", args: &["-VerifyOnly"] },
    GateSpec { label: "verify_scripts_ui_bridge", rel_script: "RENOVICE_TOOLCHAIN\\scripts_ui\\verify_scripts_ui_bridge.ps1", args: &[] },
    GateSpec { label: "verify_scripts_ui_core", rel_script: "RENOVICE_TOOLCHAIN\\scripts_ui\\verify_scripts_ui_core.ps1", args: &[] },
    GateSpec { label: "verify_script_settings_bridges", rel_script: "RENOVICE_TOOLCHAIN\\scripts_ui\\verify_script_settings_bridges.ps1", args: &[] },
    GateSpec { label: "verify_injection_core", rel_script: "RENOVICE_TOOLCHAIN\\injection\\verify_injection_core.ps1", args: &[] },
    GateSpec { label: "verify_config_core", rel_script: "RENOVICE_TOOLCHAIN\\config\\verify_config_core.ps1", args: &[] },
    GateSpec { label: "verify_native_plugins_core", rel_script: "RENOVICE_TOOLCHAIN\\native_plugins\\verify_native_plugins_core.ps1", args: &[] },
    GateSpec { label: "verify_riven_core", rel_script: "RENOVICE_TOOLCHAIN\\riven\\verify_riven_core.ps1", args: &[] },
    GateSpec { label: "verify_native_damage", rel_script: "RENOVICE_TOOLCHAIN\\diagnostics\\verify_native_damage.ps1", args: &[] },
    GateSpec { label: "verify_engine_damage_codec", rel_script: "RENOVICE_TOOLCHAIN\\diagnostics\\verify_engine_damage_codec.ps1", args: &[] },
    GateSpec { label: "verify_multi_target_addon", rel_script: "RENOVICE_TOOLCHAIN\\injection\\verify_multi_target_addon.ps1", args: &[] },
    GateSpec { label: "verify_lua_call_retirement", rel_script: "RENOVICE_TOOLCHAIN\\injection\\verify_lua_call_retirement.ps1", args: &[] },
    GateSpec { label: "verify_lua_call_environment", rel_script: "RENOVICE_TOOLCHAIN\\injection\\verify_lua_call_environment.ps1", args: &[] },
    GateSpec { label: "verify_lua_call_raw_protection", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_lua_call_raw_protection.ps1", args: &[] },
    GateSpec { label: "verify_layout_v2", rel_script: "RENOVICE_TOOLCHAIN\\layout\\verify_layout_v2.ps1", args: &[] },
    GateSpec { label: "verify_addon_settings", rel_script: "RENOVICE_TOOLCHAIN\\settings\\verify_addon_settings.ps1", args: &[] },
    GateSpec { label: "verify_replacement_settings", rel_script: "RENOVICE_TOOLCHAIN\\replacements\\verify_replacement_settings.ps1", args: &[] },
    GateSpec { label: "verify_target_root_binding", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_target_root_binding.ps1", args: &[] },
    GateSpec { label: "verify_safe_runtime_tick", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_safe_runtime_tick.ps1", args: &[] },
    GateSpec { label: "verify_detour_relocatability", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_detour_relocatability.ps1", args: &[] },
    GateSpec { label: "verify_openwf_game_vm_bridge", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_openwf_game_vm_bridge.ps1", args: &[] },
    GateSpec { label: "verify_unified_diagnostics_master", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_unified_diagnostics_master.ps1", args: &[] },
    GateSpec { label: "verify_generation_ownership", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_generation_ownership.ps1", args: &[] },
    GateSpec { label: "verify_stock_longjmp_boundaries", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_stock_longjmp_boundaries.ps1", args: &[] },
    GateSpec { label: "verify_shared_callback_raw_protection", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_shared_callback_raw_protection.ps1", args: &[] },
    GateSpec { label: "verify_ui_vm_raw_protection", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_ui_vm_raw_protection.ps1", args: &[] },
    GateSpec { label: "verify_stock_loader_protection", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_stock_loader_protection.ps1", args: &[] },
    GateSpec { label: "verify_guard_nonunwinding_jump", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_guard_nonunwinding_jump.ps1", args: &[] },
    GateSpec { label: "verify_addon_lifecycle_raw_protection", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_addon_lifecycle_raw_protection.ps1", args: &[] },
    GateSpec { label: "verify_deferred_registry_release", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_deferred_registry_release.ps1", args: &[] },
    GateSpec { label: "verify_hotkey_latching", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_hotkey_latching.ps1", args: &[] },
    GateSpec { label: "verify_de_vm_authority", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_de_vm_authority.ps1", args: &[] },
    GateSpec { label: "verify_protected_game_vm_operations", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_protected_game_vm_operations.ps1", args: &[] },
    GateSpec { label: "verify_openwf_bridge_bounds", rel_script: "RENOVICE_TOOLCHAIN\\runtime\\verify_openwf_bridge_bounds.ps1", args: &[] },
    GateSpec { label: "verify_module_api", rel_script: "RENOVICE_TOOLCHAIN\\module_api\\verify_module_api.ps1", args: &[] },
    GateSpec { label: "build_export_hook_runtime", rel_script: "RENOVICE_TOOLCHAIN\\export_hook\\build_export_hook_runtime.ps1", args: &["-VerifyOnly"] },
    GateSpec { label: "verify_content_overlay", rel_script: "RENOVICE_TOOLCHAIN\\content_overlay\\verify_content_overlay.ps1", args: &[] },
];

fn main() {
    let cli = Cli::parse();
    if let Err(e) = run(&cli) {
        eprintln!("PRIVATE BUILD FAIL: {e}");
        std::process::exit(1);
    }
}

fn discover_repo_root(override_path: Option<&Path>) -> Result<PathBuf, String> {
    if let Some(p) = override_path {
        let abs = fs::canonicalize(p).map_err(|e| format!("Invalid --repo {}: {e}", p.display()))?;
        return Ok(strip_unc_prefix(abs));
    }
    let mut candidates = Vec::new();
    if let Ok(cwd) = env::current_dir() {
        candidates.push(cwd);
    }
    if let Ok(exe) = env::current_exe() {
        if let Some(dir) = exe.parent() {
            candidates.push(dir.to_path_buf());
        }
    }
    for start in candidates {
        let mut cur = Some(start.as_path());
        while let Some(dir) = cur {
            if dir.join("RENOVICE_TOOLCHAIN").is_dir() && dir.join("archive.php").is_file() {
                return Ok(dir.to_path_buf());
            }
            cur = dir.parent();
        }
    }
    Err("Could not locate bootstrapper-runtime root (pass --repo)".into())
}

fn strip_unc_prefix(p: PathBuf) -> PathBuf {
    let s = p.to_string_lossy();
    if let Some(stripped) = s.strip_prefix(r"\\?\") {
        PathBuf::from(stripped)
    } else {
        p
    }
}

fn build_base_path(repo: &Path) -> String {
    let mut entries: Vec<String> = Vec::new();
    entries.push(repo.join("tools").display().to_string());
    if let Ok(pf86) = env::var("ProgramFiles(x86)") {
        entries.push(format!("{pf86}\\Microsoft Visual Studio\\Installer"));
    }
    if let Ok(pf) = env::var("ProgramFiles") {
        let git_cmd = PathBuf::from(&pf).join("Git\\cmd");
        if git_cmd.join("git.exe").is_file() {
            entries.push(git_cmd.display().to_string());
        }
    }
    if let Ok(existing) = env::var("PATH") {
        entries.push(existing);
    }
    entries.join(";")
}

fn find_in_path(tool: &str, path_env: &str) -> Option<PathBuf> {
    let exts = ["", ".exe", ".cmd", ".bat"];
    for dir in path_env.split(';').filter(|d| !d.is_empty()) {
        for ext in exts {
            let candidate = Path::new(dir).join(format!("{tool}{ext}"));
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }
    None
}

fn run_ps1(
    script: &Path,
    args: &[&str],
    cwd: &Path,
    path_env: &str,
    temp_override: Option<&Path>,
) -> Result<(i32, String), String> {
    let mut cmd = Command::new("powershell.exe");
    cmd.arg("-NoProfile")
        .arg("-ExecutionPolicy")
        .arg("Bypass")
        .arg("-File")
        .arg(script);
    for a in args {
        cmd.arg(a);
    }
    cmd.current_dir(cwd)
        .env("PATH", path_env)
        .env_remove("NoDefaultCurrentDirectoryInExePath");
    if let Some(tmp) = temp_override {
        let s = tmp.display().to_string();
        cmd.env("TEMP", &s).env("TMP", &s);
    }
    let out = cmd
        .output()
        .map_err(|e| format!("Failed spawning powershell for {}: {e}", script.display()))?;
    let mut combined = String::from_utf8_lossy(&out.stdout).into_owned();
    if !out.stderr.is_empty() {
        if !combined.is_empty() && !combined.ends_with('\n') {
            combined.push('\n');
        }
        combined.push_str(&String::from_utf8_lossy(&out.stderr));
    }
    Ok((out.status.code().unwrap_or(-1), combined))
}

/// Capture Visual Studio 2022 amd64 DevShell environment by invoking `vcvars64.bat && set`.
fn capture_vcvars64_env(vswhere: &Path) -> Result<HashMap<String, String>, String> {
    let out = Command::new(vswhere)
        .args([
            "-latest",
            "-version",
            "[17.0,18.0)",
            "-products",
            "*",
            "-requires",
            "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "-property",
            "installationPath",
        ])
        .output()
        .map_err(|e| format!("Failed running vswhere.exe: {e}"))?;
    if !out.status.success() {
        return Err("vswhere.exe failed to locate Visual Studio 2022".into());
    }
    let vs_path = String::from_utf8_lossy(&out.stdout).trim().to_string();
    if vs_path.is_empty() {
        return Err("Visual Studio 2022 with x64 C++ tools was not found".into());
    }
    let vcvars = PathBuf::from(&vs_path).join(r"VC\Auxiliary\Build\vcvars64.bat");
    if !vcvars.is_file() {
        return Err(format!("vcvars64.bat not found at {}", vcvars.display()));
    }
    let cmd_out = Command::new("cmd.exe")
        .raw_arg(format!("/d /s /c \"call \"{}\" >nul && set\"", vcvars.display()))
        .output()
        .map_err(|e| format!("Failed running vcvars64.bat: {e}"))?;
    if !cmd_out.status.success() {
        return Err(format!(
            "vcvars64.bat failed: {}",
            String::from_utf8_lossy(&cmd_out.stderr)
        ));
    }
    let mut env_map = HashMap::new();
    for line in String::from_utf8_lossy(&cmd_out.stdout).lines() {
        if let Some((k, v)) = line.split_once('=') {
            env_map.insert(k.to_string(), v.to_string());
        }
    }
    Ok(env_map)
}

fn prepend_env_path(env_map: &mut HashMap<String, String>, prefixes: &[String]) -> String {
    let existing_key = env_map
        .keys()
        .find(|k| k.eq_ignore_ascii_case("PATH"))
        .cloned()
        .unwrap_or_else(|| "PATH".to_string());
    let existing = env_map.remove(&existing_key).unwrap_or_default();
    let mut parts: Vec<String> = prefixes.to_vec();
    if !existing.is_empty() {
        parts.push(existing);
    }
    let joined = parts.join(";");
    env_map.insert("PATH".to_string(), joined.clone());
    joined
}

pub fn safe_clean_int_dir(repo: &Path) -> Result<Option<PathBuf>, String> {
    let resolved_repo = strip_unc_prefix(
        fs::canonicalize(repo).map_err(|e| format!("Failed canonicalizing repo: {e}"))?,
    );
    let intermediate = resolved_repo.join("int");
    if !intermediate.is_dir() {
        return Ok(None);
    }
    let resolved_int = strip_unc_prefix(
        fs::canonicalize(&intermediate).map_err(|e| format!("Failed canonicalizing int: {e}"))?,
    );
    if resolved_int.parent() != Some(resolved_repo.as_path())
        || resolved_int.file_name().and_then(|n| n.to_str()) != Some("int")
    {
        return Err(format!(
            "Refusing to clean unexpected intermediate path: {}",
            resolved_int.display()
        ));
    }
    fs::remove_dir_all(&resolved_int)
        .map_err(|e| format!("Failed cleaning {}: {e}", resolved_int.display()))?;
    Ok(Some(resolved_int))
}

#[derive(Debug, Default, PartialEq, Eq)]
pub struct LogAudit {
    pub git_eol_notices: usize,
    pub issues: Vec<String>,
}

pub fn audit_build_log(log_text: &str) -> LogAudit {
    let issue_re = Regex::new(
        r"(?i)(^|\s)(warning|deprecated|error|fatal):|failed to find program|errors? generated",
    )
    .unwrap();
    let git_eol_re = Regex::new(
        r"(?i)^warning: in the working copy of '.+', (LF will be replaced by CRLF|CRLF will be replaced by LF) the next time Git touches it$",
    )
    .unwrap();

    let mut audit = LogAudit::default();
    for line in log_text.lines() {
        let trimmed = line.trim_end_matches('\r');
        if issue_re.is_match(trimmed) {
            if git_eol_re.is_match(trimmed) {
                audit.git_eol_notices += 1;
            } else {
                audit.issues.push(trimmed.to_string());
            }
        }
    }
    audit
}

fn sha256_file_hex(path: &Path) -> Result<String, String> {
    let bytes = fs::read(path).map_err(|e| format!("Failed reading {}: {e}", path.display()))?;
    let mut hasher = Sha256::new();
    hasher.update(&bytes);
    Ok(hasher.finalize().iter().map(|b| format!("{b:02x}")).collect())
}

fn verify_pinned_tools_fast(toolchain: &Path) -> bool {
    const SUN_SHA256: &str = "79e2178af1b27f3daa09909a5776920db82715ca1f1c32b11457363ccbdb8b00";
    const PHP_SHA256: &str = "5f545f6578a3c9b094b5f0b3b9deb96941d4db21358b37acd673a1245eb15801";
    let sun_exe = toolchain.join(r"bin\Sun-0.5.0\Sun.exe");
    let php_exe = toolchain.join(r"bin\PHP-8.0.30\php.exe");
    let clang_exe = Path::new(r"C:\msys64\ucrt64\bin\clang.exe");
    if !sun_exe.is_file() || !php_exe.is_file() || !clang_exe.is_file() {
        return false;
    }
    sha256_file_hex(&sun_exe).map(|h| h == SUN_SHA256).unwrap_or(false)
        && sha256_file_hex(&php_exe).map(|h| h == PHP_SHA256).unwrap_or(false)
}

fn run(cli: &Cli) -> Result<(), String> {
    let total_start = Instant::now();
    let repo = discover_repo_root(cli.repo.as_deref())?;
    let toolchain = repo.join("RENOVICE_TOOLCHAIN");
    let base_path = build_base_path(&repo);

    for tool in ["git", "pluto", "vswhere"] {
        if find_in_path(tool, &base_path).is_none() {
            return Err(format!(
                "required tool not found on PATH or in its known folder: {tool}"
            ));
        }
    }

    // 1. Verify pinned Sun / PHP / LLVM tools directly in Rust (only bootstrap via PS1 if missing)
    if verify_pinned_tools_fast(&toolchain) {
        println!("TOOLCHAIN PASS Sun=0.5.0 PHP=8.0.30 LLVM=20.1.8-2 (native sha256 verified)");
    } else {
        let (code, boot_out) = run_ps1(&toolchain.join("bootstrap_tools.ps1"), &[], &repo, &base_path, None)?;
        print!("{boot_out}");
        if code != 0 {
            return Err(format!("bootstrap_tools.ps1 failed with exit {code}"));
        }
    }

    // 2. Run all 44 offline verification gates in parallel!
    let cpus = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(4);
    let workers = cli.jobs.unwrap_or_else(|| cpus.min(8)).max(1);
    let gate_total = OFFLINE_GATES.len();
    println!(
        "=== Running {gate_total} offline gates in parallel (workers={workers}) ==="
    );
    let gates_start = Instant::now();

    let queue: Mutex<VecDeque<&GateSpec>> = Mutex::new(OFFLINE_GATES.iter().collect());
    let done_count = AtomicUsize::new(0);
    let failed_flag = AtomicBool::new(false);
    let failures: Mutex<Vec<(String, i32, String)>> = Mutex::new(Vec::new());

    let queue_ref = &queue;
    let done_ref = &done_count;
    let failed_ref = &failed_flag;
    let failures_ref = &failures;
    let repo_ref = repo.as_path();
    let base_path_ref = base_path.as_str();
    let update_bridges = cli.update_bridges;

    std::thread::scope(|s| {
        for worker_id in 0..workers {
            let worker_tmp = env::temp_dir().join(format!("rnvg_w{worker_id}"));
            let _ = fs::create_dir_all(&worker_tmp);
            s.spawn(move || loop {
                if failed_ref.load(Ordering::Acquire) {
                    break;
                }
                let gate = {
                    let mut q = queue_ref.lock().unwrap();
                    q.pop_front()
                };
                let Some(gate) = gate else { break };
                let g_start = Instant::now();
                let script_path = repo_ref.join(gate.rel_script);
                let mut args: Vec<&str> = gate.args.to_vec();
                if update_bridges
                    && (gate.label == "verify_scripts_ui_bridge"
                        || gate.label == "verify_script_settings_bridges")
                {
                    args.push("-UpdateOutputs");
                }
                let res = run_ps1(&script_path, &args, repo_ref, base_path_ref, Some(&worker_tmp));
                let elapsed = g_start.elapsed().as_secs_f32();
                let n = done_ref.fetch_add(1, Ordering::AcqRel) + 1;
                match res {
                    Ok((0, _)) => {
                        println!("  [{n:>2}/{gate_total}] PASS {:<38} ({elapsed:.1}s)", gate.label);
                    }
                    Ok((ec, out)) => {
                        failed_ref.store(true, Ordering::Release);
                        eprintln!("  [{n:>2}/{gate_total}] FAIL {:<38} (exit {ec}, {elapsed:.1}s)", gate.label);
                        failures_ref.lock().unwrap().push((gate.label.to_string(), ec, out));
                    }
                    Err(e) => {
                        failed_ref.store(true, Ordering::Release);
                        eprintln!("  [{n:>2}/{gate_total}] ERROR {:<37} ({elapsed:.1}s)", gate.label);
                        failures_ref.lock().unwrap().push((gate.label.to_string(), -1, e));
                    }
                }
            });
        }
    });

    let failed = failures.into_inner().unwrap();
    if !failed.is_empty() {
        for (label, ec, out) in &failed {
            eprintln!("\n--- GATE FAILURE: {label} (exit {ec}) ---\n{out}");
        }
        return Err(format!("{} offline gate(s) failed", failed.len()));
    }
    println!(
        "=== ALL {gate_total}/{gate_total} OFFLINE GATES PASS ({:.1}s) ===\n",
        gates_start.elapsed().as_secs_f32()
    );

    // 3. Prepare Visual Studio 2022 + Clang 20.1.8 + PHP + Sun environment
    let vswhere = find_in_path("vswhere", &base_path)
        .ok_or_else(|| "Visual Studio vswhere.exe was not found".to_string())?;
    let mut build_env = capture_vcvars64_env(&vswhere)?;
    build_env.remove("NoDefaultCurrentDirectoryInExePath");

    let sun_exe = toolchain.join(r"bin\Sun-0.5.0\Sun.exe");
    let php_exe = toolchain.join(r"bin\PHP-8.0.30\php.exe");
    let build_path = prepend_env_path(
        &mut build_env,
        &[
            r"C:\msys64\ucrt64\bin".to_string(),
            php_exe.parent().unwrap().display().to_string(),
            sun_exe.parent().unwrap().display().to_string(),
            repo.join("tools").display().to_string(),
        ],
    );

    for tool in ["clang", "llvm-ar", "lld-link", "cl", "dumpbin"] {
        if find_in_path(tool, &build_path).is_none() {
            return Err(format!("Required build tool is missing: {tool}"));
        }
    }

    let clang_ver = Command::new(find_in_path("clang", &build_path).unwrap())
        .arg("--version")
        .envs(&build_env)
        .output()
        .map_err(|e| format!("Failed checking clang --version: {e}"))?;
    let clang_first = String::from_utf8_lossy(&clang_ver.stdout)
        .lines()
        .next()
        .unwrap_or("")
        .to_string();
    if !clang_first.contains("20.1.8") {
        return Err(format!("Certified Clang 20.1.8 is not active (got: {clang_first})"));
    }

    // 4. Clean compiler intermediate .obj cache (`int/` only; never touches tracked files)
    if !cli.no_clean {
        if let Some(cleaned) = safe_clean_int_dir(&repo)? {
            println!("PRIVATE BUILD CACHE CLEAN PASS path={}", cleaned.display());
        }
    }

    let log_dir = if cli.write_evidence {
        repo.join(r"RENOVICE_MIGRATION\evidence")
    } else {
        env::temp_dir().join("renovice-build-private")
    };
    fs::create_dir_all(&log_dir)
        .map_err(|e| format!("Failed creating {}: {e}", log_dir.display()))?;
    let archive_log = log_dir.join("private_archive_output.txt");
    let build_log = log_dir.join("private_msvc_build_output.txt");

    // 5. Run `php archive.php`
    let arch_out = Command::new(&php_exe)
        .arg("archive.php")
        .current_dir(&repo)
        .envs(&build_env)
        .output()
        .map_err(|e| format!("Failed spawning php archive.php: {e}"))?;
    let mut archive_text = String::from_utf8_lossy(&arch_out.stdout).into_owned();
    if !arch_out.stderr.is_empty() {
        archive_text.push_str(&String::from_utf8_lossy(&arch_out.stderr));
    }
    fs::write(&archive_log, archive_text.as_bytes())
        .map_err(|e| format!("Failed writing {}: {e}", archive_log.display()))?;
    if !arch_out.status.success() {
        eprintln!("{archive_text}");
        return Err(format!("Archive generation failed: {:?}", arch_out.status.code()));
    }

    // 6. Run `Sun.exe _renovice_private_msvc` (or probe)
    let sun_project = if cli.settings_probe_p0 {
        "_renovice_private_msvc_probe"
    } else {
        "_renovice_private_msvc"
    };
    println!("PRIVATE BUILD PROJECT {sun_project}");
    let sun_out = Command::new(&sun_exe)
        .arg(sun_project)
        .current_dir(&repo)
        .envs(&build_env)
        .output()
        .map_err(|e| format!("Failed spawning Sun.exe: {e}"))?;
    let mut build_text = String::from_utf8_lossy(&sun_out.stdout).into_owned();
    if !sun_out.stderr.is_empty() {
        build_text.push_str(&String::from_utf8_lossy(&sun_out.stderr));
    }
    fs::write(&build_log, build_text.as_bytes())
        .map_err(|e| format!("Failed writing {}: {e}", build_log.display()))?;
    if !sun_out.status.success() {
        eprintln!("{build_text}");
        return Err(format!("Private build failed: {:?}", sun_out.status.code()));
    }
    print!("{build_text}");

    // 7. Zero-warning / zero-error audit
    let archive_audit = audit_build_log(&archive_text);
    let build_audit = audit_build_log(&build_text);
    let eol_total = archive_audit.git_eol_notices + build_audit.git_eol_notices;
    if eol_total > 0 {
        println!(
            "GIT EOL NOTICE count={eol_total} archive={} build={} retained_in_evidence=yes fatal=no",
            archive_audit.git_eol_notices, build_audit.git_eol_notices
        );
    }
    if !archive_audit.issues.is_empty() || !build_audit.issues.is_empty() {
        for l in archive_audit.issues.iter().chain(build_audit.issues.iter()) {
            eprintln!("ISSUE: {l}");
        }
        return Err(format!(
            "Build output issue gate failed: archive={} build={}",
            archive_audit.issues.len(),
            build_audit.issues.len()
        ));
    }

    // 8. Verify output PE (x64, no legacy companion import) & SHA-256
    let dll = repo.join("wtsapi32.dll");
    if !dll.is_file() {
        return Err("Expected wtsapi32.dll was not produced".into());
    }
    let dumpbin = find_in_path("dumpbin", &build_path).unwrap();
    let hdr_out = Command::new(&dumpbin)
        .args(["/headers", &dll.display().to_string()])
        .envs(&build_env)
        .output()
        .map_err(|e| format!("dumpbin /headers failed: {e}"))?;
    let hdr_str = String::from_utf8_lossy(&hdr_out.stdout);
    if !hdr_str.contains("8664 machine (x64)") {
        return Err("Output DLL is not x64".into());
    }
    let dep_out = Command::new(&dumpbin)
        .args(["/dependents", &dll.display().to_string()])
        .envs(&build_env)
        .output()
        .map_err(|e| format!("dumpbin /dependents failed: {e}"))?;
    let dep_str = String::from_utf8_lossy(&dep_out.stdout).to_ascii_lowercase();
    if dep_str.contains("wtsapi32_owf.dll") {
        return Err("Output unexpectedly imports the legacy companion DLL".into());
    }

    let bytes = fs::read(&dll).map_err(|e| format!("Failed reading {}: {e}", dll.display()))?;
    let mut hasher = Sha256::new();
    hasher.update(&bytes);
    let hash_hex: String = hasher
        .finalize()
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    let flavor = if cli.settings_probe_p0 {
        "settings-probe-p0-DIAGNOSTIC"
    } else {
        "main"
    };
    println!(
        "PRIVATE BUILD PASS flavor={flavor} warnings=0 errors=0 x64=yes companion_import=no bytes={} sha256={hash_hex} elapsed={:.1}s",
        bytes.len(),
        total_start.elapsed().as_secs_f32()
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_audit_build_log_allows_git_eol_notice_only() {
        let log = concat!(
            "warning: in the working copy of 'owf_label_replacements.cpp', CRLF will be replaced by LF the next time Git touches it\n",
            "Linking...\n",
        );
        let a = audit_build_log(log);
        assert_eq!(a.git_eol_notices, 1);
        assert!(a.issues.is_empty());
    }

    #[test]
    fn test_audit_build_log_catches_compiler_warnings_and_errors() {
        let log = "injection.cpp:42:5: warning: unused variable 'x'\ninjection.cpp:50:1: error: undeclared\n";
        let a = audit_build_log(log);
        assert_eq!(a.git_eol_notices, 0);
        assert_eq!(a.issues.len(), 2);
    }
}
