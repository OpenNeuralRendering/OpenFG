# SPDX-License-Identifier: GPL-3.0-or-later
# OpenFG.asi checks outside a game (docs/ASI.md). Needs the runtime build (cmake --build runtime/build --config Release),
# the kit scene and the RTX run manifests tools/fg_rt.py reads, and an nvngx_dlssg.dll folder.
#   powershell -File asi\test\run_tests.ps1 -Out D:\asi-test-fg\run -DlssgDir <folder> [-Opti <OptiScaler folder> ...]
# -Opti: real OptiScaler folders (a copy, never a game's), each with OptiScaler.dll and OptiScaler.ini set up as for a
# game (0.9.x: FGInput=nukems; 10: FGInput=nvngxfg; [Plugins] LoadAsiPlugins=true). OpenFG.asi, openfg\, OpenFG.ini and
# the test exe are copied in; the .asi goes where that OptiScaler looks for plugins (-PluginsSub).
param(
    [Parameter(Mandatory)] [string]$Out,
    [Parameter(Mandatory)] [string]$DlssgDir,
    [string[]]$Opti = @(),
    [string]$PluginsSub = "plugins",
    [Parameter(Mandatory)] [string]$Scene
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$stage = Join-Path $root "runtime\build\stage"
$test = Join-Path $stage "ofg_asi_test.exe"
New-Item -ItemType Directory -Force $Out | Out-Null
$failed = 0

function Same($a, $b) {
    $fa = Get-ChildItem $a -Filter *.rgba8
    if ($fa.Count -eq 0) { return $false }
    foreach ($f in $fa) {
        $g = Join-Path $b $f.Name
        if (-not (Test-Path $g) -or (Get-FileHash $f.FullName).Hash -ne (Get-FileHash $g).Hash) { return $false }
    }
    return $true
}

$plainIni = "[OpenFG]`r`nSharpWarp=false`r`nReflectionGuard=false`r`nUiRecompose=false`r`n[Debug]`r`nWaitForBuild=true`r`n"
function Host-Folder($dir, $dll, $ini = $plainIni) {
    New-Item -ItemType Directory -Force (Join-Path $dir "plugins") | Out-Null
    Copy-Item $dll (Join-Path $dir "OptiScaler.dll") -Force
    Copy-Item (Join-Path $stage "asi\OpenFG.asi") (Join-Path $dir "plugins") -Force
    # a fresh copy: Copy-Item into an existing openfg\ would nest it (openfg\openfg) and leave the old files in use
    Remove-Item (Join-Path $dir "openfg") -Recurse -Force -ErrorAction SilentlyContinue
    Copy-Item (Join-Path $stage "openfg") (Join-Path $dir "openfg") -Recurse -Force
    $ini | Set-Content (Join-Path $dir "OpenFG.ini") -NoNewline
}

# the DLL path as our OptiScaler drives it (one Evaluate per generated frame), 2X and 3X
$env:OFG_VAL_INDEXED = "1"
foreach ($m in 2, 3) { python (Join-Path $root "tools\fg_rt.py") seq --mult $m --frames 10 --save 1,5,10 --out (Join-Path $Out "dll") | Select-Object -Last 1 }
# and 3X with the sharp warp and the reflection guard as our OptiScaler sets them
$env:OFG_CAND_BLEND = "0.25"; $env:OFG_CAND_GATE = "0.02"; $env:OFG_CAND_PICK = "0.2"
python (Join-Path $root "tools\fg_rt.py") seq --mult 3 --frames 10 --save 1,5,10 --out (Join-Path $Out "dll-guard") | Select-Object -Last 1
Remove-Item Env:OFG_VAL_INDEXED, Env:OFG_CAND_BLEND, Env:OFG_CAND_GATE, Env:OFG_CAND_PICK

function Run($name, $hostDll, $mult, [string[]]$extra) {
    $o = Join-Path $Out "$name"
    New-Item -ItemType Directory -Force $o | Out-Null
    $m = Join-Path $Out "dll\seq_1080_C_${mult}x\M"
    & $test $hostDll $Scene $m $o 10 $mult "1,5,10" --dlssg-dir $DlssgDir @extra | Tee-Object (Join-Path $o "run.txt") | Select-String "capability|Requirements|handle|host saw|calls" | Out-Host
    return $o
}

$official = Join-Path $Out "fake-official"; Host-Folder $official (Join-Path $stage "asi-test\official\OptiScaler.dll")
foreach ($m in 2, 3) {
    $o = Run "fake-official-${m}x" (Join-Path $official "OptiScaler.dll") $m @("--other", "1")
    if (Same $o (Join-Path $Out "dll\seq_1080_C_${m}x")) { "fake official ${m}X: generated frames bit for bit as the DLL" } else { "fake official ${m}X: DIFFERENT"; $failed++ }
}
$guard = Join-Path $Out "fake-official-guard"
Host-Folder $guard (Join-Path $stage "asi-test\official\OptiScaler.dll") "[OpenFG]`r`nSharpWarp=true`r`nReflectionGuard=true`r`nUiRecompose=false`r`n[Debug]`r`nWaitForBuild=true`r`n"
$o = Run "fake-official-guard-3x" (Join-Path $guard "OptiScaler.dll") 3 @("--other", "1")
$g = Join-Path $Out "dll-guard\seq_1080_C_3x"
if ((Same $o $g) -and -not (Same $g (Join-Path $Out "dll\seq_1080_C_3x"))) { "fake official 3X, reflection guard: bit for bit as the DLL with the guard" } else { "fake official 3X, reflection guard: DIFFERENT"; $failed++ }
$fork = Join-Path $Out "fake-fork"; Host-Folder $fork (Join-Path $stage "asi-test\fork\OptiScaler.dll")
$o = Run "fake-fork" (Join-Path $fork "OptiScaler.dll") 3 @("--other", "1")
if ((Get-Content (Join-Path $o "run.txt")) -match "FG creates 1, other creates 1") { "fake fork: the plugin stays off" } else { "fake fork: NOT OFF"; $failed++ }
$o = Run "fake-refuse" (Join-Path $official "OptiScaler.dll") 3 @("--size", "960x540")
if ((Get-Content (Join-Path $o "run.txt")) -match "FG creates 1, other creates 0, FG evaluates 22") { "refused size: handed to the host" } else { "refused size: NOT HANDED OVER"; $failed++ }

foreach ($dir in $Opti) {
    $name = Split-Path -Leaf $dir
    New-Item -ItemType Directory -Force (Join-Path $dir $PluginsSub) | Out-Null
    Copy-Item (Join-Path $stage "asi\OpenFG.asi") (Join-Path $dir $PluginsSub) -Force
    Remove-Item (Join-Path $dir "openfg") -Recurse -Force -ErrorAction SilentlyContinue
    Copy-Item (Join-Path $stage "openfg") (Join-Path $dir "openfg") -Recurse -Force
    $plainIni | Set-Content (Join-Path $dir "OpenFG.ini") -NoNewline
    Copy-Item $test $dir -Force   # OptiScaler.dll takes the exe's folder as the game's
    Push-Location $dir
    $o = Join-Path $Out $name
    New-Item -ItemType Directory -Force $o | Out-Null
    & (Join-Path $dir "ofg_asi_test.exe") (Join-Path $dir "OptiScaler.dll") $Scene (Join-Path $Out "dll\seq_1080_C_3x\M") $o 10 3 "1,5,10" --dlssg-dir $DlssgDir --other 2 2>$null |
        Tee-Object (Join-Path $o "run.txt") | Select-String "capability|Requirements|handle|calls"
    Pop-Location
    if (Same $o (Join-Path $Out "dll\seq_1080_C_3x")) { "${name} 3X: generated frames bit for bit as the DLL" } else { "${name} 3X: DIFFERENT"; $failed++ }
}
if ($failed) { "$failed check(s) FAILED"; exit 1 }
"all checks passed"
