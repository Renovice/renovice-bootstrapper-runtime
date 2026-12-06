param(
    [switch]$SettingsProbeP0,
    [int]$Jobs = 0
)
$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

# Thin compatibility shim: delegates to the parallel Rust orchestrator
# (`RENOVICE_TOOLCHAIN/build-private-rs`), which runs all 44 offline gates in
# parallel and preserves 100% of the zero-warning / x64 / SHA-256 checks.
$crateDir = Join-Path $PSScriptRoot "build-private-rs"
$exe = Join-Path $crateDir "target\release\build-private-rs.exe"
if (-not (Test-Path -LiteralPath $exe)) {
    & cargo build --release --manifest-path (Join-Path $crateDir "Cargo.toml")
    if ($LASTEXITCODE -ne 0) { throw "Failed building build-private-rs" }
}

$argsList = @()
if ($SettingsProbeP0) { $argsList += "--settings-probe-p0" }
if ($Jobs -gt 0) { $argsList += @("--jobs", "$Jobs") }
& $exe @argsList
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
