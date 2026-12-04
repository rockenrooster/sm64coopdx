# Phone performance run for sm64coopdx: launches the installed APK and logs, every -Window seconds,
# SurfaceFlinger frame times (fps, P95, P99) plus big-core clocks and the thermal state; every
# -TopEvery windows the busiest threads. Builds with src/pc/perf_stats.c also log per-phase CPU
# times (logcat tag sm64perf), collected at the end. Holds the shared adb lock for the whole run.
#
#   .\phone-perf.ps1 -Seconds 285 -Tour           # muted level tour (phone-perf-tour.lua: BOB, WF, JRB, LLL,
#                                                 # CCM, THI, TTM, castle grounds, 31 s each), vsync as configured
#   .\phone-perf.ps1 -Seconds 285 -Roam           # the same levels and times, flying laps over each one with a scripted
#                                                 # camera (phone-perf-roam.lua): a moving view, as in play
#   .\phone-perf.ps1 -Seconds 285 -Tour -Unlocked -AbPerf
#                                                 # vsync off + unlimited fps, old/new renderer paths alternating
#                                                 # per 5 s window: the in-game fps is the throughput
# -Tour / -Roam / -Unlocked / -Set edit the game's sm64config.txt on the phone for the run and put the player's copy back after.
[CmdletBinding()]
param(
    [string]$Serial = '',          # adb serial or the phone's own; default: the first connected phone
    [int]$Seconds = 120,
    [int]$Window = 5,
    [int]$TopEvery = 4,
    [switch]$AbPerf,
    [int]$AbExp = 0,               # N > 0: debug.sm64.abperf N+1: the change under test (bit N-1 of gPerfExperimentOff in the code) off
                                   # in every other window, "[off]" / "[on]" perf lines: one change against itself in one run
    [switch]$NoPerfLog,
    [switch]$Tour,
    [switch]$Roam,                 # the tour's levels with a moving camera (phone-perf-roam.lua) instead of standing still
    [string]$Mod = '',             # another test mod next to this script (e.g. phone-perf-menu.lua), enabled for the run like -Tour's
    [switch]$Unlocked,
    [switch]$NoRThread,            # render thread off (debug.sm64.rthread 0) for an A/B run
    [int]$Ahead = 0,               # frames the game thread may run ahead (debug.sm64.rtahead); 0: by vsync
    [switch]$NoLate,               # vsync: debug.sm64.rtlate 0 (the game thread begins the next frame at once) for an A/B run
    [switch]$CpuBench,             # CPU-cost run: -Unlocked, spinning waits (top CPU clock) and 2 frames drawn per refresh;
                                   # compare the game thread's work per frame, not the fps
    [string]$Affinity = '',        # cores for the game and render threads (debug.sm64.affinity): not given: the build's own choice
                                   # (Android: fast); 0 (scheduler), fast, big, a hex mask, or two with a comma (game,render: 80,40)
    [switch]$NoShowClock,          # vsync: debug.sm64.showclock 0 (frames timed by the wall clock, as before) for an A/B run
    [switch]$InterpCheck,          # debug.sm64.interpcheck 1: every interpolated matrix against the uncached path ("interpcheck" lines)
    [switch]$Resume,               # 40 s in: home screen for 4 s, then back to the game (it must carry on: same process, ticks 30)
    [switch]$Shot,                 # a screenshot at the end of the run, next to the log (.png)
    [int]$Profile = 0,             # N > 0: 40 s in, a CPU profile of N seconds (simpleperf, cpu-clock at 2000 Hz, call graphs by frame
                                   # pointer), copied next to the log (.perf.data); the profiler disturbs that run's frame times
    [string[]]$Set = @(),          # config overrides for the run, e.g. -Set 'texture_filtering 1','msaa 0'
    [int]$AbTest = 0,              # debug.sm64.abtest N (implies -NoRThread): once a second the frame is drawn twice, old and new
                                   # code paths, and the pictures compared ("abtest" lines); 1 the legacy renderer paths, 2 perf
                                   # experiment bit 1 (the program change under test)
    [int]$AbDump = 0,              # with -AbTest: the Nth compared frame's two pictures (abtest_old/new.rgba), pulled next to the log
    [int]$HitchMs = 25,            # debug.sm64.hitchms: a frame longer than this gets its own "hitch game" / "hitch rt" line
                                   # (what it spent its time on); 0: none
    [string]$Log
)
$ErrorActionPreference = 'Stop'
if ($CpuBench) { $Unlocked = $true }
if ($AbTest) { $NoRThread = $true }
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
$mod = if ($Mod) { $Mod } elseif ($Roam) { 'phone-perf-roam.lua' } elseif ($Tour) { 'phone-perf-tour.lua' } else { $null }
$edited = $mod -or $Unlocked -or $Set.Count
try {
    $sh = { param($c) & $adb -s $dev shell $c 2>$null }
    & $sh "am force-stop $Package"
    if ($edited) {
        $edits = @()
        if ($mod) {
            & $adb -s $dev push (Join-Path $PSScriptRoot $mod) "$UserDir/mods/$mod" | Out-Null
            $edits += "s/^master_volume .*/master_volume 0/"
        }
        if ($Unlocked) { $edits += "s/^vsync .*/vsync false/", "s/^framerate_mode .*/framerate_mode 2/" }
        foreach ($kv in $Set) { $k = ($kv -split ' ', 2)[0]; $edits += "s/^$k .*/$kv/" }
        $add = if ($mod) { " && echo 'enable-mod: $mod' >> sm64config.txt" } else { '' }
        & $sh "cd $UserDir && cp sm64config.txt sm64config.perf-backup.txt && sed -i '$($edits -join '; ')' sm64config.txt$add"
    }
    & $sh "setprop debug.sm64.perf $(if ($NoPerfLog) { 0 } else { 1 }); setprop debug.sm64.abperf $(if ($AbExp) { $AbExp + 1 } elseif ($AbPerf) { 1 } else { 0 }); setprop debug.sm64.rthread $(if ($NoRThread) { 0 } else { 1 }); setprop debug.sm64.rtahead $Ahead; setprop debug.sm64.rtspin $(if ($CpuBench) { 1 } else { 0 }); setprop debug.sm64.rtskip $(if ($CpuBench) { 2 } else { 0 }); setprop debug.sm64.rtlate $(if ($NoLate) { 0 } else { 1 }); setprop debug.sm64.affinity '$Affinity'; setprop debug.sm64.showclock $(if ($NoShowClock) { 0 } else { 1 }); setprop debug.sm64.interpcheck $(if ($InterpCheck) { 1 } else { 0 }); setprop debug.sm64.hitchms $HitchMs; setprop debug.sm64.abtest $AbTest; setprop debug.sm64.abdump $AbDump"
    & $sh "input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard; am force-stop $Package; logcat -c"
    Start-Sleep -Milliseconds 500
    & $sh "am start -n $Package/.sm64coopdxActivity" | Out-Null
    $t0 = Get-Date
    Out-Log ("{0:u} {1} {2}s window {3}s abperf {4} rthread {5} ahead {6} cpubench {7} mod {8} set {9} affinity {10} showclock {11}" -f (Get-Date), $dev, $Seconds, $Window, [bool]$AbPerf, (-not $NoRThread), $Ahead, [bool]$CpuBench, $mod, ($Set -join ","), $(if ($Affinity) { $Affinity } else { 'default' }), (-not $NoShowClock))

    # power drawn from the charger, 4 samples a second, where the shell may read it: with a full battery the
    # USB input is the phone's whole supply, so runs on a charger with the battery at 100% compare
    $powerFile = '/data/local/tmp/sm64power.txt'
    & $sh "rm -f $powerFile; nohup sh -c 'i=0; while [ `$i -lt $($Seconds * 4) ]; do read c < /sys/class/power_supply/usb/input_current_now; read v < /sys/class/power_supply/usb/voltage_now; echo `$c `$v; sleep 0.25; i=`$((i+1)); done' > $powerFile 2>/dev/null & echo `$! > $powerFile.pid"

    # temperature sensors, where the shell may read them (Qualcomm names): a slow core, a fast core, the board
    $zones = @{}
    foreach ($l in @(& $sh 'for z in /sys/class/thermal/thermal_zone*; do echo "$(cat $z/type 2>/dev/null) $z"; done')) {
        $p = "$l".Trim() -split ' '
        if ($p.Count -eq 2 -and $p[0]) { $zones[$p[0]] = $p[1] }
    }
    $tempPaths = @('cpu-0-0-usr', 'cpu-1-0-usr', 'quiet_therm' | ForEach-Object { if ($zones[$_]) { "$($zones[$_])/temp" } })

    $layer = $null
    $n = 0
    $resumed = $false
    $profiled = $false
    while (((Get-Date) - $t0).TotalSeconds -lt $Seconds) {
        if (-not $layer) {
            $layer = Get-SfLayerName -Lines (& $adb -s $dev shell dumpsys SurfaceFlinger --list 2>$null) -Package $Package
            if (-not $layer) { Start-Sleep -Seconds 1; continue }
        }
        $at = ((Get-Date) - $t0).TotalSeconds
        $m = Measure-SfFrames -Adb $adb -Serial $dev -Package $Package -Seconds $Window -Layer $layer
        if ($m.Frames -eq 0) { $layer = $null } # the SurfaceView was recreated: look the layer up again
        $mhz = @(& $sh 'cat /sys/devices/system/cpu/cpu6/cpufreq/scaling_cur_freq /sys/devices/system/cpu/cpu7/cpufreq/scaling_cur_freq /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq' | ForEach-Object { [int]($_ / 1000) })
        $freq = ($mhz | Select-Object -First 2) -join '/'
        $therm = (& $sh "dumpsys thermalservice | grep -m1 'Thermal Status'") -replace '.*Status:\s*', ''
        $gpu = '?'
        $gb = (& $sh 'cat /sys/class/kgsl/kgsl-3d0/gpubusy') -split '\s+' | Where-Object { $_ }  # Adreno: busy total of the last sampling window
        if ($gb.Count -eq 2 -and [double]$gb[1] -gt 0) { $gpu = '{0:N0}%' -f (100 * [double]$gb[0] / [double]$gb[1]) }
        $temps = if ($tempPaths.Count) { (@(& $sh "cat $($tempPaths -join ' ')") | ForEach-Object { '{0:N1}' -f ([double]$_ / 1000) }) -join '/' } else { '?' }
        # n: the frames SurfaceFlinger's history gave for this window (fewer than fps x window: some went unseen);
        # little: the clock of cpu0 (the game's threads often run on the slow cores, see the thread lines' CPU column);
        # temp: degrees C of a slow core / a fast core / the board
        Out-Log ("t+{0,5:N1}s fps {1,5:N1} p50 {2,5:N2} p95 {3,5:N2} p99 {4,5:N2} max {5,6:N2} | big MHz {6} gpu {7} thermal {8} n {9} little {10} temp {11}" -f `
            $at, $m.Fps, $m.P50, $m.P95, $m.P99, $m.Max, $freq, $gpu, $therm, $m.Frames, $mhz[2], $temps)
        if ((++$n % $TopEvery) -eq 0) {
            $procId = (& $sh "pidof $Package").Trim()
            if ($procId) {
                # the second sample (one second of use): thread id, %CPU, the core it ran on last, thread name
                & $sh "top -H -b -d 1 -n 2 -p $procId -o TID,%CPU,CPU,CMD | awk '/TID/{n++;next} n==2' | sort -k2 -rn | head -5" | ForEach-Object { Out-Log "    $_" }
            }
        }
        if ($Resume -and -not $resumed -and $at -ge 40) {
            $resumed = $true
            $pidBefore = (& $sh "pidof $Package").Trim()
            & $sh 'input keyevent KEYCODE_HOME'
            Start-Sleep -Seconds 4
            & $sh "am start -n $Package/.sm64coopdxActivity" | Out-Null
            Out-Log ("--- home at t+{0:N1}s, back at t+{1:N1}s, pid {2}" -f $at, ((Get-Date) - $t0).TotalSeconds, $pidBefore)
            $layer = $null # the surface is a new one
        }
        if ($Profile -gt 0 -and -not $profiled -and $at -ge 40) {
            $profiled = $true
            & $sh "simpleperf record --app $Package -e cpu-clock -f 2000 --call-graph fp --duration $Profile -o /data/local/tmp/sm64perf.data 2>&1 | tail -1" | ForEach-Object { Out-Log "    $_" }
            $data = [IO.Path]::ChangeExtension($Log, '.perf.data')
            & $adb -s $dev pull /data/local/tmp/sm64perf.data $data 2>$null | Out-Null
            & $sh 'rm -f /data/local/tmp/sm64perf.data'
            Out-Log ("--- profile from t+{0:N1}s to t+{1:N1}s: {2}" -f $at, ((Get-Date) - $t0).TotalSeconds, $data)
        }
        [void](Update-AdbLock $dev)
    }
    # the samples after the first 25 s (start-up and loading); microamps x microvolts
    $mw = @(@(& $sh "kill `$(cat $powerFile.pid) 2>/dev/null; cat $powerFile 2>/dev/null; rm -f $powerFile $powerFile.pid") | Select-Object -Skip 100 | ForEach-Object {
        $a = "$_".Trim() -split ' '
        if ($a.Count -eq 2 -and $a[0] -match '^\d+$' -and $a[1] -match '^\d+$') { [double]$a[0] * [double]$a[1] / 1e9 }
    })
    if ($mw.Count -ge 40) {
        $mean = ($mw | Measure-Object -Average).Average
        $sd = [math]::Sqrt((($mw | ForEach-Object { ($_ - $mean) * ($_ - $mean) }) | Measure-Object -Sum).Sum / ($mw.Count - 1))
        $batt = (& $sh 'cat /sys/class/power_supply/battery/status /sys/class/power_supply/battery/capacity') -join ' '
        Out-Log ("--- power from USB: mean {0:N0} mW, standard error {1:N0}, {2} samples (battery: {3})" -f $mean, ($sd / [math]::Sqrt($mw.Count)), $mw.Count, $batt)
    }
    if ($Resume) { Out-Log ("--- pid at the end {0} (the same as at the home line: the game carried on)" -f (& $sh "pidof $Package").Trim()) }
    if ($Shot) {
        $png = [IO.Path]::ChangeExtension($Log, '.png')
        & $sh 'screencap -p /data/local/tmp/sm64perf.png'
        & $adb -s $dev pull /data/local/tmp/sm64perf.png $png 2>$null | Out-Null
        & $sh 'rm -f /data/local/tmp/sm64perf.png'
        Out-Log "screenshot: $png"
    }
    if ($AbDump) {
        foreach ($n in 'abtest_old.rgba', 'abtest_new.rgba') {
            & $adb -s $dev pull "$UserDir/$n" ([IO.Path]::ChangeExtension($Log, ".$n")) 2>$null | Out-Null
            & $sh "rm -f $UserDir/$n"
        }
    }
    Out-Log '--- sm64perf ---'
    & $adb -s $dev logcat -d -v time -s sm64perf:I SDL:I SDL/APP:I 2>$null | Where-Object { $_ -match 'sm64perf|gfx_opengl' } | ForEach-Object { Out-Log $_ }
} finally {
    & $sh "am force-stop $Package; setprop debug.sm64.perf 0; setprop debug.sm64.abperf 0; setprop debug.sm64.rthread 1; setprop debug.sm64.rtahead 0; setprop debug.sm64.rtspin 0; setprop debug.sm64.rtskip 0; setprop debug.sm64.rtlate 1; setprop debug.sm64.affinity ''; setprop debug.sm64.showclock 1; setprop debug.sm64.interpcheck 0; setprop debug.sm64.hitchms ''; setprop debug.sm64.abtest 0; setprop debug.sm64.abdump 0"
    if ($edited) {
        & $sh "cd $UserDir && mv sm64config.perf-backup.txt sm64config.txt; rm -f mods/phone-perf-tour.lua mods/phone-perf-roam.lua$(if ($mod) { " mods/$mod" })"
    }
    Unlock-AdbDevice $dev
}
Out-Log "log: $Log"
