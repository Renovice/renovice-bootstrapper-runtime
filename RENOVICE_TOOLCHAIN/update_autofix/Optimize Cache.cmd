@echo off
setlocal DisableDelayedExpansion
if not "%~1"=="" if /i not "%~1"=="-WhatIf" (
    echo Copy this CMD to the Warframe folder and run it there. The only option is -WhatIf.
    exit /b 1
)
set "RENOVICE_OPTIMIZE_CACHE_SCRIPT=%~f0"
set "RENOVICE_OPTIMIZE_CACHE_WHATIF=%~1"
powershell.exe -NoProfile -Command "$file = $env:RENOVICE_OPTIMIZE_CACHE_SCRIPT; $lines = [IO.File]::ReadAllLines($file); $first = [Array]::IndexOf($lines, '# PowerShell') + 1; & ([scriptblock]::Create(($lines[$first..($lines.Length - 1)] -join [Environment]::NewLine))) -GameDir ([IO.Path]::GetDirectoryName($file)) -WhatIf:($env:RENOVICE_OPTIMIZE_CACHE_WHATIF -eq '-WhatIf')"
set "result=%ERRORLEVEL%"
if not "%result%"=="0" pause
exit /b %result%

# PowerShell
[CmdletBinding(SupportsShouldProcess)]
param([Parameter(Mandatory)][string]$GameDir)

$ErrorActionPreference = 'Stop'
$install = (Resolve-Path -LiteralPath $GameDir).Path
$game = Join-Path $install 'Warframe.x64.exe'
$launcher = Join-Path $install 'Tools\Launcher.exe'

foreach ($relativePath in @('Warframe.x64.exe', 'WTSAPI32.dll', 'Cache.Windows\H.Misc.toc', 'Tools\CachePlan.txt')) {
    if (-not (Test-Path -LiteralPath (Join-Path $install $relativePath) -PathType Leaf)) {
        throw "Missing $relativePath in $install. Copy this CMD next to Warframe.x64.exe in an OpenWF install."
    }
}

if (-not $PSCmdlet.ShouldProcess($install, 'Optimize Warframe download cache')) {
    return
}

$mutex = [Threading.Mutex]::new($false, 'Local\RENOVICE.Warframe.OptimizeCache')
$locked = $false
try {
    try {
        $locked = $mutex.WaitOne(0)
    } catch [Threading.AbandonedMutexException] {
        $locked = $true
    }
    if (-not $locked) {
        throw 'Warframe cache optimization is already running.'
    }
    if ((Get-Process -Name 'Warframe.x64' -ErrorAction SilentlyContinue) -or
        (Get-Process -Name 'Launcher' -ErrorAction SilentlyContinue | Where-Object { $_.Path -ieq $launcher })) {
        throw 'Close Warframe and its launcher before optimizing the cache.'
    }

    $gameArguments = @(
        '-silent'
        '-log:/Defrag.log'
        '-applet:/EE/Types/Framework/CacheDefraggerIOCP'
        '/Tools/CachePlan.txt'
    )
    Write-Host "Optimizing the installed cache in $install"
    $result = Start-Process -FilePath $game -WorkingDirectory $install -WindowStyle Hidden -Wait -PassThru -ArgumentList $gameArguments
    $log = Join-Path $env:LOCALAPPDATA 'Warframe\Defrag.log'
    if ($result.ExitCode -ne 0) {
        throw "Warframe cache optimizer exited with code $($result.ExitCode). Check $log."
    }
    Write-Host "Warframe cache optimizer exited successfully. Log: $log"
} finally {
    if ($locked) {
        $mutex.ReleaseMutex()
    }
    $mutex.Dispose()
}
