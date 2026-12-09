param(
    [switch]$UpdateOutputs
)

# Offline gate for the optional internal settings bridges (2026-09-30).
#
# - ScriptSettingsBridgeV1.luau (SCRIPT SETTINGS editor, shipped with the main DLL)
# - ScriptSettingsProbeP0.luau  (Phase 0 UI probe, loaded ONLY by a
#   -SettingsProbeP0 diagnostic build)
#
# Each bridge is compiled with the U44 profile (the same command that
# reproduces the installed U44 SCRIPTS bridge byte for byte), round-tripped,
# checked against the Warframe API contracts, and pinned for the stock calls
# its design depends on. The runtime side is pinned too: the bridges are
# optional, loaded after the managed transaction, and the probe is only
# admitted by the probe build.
$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$workspaceRepos = Split-Path -Parent (Split-Path -Parent $repo)
$toolchain = Join-Path $workspaceRepos "toolchains\de-luau-toolchain"
$derecomp = Join-Path $toolchain "bin\derecomp.exe"
$apiChecker = Join-Path $toolchain "check_ability_api.bat"
$wfApiCheck = Join-Path $toolchain "bin\wf_api_check.exe"
$wfApiContracts = Join-Path $toolchain "api\warframe\contracts.tsv"
$internal = Join-Path $repo "RENOVICE_SCRIPTING\INTERNAL"

function Require([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw "SCRIPT SETTINGS BRIDGE GATE FAIL: $Message" }
    Write-Output "PASS`t$Message"
}

$bridges = @(
    @{
        Source = 'ScriptSettingsProbeP0.luau'
        Output = '_RENOVICE_INTERNAL_ScriptSettingsProbeP0.lua_B'
        Required = $true
        Pins = @(
            'openProbe = openProbe',
            'openProbeFromHotkey = openProbeFromHotkey',
            'movie:Execute("SetConfirmButtonVisibleWhenInactive", "true")',
            'movie:Execute("SetConfirmButtonActive", "true")',
            'movie:Execute("ShowHideSearchBox", "true")',
            'parentMovie:PushChildMovie(settingsResource)',
            'local open = _T.OpenScreen',
            'mOnValidateSetting',
            'movie:Execute("FinishSelection", "")'
        )
        Forbidden = @('io.', 'os.', 'loadstring', 'ScriptStates', 'Settings/')
    },
    @{
        Source = 'ScriptSettingsBridgeV1.luau'
        Output = '_RENOVICE_INTERNAL_ScriptSettingsBridgeV1.lua_B'
        Required = $true
        Pins = @(
            'openScriptSettings = openScriptSettings',
            'child:Execute("SetConfirmButtonVisibleWhenInactive", "true")',
            'child:Execute("SetConfirmButtonActive", "true")',
            'lotusUtilities.CHECKBOX',
            'lotusUtilities.INPUTCOUNT',
            'lotusUtilities.INPUTBOX',
            'lotusUtilities.TOGGLE',
            'lotusUtilities.BUTTON',
            'lotusUtilities.TITLE',
            'lotusUtilities.SPACER',
            'local UNIFORM_ROW_HEIGHT = 44',
            'row = { mLabel = spec.label, mType = types.TITLE, mHeight = UNIFORM_ROW_HEIGHT }',
            'row = { mLabel = "", mType = types.SPACER, mHeight = UNIFORM_ROW_HEIGHT }'
        )
        Forbidden = @('io.', 'os.', 'loadstring', 'SLIDER')
    },
    @{
        # Population diagnostics probe (2026-10-30): admitted only while
        # Diagnostics=true + DiagnosticsPopulation=true. Read-only stock calls.
        Source = 'PopulationProbeV1.luau'
        Output = '_RENOVICE_INTERNAL_PopulationProbeV1.lua_B'
        Required = $true
        # Raw-hash U44 source (Name__fec81f3e is the exact stock method hash).
        # check_ability_api.bat step 1 is a U43-profile compile that rejects the
        # U44 seed directive; the U44 compile + byte-exact roundtrip above is
        # that check here, so only the contract checker (step 2) runs.
        RawHashU44 = $true
        Pins = @(
            '-- RENOVICE_NAME_HASH_SEED: 768e5ed0',
            'samplePopulation = samplePopulation',
            'local function alive(d) return d:Name__fec81f3e() end',
            'local function aliveCapped(d) return d:Name__fec81f3e(true) end',
            'local npcMgr = region:GetNpcMgr()',
            'return npcMgr:GetAiDirector()',
            'return "director=nil"',
            'local ok, value = pcall(getter, director)'
        )
        Forbidden = @('io.', 'os.', 'loadstring', 'Execute(', ':Set', ':Spawn', ':Kill', ':Destroy')
    }
)

