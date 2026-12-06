# MODULE_CLOSURE_API_V1 offline gate (_T.RENOVICE.module).
#   1. MSVC /W4 /WX pure-core unit test (renovice/module_api_core.hpp).
#   2. Source invariants on renovice/injection.cpp:
#      - published after publish_object_api(state), before generation members run
#      - capability-local failure boundary
#      - capture_target_root_closures called right after settle_target_root_return
#      - protected leaves are destructor-free (no std::string / std::vector / std::ostringstream)
#      - zero new setjmp sites
$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$gateDir = $PSScriptRoot
$toolchainDir = Split-Path -Parent $gateDir
$repo = Split-Path -Parent $toolchainDir
. (Join-Path $toolchainDir 'gate_paths.ps1')
$scratch = Get-GateScratch $repo 'module-api'

function Require([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw "MODULE API GATE FAIL: $Message" }
    Write-Output "PASS`t$Message"
}
function Read-Lf([string]$Path) { return [IO.File]::ReadAllText($Path).Replace("`r`n", "`n") }
function Index([string]$Text, [string]$Needle) { return $Text.IndexOf($Needle, [StringComparison]::Ordinal) }
function Between([string]$Text, [string]$Start, [string]$End) {
    $from = Index $Text $Start
    if ($from -lt 0) { throw "MODULE API GATE FAIL: anchor not found: $Start" }
    $to = $Text.IndexOf($End, $from + $Start.Length, [StringComparison]::Ordinal)
    if ($to -lt 0) { throw "MODULE API GATE FAIL: end anchor not found: $End" }
    return $Text.Substring($from, $to - $from)
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = (& $vswhere -latest -version "[17.0,18.0)" -products "*" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath).Trim()
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
$src = Join-Path $gateDir "verify_module_api_core.cpp"
$exe = Join-Path $scratch "verify_module_api_core.exe"
$cmd = "`"$vcvars`" >nul && cl /nologo /std:c++20 /EHsc /W4 /WX /Fo:`"$scratch\\`" `"$src`" /Fe:`"$exe`""
cmd /c $cmd
if ($LASTEXITCODE -ne 0) { throw "MODULE API GATE FAIL: cl failed" }
& $exe
if ($LASTEXITCODE -ne 0) { throw "MODULE API GATE FAIL: core unit test failed" }
Require $true "core: MSVC /W4 /WX unit tests PASS"

$injection = Read-Lf (Join-Path $repo "renovice\injection.cpp")
$generation = Between $injection 'bool apply_generation(' 'reconcile_optional_bridges_locked(state, optional_bridges);'
$pubObj = Index $generation 'publish_object_api(state);'
$pubMod = Index $generation 'publish_module_api(state);'
$reuse = Index $generation 'unchanged_managed_generation_can_reuse_roots('
Require ($pubMod -gt $pubObj -and $pubMod -lt $reuse) "publication: publish_module_api runs right after publish_object_api, before generation members"

$modBlock = Between $injection '// BEGIN MODULE_CLOSURE_API_V1' '// END MODULE_CLOSURE_API_V1'
Require ((Index $modBlock 'scope=capability-local generation=continues') -ge 0) "publication: failure is capability-local"
Require ((Index $modBlock 'setjmp') -lt 0) "fault guard: zero new setjmp sites"

$capLeaf = Between $modBlock 'void module_closures_publish_leaf(' 'void capture_target_root_closures('
$pubLeaf = Between $modBlock 'void module_api_publish_leaf(' 'void publish_module_api('
foreach ($forbidden in @('std::string', 'std::vector', 'std::ostringstream')) {
    Require ((Index $capLeaf $forbidden) -lt 0) "capture leaf: destructor-free (no $forbidden)"
    Require ((Index $pubLeaf $forbidden) -lt 0) "publish leaf: destructor-free (no $forbidden)"
}

$settle = Between $injection 'const auto settled_root = settle_target_root_return(state, target_root);' 'if (target_root.valid) queue_target_root_return(settled_root);'
Require ((Index $settle 'capture_target_root_closures(state, settled_root);') -ge 0) "capture: runs immediately after settle_target_root_return before any GC"

Write-Output "MODULE_API GATE PASS"
