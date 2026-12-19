[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$manifestPath = Join-Path $PSScriptRoot 'custom_feature_manifest.tsv'
$targetsPath = Join-Path $PSScriptRoot 'target_requirements.tsv'

$workspaceRoot = $repoRoot
while (-not (Test-Path -LiteralPath (Join-Path $workspaceRoot 'WORKSPACE.json') -PathType Leaf)) {
    $parent = Split-Path -Parent $workspaceRoot
    if ([string]::IsNullOrWhiteSpace($parent) -or $parent -eq $workspaceRoot) {
        throw "Unable to locate WORKSPACE.json above $repoRoot"
    }
    $workspaceRoot = $parent
}
$workspace = Get-Content -LiteralPath (Join-Path $workspaceRoot 'WORKSPACE.json') -Raw |
    ConvertFrom-Json

function Resolve-ManifestSource([string] $customSource) {
    $normalized = $customSource -replace '/', '\'
    if ($normalized -match '^\.\.\\([^\\]+)(?:\\(.*))?$') {
        $legacyName = $Matches[1]
        $remainder = $Matches[2]
        $legacyBase = $null
        if ($null -ne $workspace.PSObject.Properties['legacy_source_roots'] -and $null -ne $workspace.legacy_source_roots) {
            $property = $workspace.legacy_source_roots.PSObject.Properties[$legacyName]
            if ($null -ne $property) {
                $legacyBase = [string]$property.Value
            }
        }
        if ($null -eq $legacyBase) {
            if ($legacyName -eq 'TO DO') {
                $legacyBase = 'planning\legacy-to-do'
            } elseif ($legacyName -eq 'DLL_builder') {
                $legacyBase = 'archive\legacy-runtime\companion-dll-builder'
            }
        }
        if ($null -ne $legacyBase) {
            $base = Join-Path $workspaceRoot $legacyBase
            $resolved = if ([string]::IsNullOrWhiteSpace($remainder)) {
                [System.IO.Path]::GetFullPath($base)
            } else {
                [System.IO.Path]::GetFullPath((Join-Path $base $remainder))
            }
            if (-not $resolved.StartsWith($workspaceRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
                throw "Manifest source escaped workspace: $customSource"
            }
            return [pscustomobject]@{ Path = $resolved; LegacyRoot = $legacyName; LegacyBaseExists = (Test-Path -LiteralPath $base -PathType Container) }
        }
    }
    return [pscustomobject]@{ Path = [System.IO.Path]::GetFullPath((Join-Path $repoRoot $customSource)); LegacyRoot = $null; LegacyBaseExists = $true }
}

$expectedHeader = 'feature_id', 'subsystem', 'feature', 'custom_source',
    'line_anchor', 'stock_equivalent', 'current_state', 'parity_required',
    'runtime_gate', 'migration_target', 'risk', 'parity_test', 'notes'
$actualHeader = (Get-Content -LiteralPath $manifestPath -TotalCount 1) -split "`t"
if (($actualHeader -join "`n") -ne ($expectedHeader -join "`n")) {
    throw 'Unexpected custom_feature_manifest.tsv header.'
}

$rows = @(Import-Csv -LiteralPath $manifestPath -Delimiter "`t")
$allowedStates = 'DEPLOYED_CUSTOM', 'EXPERIMENTAL_CUSTOM', 'DISABLED_CUSTOM',
    'PATCHED_COMPANION'
$allowedRisks = 'low', 'medium', 'high', 'critical'
$ids = @{}
$failures = [System.Collections.Generic.List[string]]::new()

foreach ($row in $rows) {
    if ([string]::IsNullOrWhiteSpace($row.feature_id)) {
        $failures.Add('A feature row has an empty feature_id.')
        continue
    }
    if ($ids.ContainsKey($row.feature_id)) {
        $failures.Add("Duplicate feature_id: $($row.feature_id)")
    } else {
        $ids[$row.feature_id] = $true
    }
    if ($row.current_state -notin $allowedStates) {
        $failures.Add("$($row.feature_id): invalid current_state $($row.current_state)")
    }
    if ($row.risk -notin $allowedRisks) {
        $failures.Add("$($row.feature_id): invalid risk $($row.risk)")
    }
    if ($row.parity_required -notin @('yes', 'no')) {
        $failures.Add("$($row.feature_id): parity_required must be yes or no")
    }
    if ($row.parity_required -eq 'yes' -and
        ([string]::IsNullOrWhiteSpace($row.parity_test) -or $row.parity_test -eq '-')) {
        $failures.Add("$($row.feature_id): required feature has no parity test")
    }
    if ([string]::IsNullOrWhiteSpace($row.migration_target)) {
        $failures.Add("$($row.feature_id): empty migration_target")
    }

    $sourceInfo = Resolve-ManifestSource $row.custom_source
    $source = $sourceInfo.Path
    if ($row.line_anchor -notmatch '^\d+$') {
        $failures.Add("$($row.feature_id): line_anchor is not numeric")
        continue
    }
    if ($sourceInfo.LegacyRoot -eq 'DLL_builder' -and -not $sourceInfo.LegacyBaseExists) {
        if ([int]$row.line_anchor -lt 1) {
            $failures.Add("$($row.feature_id): line_anchor $($row.line_anchor) must be >= 1")
        }
        continue
    }
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        $failures.Add("$($row.feature_id): source does not exist: $source")
        continue
    }
    $lineCount = ([System.IO.File]::ReadLines($source) | Measure-Object).Count
    if ([int]$row.line_anchor -lt 1 -or [int]$row.line_anchor -gt $lineCount) {
        $failures.Add("$($row.feature_id): line_anchor $($row.line_anchor) exceeds $lineCount lines")
    }
}

$targetHeader = (Get-Content -LiteralPath $targetsPath -TotalCount 1) -split "`t"
if (($targetHeader -join "`n") -ne
    (('requirement_id','category','requirement','acceptance_test','status') -join "`n")) {
    $failures.Add('Unexpected target_requirements.tsv header.')
}
$targets = @(Import-Csv -LiteralPath $targetsPath -Delimiter "`t")
$targetIds = @{}
foreach ($target in $targets) {
    if ($targetIds.ContainsKey($target.requirement_id)) {
        $failures.Add("Duplicate requirement_id: $($target.requirement_id)")
    } else {
        $targetIds[$target.requirement_id] = $true
    }
    if ($target.status -notin @('PENDING','IN_PROGRESS','PASS','FAIL','BLOCKED')) {
        $failures.Add("$($target.requirement_id): invalid status $($target.status)")
    }
    if ([string]::IsNullOrWhiteSpace($target.acceptance_test)) {
        $failures.Add("$($target.requirement_id): empty acceptance_test")
    }
}

if ($failures.Count) {
    $failures | ForEach-Object { Write-Error $_ }
    throw "Manifest verification failed with $($failures.Count) error(s)."
}

$required = @($rows | Where-Object parity_required -eq 'yes').Count
$deployed = @($rows | Where-Object current_state -eq 'DEPLOYED_CUSTOM').Count
$experimental = @($rows | Where-Object current_state -eq 'EXPERIMENTAL_CUSTOM').Count
$disabled = @($rows | Where-Object current_state -eq 'DISABLED_CUSTOM').Count
$patched = @($rows | Where-Object current_state -eq 'PATCHED_COMPANION').Count
$critical = @($rows | Where-Object risk -eq 'critical').Count

Write-Host "MANIFEST PASS features=$($rows.Count) required=$required deployed=$deployed experimental=$experimental disabled=$disabled patched_companion=$patched critical=$critical targets=$($targets.Count)"