foreach ($required in @($derecomp, $apiChecker, $wfApiCheck, $wfApiContracts)) {
    Require (Test-Path -LiteralPath $required -PathType Leaf) "toolchain present: $required"
}
# derecomp.exe reads short copies and writes into the gate scratch folder (the
# repository may be deeper than MAX_PATH); each result is then copied to its
# repository path exactly as the tool wrote it.
. (Join-Path $repo 'RENOVICE_TOOLCHAIN\gate_paths.ps1')
$scratch = Get-GateScratch $repo 'settings-bridges'

$built = 0
foreach ($bridge in $bridges) {
    $source = Join-Path $internal $bridge.Source
    $output = Join-Path $internal $bridge.Output
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        if ($bridge.Required) { throw "SCRIPT SETTINGS BRIDGE GATE FAIL: missing $source" }
        Write-Output "SKIP`t$($bridge.Source) not present in this revision"
        continue
    }
    $text = [IO.File]::ReadAllText($source)
    foreach ($pin in $bridge.Pins) {
        Require ($text.Contains($pin)) "$($bridge.Source) keeps: $pin"
    }
    foreach ($forbidden in $bridge.Forbidden) {
        Require (-not $text.Contains($forbidden)) "$($bridge.Source) never uses: $forbidden"
    }
    Require (-not [regex]::IsMatch($text, 'Execute\("[A-Za-z]+"\)')) "$($bridge.Source) calls Execute with the two-argument stock form only"

    $shortSource = Copy-GateInput $source $scratch
    $shortOutput = Join-Path $scratch $bridge.Output
    $nameMap = Join-Path $toolchain "profiles\u45\u44-to-u45-name-map.tsv"
    $compileSource = $shortSource
    if ($bridge.ContainsKey('RawHashU44') -and $bridge.RawHashU44) {
        $compileSource = Join-Path $scratch ($bridge.Source + '.u45.luau')
        $stripped = [regex]::Replace($text, '(?m)^--\s*RENOVICE_NAME_HASH_SEED:.*\r?\n', '')
        [IO.File]::WriteAllText($compileSource, $stripped)
    }
    & $derecomp recompile-u45 $compileSource $shortOutput $nameMap
    if ($LASTEXITCODE -ne 0) { throw "SCRIPT SETTINGS BRIDGE GATE FAIL: U45 compile failed: $($bridge.Source)" }
    & $derecomp de-roundtrip $shortOutput
    if ($LASTEXITCODE -ne 0) { throw "SCRIPT SETTINGS BRIDGE GATE FAIL: byte-exact roundtrip failed: $($bridge.Output)" }
    if ($bridge.ContainsKey('RawHashU44') -and $bridge.RawHashU44) {
        $apiOutput = @(& $wfApiCheck $wfApiContracts $shortSource --show-unknown 2>&1 | ForEach-Object { $_.ToString() })
    } else {
        $apiOutput = @(& $apiChecker $shortSource --show-unknown 2>&1 | ForEach-Object { $_.ToString() })
    }
    $apiExit = $LASTEXITCODE
    $apiOutput | Write-Output
    Require ($apiExit -eq 0) "$($bridge.Source) passes the Warframe API contract check (0 violations)"
    if ($UpdateOutputs) {
        Copy-Item -LiteralPath $shortOutput -Destination $output -Force
    } else {
        if (-not (Test-Path -LiteralPath $output -PathType Leaf)) {
            throw "SCRIPT SETTINGS BRIDGE GATE FAIL: repo output missing (pass -UpdateOutputs to write): $output"
        }
        $expectedHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $shortOutput).Hash
        $actualHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $output).Hash
        if ($expectedHash -ne $actualHash) {
            throw "SCRIPT SETTINGS BRIDGE GATE FAIL: bytecode drift on $($bridge.Output) repo=$actualHash rebuilt=$expectedHash (pass -UpdateOutputs to update)"
        }
    }
    $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath $output).Hash
    $size = (Get-Item -LiteralPath $output).Length
    Write-Output "BRIDGE`t$($bridge.Output) bytes=$size sha256=$hash"
    $built++
}

