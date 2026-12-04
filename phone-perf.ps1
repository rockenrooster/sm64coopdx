# Phone performance run for sm64coopdx: launches the installed APK and logs, every -Window seconds,
# SurfaceFlinger frame times (fps, P95, P99) plus big-core clocks and the thermal state; every
# -TopEvery windows the busiest threads. Builds with src/pc/perf_stats.c also log per-phase CPU
# times (logcat tag sm64perf), collected at the end. Holds the shared adb lock for the whole run.
#
#   .\phone-perf.ps1 -Seconds 285 -Tour           # muted level tour (phone-perf-tour.lua: BOB, WF, JRB, LLL,
#                                                 # CCM, THI, TTM, castle grounds, 31 s each), vsync as configured
#   .\phone-perf.ps1 -Seconds 285 -Tour -Unlocked -AbPerf
#                                                 # vsync off + unlimited fps, old/new renderer paths alternating
#                                                 # per 5 s window: the in-game fps is the throughput
# -Tour / -Unlocked edit the game's sm64config.txt on the phone for the run and put the player's copy back after.
[CmdletBinding()]
param(
    [string]$Serial = '',          # adb serial or the phone's own; default: the first connected phone
    [int]$Seconds = 120,
    [int]$Window = 5,
    [int]$TopEvery = 4,
    [switch]$AbPerf,
    [switch]$NoPerfLog,
    [switch]$Tour,
    [switch]$Unlocked,
    [string]$Log
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\recomp-kb\tools\adb-lock.ps1') -Project 'sm64coopdx'
. (Join-Path $PSScriptRoot '..\recomp-kb\tools\sf-frames.ps1')

$Package = 'com.maniscat2.sm64coopdx'
$adb = $script:AdbLockAdb
$dev = @(Get-AdbDevices -Serial $Serial -Adb $adb | Where-Object { $Serial -or $_ -notlike 'emulator-*' }) | Select-Object -First 1
if (-not $dev) { throw "no phone connected$(if ($Serial) { " as $Serial" })" }
if (-not $Log) { $Log = Join-Path $PSScriptRoot ("out\phone-perf-{0:yyyyMMdd-HHmmss}.log" -f (Get-Date)) }
New-Item -ItemType Directory -Force (Split-Path $Log) | Out-Null
function Out-Log([string]$s) { Write-Host $s; Add-Content -LiteralPath $Log -Value $s }

if (-not (Lock-AdbDevice $dev -TimeoutMinutes 30)) { throw "device $dev is locked by $(Get-AdbLockOwner $dev)" }
$UserDir = "/sdcard/com.maniscat2.sm64coopdx/user"
$edited = $Tour -or $Unlocked
try {
    $sh = { param($c) & $adb -s $dev shell $c 2>$null }
    & $sh "am force-stop $Package"
    if ($edited) {
        $edits = @()
        if ($Tour) {
            & $adb -s $dev push (Join-Path $PSScriptRoot 'phone-perf-tour.lua') "$UserDir/mods/phone-perf-tour.lua" | Out-Null
            $edits += "s/^master_volume .*/master_volume 0/"
        }
        if ($Unlocked) { $edits += "s/^vsync .*/vsync false/", "s/^framerate_mode .*/framerate_mode 2/" }
        $add = if ($Tour) { " && echo 'enable-mod: phone-perf-tour.lua' >> sm64config.txt" } else { '' }
        & $sh "cd $UserDir && cp sm64config.txt sm64config.perf-backup.txt && sed -i '$($edits -join '; ')' sm64config.txt$add"
    }
    & $sh "setprop debug.sm64.perf $(if ($NoPerfLog) { 0 } else { 1 }); setprop debug.sm64.abperf $(if ($AbPerf) { 1 } else { 0 })"
    & $sh "input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard; am force-stop $Package; logcat -c"
    Start-Sleep -Milliseconds 500
    & $sh "am start -n $Package/.sm64coopdxActivity" | Out-Null
    $t0 = Get-Date
    Out-Log ("{0:u} {1} {2}s window {3}s abperf {4}" -f (Get-Date), $dev, $Seconds, $Window, [bool]$AbPerf)

    $layer = $null
    $n = 0
    while (((Get-Date) - $t0).TotalSeconds -lt $Seconds) {
        if (-not $layer) {
            $layer = Get-SfLayerName -Lines (& $adb -s $dev shell dumpsys SurfaceFlinger --list 2>$null) -Package $Package
            if (-not $layer) { Start-Sleep -Seconds 1; continue }
        }
        $at = ((Get-Date) - $t0).TotalSeconds
        $m = Measure-SfFrames -Adb $adb -Serial $dev -Package $Package -Seconds $Window -Layer $layer
        if ($m.Frames -eq 0) { $layer = $null } # the SurfaceView was recreated: look the layer up again
        $freq = (& $sh 'cat /sys/devices/system/cpu/cpu6/cpufreq/scaling_cur_freq /sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq' | ForEach-Object { [int]($_ / 1000) }) -join '/'
        $therm = (& $sh "dumpsys thermalservice | grep -m1 'Thermal Status'") -replace '.*Status:\s*', ''
        $gpu = '?'
        $gb = (& $sh 'cat /sys/class/kgsl/kgsl-3d0/gpubusy') -split '\s+' | Where-Object { $_ }  # Adreno: busy total of the last sampling window
        if ($gb.Count -eq 2 -and [double]$gb[1] -gt 0) { $gpu = '{0:N0}%' -f (100 * [double]$gb[0] / [double]$gb[1]) }
        Out-Log ("t+{0,5:N1}s fps {1,5:N1} p50 {2,5:N2} p95 {3,5:N2} p99 {4,5:N2} max {5,6:N2} | big MHz {6} gpu {7} thermal {8}" -f `
            $at, $m.Fps, $m.P50, $m.P95, $m.P99, $m.Max, $freq, $gpu, $therm)
        if ((++$n % $TopEvery) -eq 0) {
            $procId = (& $sh "pidof $Package").Trim()
            if ($procId) {
                & $sh "top -H -b -d 1 -n 2 -p $procId -o TID,%CPU,CPU,NAME | tail -n +2 | sed -n '/TID/,`$p' | tail -n +2 | sort -k2 -rn | head -6" | ForEach-Object { Out-Log "    $_" }
            }
        }
        [void](Update-AdbLock $dev)
    }
    Out-Log '--- sm64perf ---'
    & $adb -s $dev logcat -d -v time -s sm64perf:I SDL:I 2>$null | Where-Object { $_ -match 'sm64perf|gfx_opengl' } | ForEach-Object { Out-Log $_ }
} finally {
    & $sh "am force-stop $Package; setprop debug.sm64.perf 0; setprop debug.sm64.abperf 0"
    if ($edited) {
        & $sh "cd $UserDir && mv sm64config.perf-backup.txt sm64config.txt; rm -f mods/phone-perf-tour.lua"
    }
    Unlock-AdbDevice $dev
}
Out-Log "log: $Log"
