# Fix After Update.ps1 -- run before every launch (Launch with OpenWF.bat calls it).
#
# After a Steam update Warframe.x64.exe is the stock image again. Its load-config DependentLoadFlags
# (0x800, LOAD_LIBRARY_SEARCH_SYSTEM32) stop Windows from loading the bootstrapper proxy DLL
# (WTSAPI32.dll) from the game folder, and the game says "Please run Warframe from the Launcher".
# This clears exactly those two bytes (the same change as Sideloadify / uc_sideload.py), keeping the
# stock executable as a backup. On an already patched executable it changes nothing.
#
# The "game version too new" refusal is handled in the DLL itself (an unlisted build is a warning
# since 2026-11-19), so nothing else needs updating for a plain hotfix.
param([string]$GameDir = (Split-Path -Parent $PSScriptRoot))
$ErrorActionPreference = 'Stop'

$exe = Join-Path $GameDir 'Warframe.x64.exe'
$dll = Join-Path $GameDir 'WTSAPI32.dll'
if (-not (Test-Path -LiteralPath $exe)) { Write-Host "[fix] Warframe.x64.exe not found in $GameDir"; exit 1 }
if (-not (Test-Path -LiteralPath $dll)) { Write-Host "[fix] WARNING: WTSAPI32.dll (bootstrapper) is missing from $GameDir" }

$LOAD_CONFIG_DIR = 10
$DEPENDENT_LOAD_FLAGS = 0x4E      # IMAGE_LOAD_CONFIG_DIRECTORY64.DependentLoadFlags (WORD)
$APP_DIR_FLAGS = 0x100 -bor 0x200 -bor 0x1000

# Locate the field (only the PE headers and the load-config directory are read).
$fs = [IO.File]::Open($exe, 'Open', 'Read', 'ReadWrite')
try {
    $br = New-Object IO.BinaryReader($fs)
    function ReadAt([long]$pos, [int]$n) { $fs.Position = $pos; return $br.ReadBytes($n) }
    $nt = [BitConverter]::ToUInt32((ReadAt 0x3C 4), 0)
    $sections = [BitConverter]::ToUInt16((ReadAt ($nt + 6) 2), 0)
    $optSize = [BitConverter]::ToUInt16((ReadAt ($nt + 20) 2), 0)
    $opt = $nt + 24
    $rva = [BitConverter]::ToUInt32((ReadAt ($opt + 112 + 8 * $LOAD_CONFIG_DIR) 4), 0)
    $field = $null
    if ($rva) {
        for ($i = 0; $i -lt $sections; $i++) {
            $h = $opt + $optSize + $i * 40
            $vsize = [BitConverter]::ToUInt32((ReadAt ($h + 8) 4), 0)
            $va = [BitConverter]::ToUInt32((ReadAt ($h + 12) 4), 0)
            $rsize = [BitConverter]::ToUInt32((ReadAt ($h + 16) 4), 0)
            $roff = [BitConverter]::ToUInt32((ReadAt ($h + 20) 4), 0)
            if ($va -le $rva -and $rva -lt $va + [Math]::Max($vsize, $rsize)) {
                $off = $rva - $va + $roff
                $declared = [BitConverter]::ToUInt32((ReadAt $off 4), 0)
                if ($declared -ge $DEPENDENT_LOAD_FLAGS + 2) { $field = $off + $DEPENDENT_LOAD_FLAGS }
                break
            }
        }
    }
    $flags = if ($null -ne $field) { [BitConverter]::ToUInt16((ReadAt $field 2), 0) } else { 0 }
}
finally { $fs.Dispose() }

if ($flags -eq 0 -or ($flags -band $APP_DIR_FLAGS)) {
    Write-Host ("[fix] Warframe.x64.exe already loads the bootstrapper (DependentLoadFlags=0x{0:X})" -f $flags)
    exit 0
}

$exeFull = (Resolve-Path -LiteralPath $exe).Path
if (Get-Process -Name 'Warframe.x64' -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path -ieq $exeFull }) {
    Write-Host "[fix] Warframe is running; close it and launch again to apply the fix"; exit 1
}

# Back up the stock executable once per image, then clear the two bytes in place.
$hash = (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash.ToLower()
$backupDir = Join-Path $GameDir '_autofix_backup'
New-Item -ItemType Directory -Force -Path $backupDir | Out-Null
$backup = Join-Path $backupDir ("Warframe.x64.exe.stock-{0}.bak" -f $hash.Substring(0, 12))
if (-not (Test-Path -LiteralPath $backup)) { Copy-Item -LiteralPath $exe -Destination $backup }

$fs = [IO.File]::Open($exe, 'Open', 'ReadWrite', 'None')
try { $fs.Position = $field; $fs.Write([byte[]](0, 0), 0, 2) }
finally { $fs.Dispose() }

$after = (Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash.ToLower()
Write-Host ("[fix] Patched Warframe.x64.exe after a game update: DependentLoadFlags 0x{0:X} -> 0 (stock {1}, patched {2}); stock copy in _autofix_backup" -f $flags, $hash.Substring(0, 12), $after.Substring(0, 12))
exit 0