# Runtime-side pins: optional, capability-local, probe build only.
$core = [IO.File]::ReadAllText((Join-Path $repo 'renovice\injection_core.hpp'))
$injection = [IO.File]::ReadAllText((Join-Path $repo 'renovice\injection.cpp'))
Require ($core.Contains('|| (kind == InternalChunk::SettingsProbeP0 && settings_probe_build);')) 'the probe bridge is admitted only by a probe build'
Require ($injection.Contains("#if defined(RENOVICE_SETTINGS_PROBE_P0)`nconstexpr bool settings_probe_build = true;")) 'probe admission is a compile-time switch'
$reconcile = $injection.IndexOf('reconcile_optional_bridges_locked(state, optional_bridges);', [StringComparison]::Ordinal)
$scriptsFlag = $injection.IndexOf('return is_internal_scripts_ui_bridge(chunk.name);', $injection.IndexOf('bool apply_generation(', [StringComparison]::Ordinal), [StringComparison]::Ordinal)
$commit = $injection.IndexOf('active_chunks = candidate;', $injection.IndexOf('bool apply_generation(', [StringComparison]::Ordinal), [StringComparison]::Ordinal)
Require ($reconcile -gt $commit -and $reconcile -gt $scriptsFlag) 'optional bridges are reconciled only after the managed generation commits'
Require ($injection.Contains('scope=capability-local generation=continues')) 'an optional bridge failure is logged as capability-local'
$scan = $injection.Substring($injection.IndexOf('// BEGIN OPTIONAL_INTERNAL_BRIDGE_SCAN', [StringComparison]::Ordinal))
$scan = $scan.Substring(0, $scan.IndexOf('// END OPTIONAL_INTERNAL_BRIDGE_SCAN', [StringComparison]::Ordinal))
Require ($scan.Contains('continue;') -and -not $scan.Contains('snapshot.emplace_back')) 'reserved internal files never enter the ordinary Inject lanes'
Require ($injection.Contains('"RENOVICE Script Settings row append ")')) 'the second pause-menu row reports its own PASS/FAIL'

