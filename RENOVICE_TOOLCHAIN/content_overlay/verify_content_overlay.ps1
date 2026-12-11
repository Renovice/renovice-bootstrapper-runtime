$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest

$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot "..\..")).Path
$toolchain = Join-Path $repo "RENOVICE_TOOLCHAIN"
& (Join-Path $toolchain "bootstrap_tools.ps1")

$originalEnvironment = @{}
foreach ($entry in Get-ChildItem Env:) { $originalEnvironment[$entry.Name] = $entry.Value }
function Restore-ProcessEnvironment([hashtable]$Snapshot) {
    foreach ($name in @(Get-ChildItem Env: | Select-Object -ExpandProperty Name)) {
        if (-not $Snapshot.ContainsKey($name)) { Remove-Item -LiteralPath "Env:$name" }
    }
    foreach ($entry in $Snapshot.GetEnumerator()) {
        Set-Item -LiteralPath "Env:$($entry.Key)" -Value $entry.Value
    }
}

try {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = (& $vswhere -latest -version "[17.0,18.0)" -products "*" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath).Trim()
    $vsId = (& $vswhere -latest -version "[17.0,18.0)" -products "*" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property instanceId).Trim()
    if ([string]::IsNullOrWhiteSpace($vsPath) -or [string]::IsNullOrWhiteSpace($vsId)) {
        throw "Visual Studio 2022 with x64 C++ tools was not found"
    }
    Import-Module (Join-Path $vsPath "Common7\Tools\Microsoft.VisualStudio.DevShell.dll")
    Enter-VsDevShell -VsInstanceId $vsId -SkipAutomaticLocation -Arch amd64 -HostArch amd64 | Out-Null

    . (Join-Path $toolchain 'gate_paths.ps1')
    $binaryDir = Get-GateScratch $repo 'content-overlay'
    $binary = Join-Path $binaryDir "verify_content_overlay.exe"
    $source = Join-Path (Copy-GateSources $repo $binaryDir @('renovice', 'RENOVICE_TOOLCHAIN\content_overlay\verify_content_overlay.cpp')) 'RENOVICE_TOOLCHAIN\content_overlay\verify_content_overlay.cpp'

    $object = Join-Path $binaryDir "verify_content_overlay.obj"
    & cl /nologo /std:c++20 /W4 /WX /EHsc /O2 $source /Fo:$object /Fe:$binary
    if ($LASTEXITCODE -ne 0) { throw "Content overlay verifier compile failed: $LASTEXITCODE" }
    & $binary
    if ($LASTEXITCODE -ne 0) { throw "Content overlay verifier failed: $LASTEXITCODE" }
}
finally {
    Restore-ProcessEnvironment $originalEnvironment
}