# SCRIPT SETTINGS host (main build only; the probe build carries the probe row).
$hostStart = $injection.IndexOf('// BEGIN SCRIPT_SETTINGS_HOST', [StringComparison]::Ordinal)
$hostEnd = $injection.IndexOf('// END SCRIPT_SETTINGS_HOST', [StringComparison]::Ordinal)
Require ($hostStart -ge 0 -and $hostEnd -gt $hostStart) 'SCRIPT SETTINGS host block present'
$hostBlock = $injection.Substring($hostStart, $hostEnd - $hostStart)
Require ($hostBlock.Contains('#if !defined(RENOVICE_SETTINGS_PROBE_P0)')) 'the diagnostic probe build never carries the editor'
Require ($injection.Contains('if (!script_settings_row_available()) return false;')) 'SCRIPT SETTINGS row only with a committed bridge and declared settings'
Require ($hostBlock.Contains('request_reload("Script settings applied");') -and -not $hostBlock.Contains('apply_generation(')) 'changes apply only through the ordinary F9 transaction'
Require ($hostBlock.Contains('settings_ui::stage(') -and $hostBlock.Contains('if (depth != 1)')) 'clicks and child closes only stage; the root close applies'
Require ($hostBlock.Contains('staged=discarded') -and $hostBlock.Contains('owning-vm-changed')) 'a VM change or a malformed completion discards the session (fail closed)'
$uiCore = [IO.File]::ReadAllText((Join-Path $repo 'renovice\settings_ui_core.hpp'))
Require ($injection.Contains('return settings_ui::select_page(views, page_id, found);') -and $uiCore.Contains('else if (split("val:", folder, rest) || split("qval:", folder, rest))') -and $uiCore.Contains('build_value_page(*view, rest, page_id.substr(0, 5) == "qval:")')) 'editors are served on their own value page (stock scroll contract); the host serves the pure page model''s pages'
Require ($injection.Contains('if (action.rfind("resetall:", 0) == 0) prefix = 9;') -and $injection.Contains('staged = settings_ui::reset(script_settings_session.session,')) 'R7: reset and resetall actions stage one reset of their scope (the older restore: prefix too)'
Require ($injection.Contains('" scroll=" + (settings_ui::stock_scroll_attached(page)')) 'the page PASS line reports the stock scroll decision'
$pageLeafStart = $injection.IndexOf('// BEGIN SCRIPT_SETTINGS_PAGE_PROTECTED_LEAF', [StringComparison]::Ordinal)
$pageLeafEnd = $injection.IndexOf('// END SCRIPT_SETTINGS_PAGE_PROTECTED_LEAF', [StringComparison]::Ordinal)
$pageLeaf = $injection.Substring($pageLeafStart, $pageLeafEnd - $pageLeafStart)
foreach ($forbidden in @('std::string', 'std::vector', 'std::lock_guard', 'std::shared_ptr', 'std::ostringstream', 'config::', 'conout', 'catch (', ' new ', ' delete ')) {
    Require (-not $pageLeaf.Contains($forbidden)) "page leaf is destructor-free: no $forbidden"
}
Require ($injection.Contains('static_assert(std::is_trivially_copyable_v<SettingsPageLeafContext>);') -and $injection.Contains('static_assert(std::is_trivially_copyable_v<SettingsRowView>);')) 'page leaf contexts are POD'
Require (-not $injection.Contains('Pluto') -or $hostBlock.IndexOf('pluto', [StringComparison]::OrdinalIgnoreCase) -lt 0) 'no Pluto involvement in the editor host'

# Population channel runtime pins: one atomic load when off, owning VM/thread
# only, existing protected-run primitive (no new setjmp site), capability-local.
$popStart = $injection.IndexOf('// BEGIN POPULATION_DIAGNOSTICS', [StringComparison]::Ordinal)
$popEnd = $injection.IndexOf('// END POPULATION_DIAGNOSTICS', [StringComparison]::Ordinal)
Require ($popStart -ge 0 -and $popEnd -gt $popStart) 'population channel block present'
$pop = $injection.Substring($popStart, $popEnd - $popStart)
Require ($pop.Contains("void maybe_sample_population(luau_State* state) noexcept`n{`n`tif (!config::population_diagnostics_enabled()) return;")) 'population sampler returns after one atomic load when disabled'
Require ($pop.Contains('GetCurrentThreadId() != captured_owner_thread.load(') -and $pop.Contains('state->global_state != captured_global_state.load(')) 'population sampler runs only on the owning VM and thread'
Require ($pop.Contains('de_vm_authority::run_current_vm_protected(') -and -not $pop.Contains('setjmp')) 'population probe reuses the protected-run primitive (no new setjmp site)'
Require ($pop.Contains('population::failure_backoff_ms') -and $pop.Contains('scope=capability-local')) 'population failures back off and stay capability-local'
Require ($injection.Contains("maybe_sample_vm_memory(state);`n`tmaybe_sample_population(state);")) 'population sampler sits at the accepted outer VM return next to the memory sampler'
Require ($core.Contains('|| (kind == InternalChunk::PopulationProbeV1 && population_enabled)')) 'population probe chunk is admitted only while the channel is enabled'
$popLeafStart = $pop.IndexOf('void population_probe_call_leaf(', [StringComparison]::Ordinal)
$popLeafEnd = $pop.IndexOf('struct PopulationChannelState', [StringComparison]::Ordinal)
$popLeaf = $pop.Substring($popLeafStart, $popLeafEnd - $popLeafStart)
foreach ($forbidden in @('std::string', 'std::vector', 'std::lock_guard', 'config::', 'catch (', ' new ')) {
    Require (-not $popLeaf.Contains($forbidden)) "population leaf is destructor-free: no $forbidden"
}

Write-Output "SCRIPT SETTINGS BRIDGES PASS built=$built"
