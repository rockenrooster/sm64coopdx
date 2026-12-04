# Install or update sm64coopdx (coop-deluxe SM64, upstream's own Android build) on every
# connected adb device, in parallel, and push the base ROM to /sdcard/Download (where the
# game's ROM picker finds it).
#
#   .\install.ps1                         # install/update the APK + push the ROM on all devices
#   .\install.ps1 -Build                  # build the APK first (build.ps1)
#   .\install.ps1 -SkipRom                # APK only (install-all's -NoData maps here)
#   .\install.ps1 -Reinstall              # uninstall first (clears app data), then install
#   .\install.ps1 -ApkPath C:\other.apk   # a different APK
#   .\install.ps1 -Serial ZY22ABC         # only these devices
#   .\install.ps1 -NoWait                 # skip devices another project has locked
#
# Devices are shared with the other recomp projects: each one is locked through the shared
# ..\recomp-kb\tools\adb-lock.ps1 for the whole job and released in `finally`. Updates keep app
# data (adb install -r -d); -Reinstall wipes it.
[CmdletBinding()]
param(
    [switch]$Build,
    [switch]$Reinstall,
    [switch]$SkipRom,
    [switch]$NoWait,
    [int]$WaitMinutes = 30,
    [string]$ApkPath,
    [string[]]$Serial = @()
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\recomp-kb\tools\adb-lock.ps1') -Project 'sm64coopdx'

$Package = 'com.maniscat2.sm64coopdx'
$adb = (Get-Command adb -ErrorAction SilentlyContinue).Source
if (-not $adb) {
    $sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } elseif ($env:ANDROID_SDK_ROOT) { $env:ANDROID_SDK_ROOT } else { Join-Path $env:LOCALAPPDATA 'Android\Sdk' }
    $candidate = Join-Path $sdk 'platform-tools\adb.exe'
    if (Test-Path $candidate) { $adb = $candidate }
}
if (-not $adb) { throw 'adb not found. Install Android platform-tools or set ANDROID_HOME.' }

if ($Build) {
    & (Join-Path $PSScriptRoot 'build.ps1')
    if ($LASTEXITCODE) { throw 'build.ps1 failed' }
}
if (-not $ApkPath) { $ApkPath = Join-Path $PSScriptRoot 'sm64coopdx-debug.apk' }
$ApkPath = $PSCmdlet.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ApkPath)
if (-not (Test-Path $ApkPath)) { throw "APK not found: $ApkPath (build it first with .\build.ps1, or pass -ApkPath)" }

# copy_rom.ps1 pushes 'Super Mario 64 (USA).z64'; baserom.us.z64 is the same US ROM.
$Rom = Join-Path $PSScriptRoot 'Super Mario 64 (USA).z64'
if (-not (Test-Path $Rom)) { $Rom = Join-Path $PSScriptRoot 'baserom.us.z64' }
if (-not $SkipRom -and -not (Test-Path $Rom)) { throw "base ROM not found: $Rom" }

$devices = @(Get-AdbDevices -Serial $Serial -Adb $adb)  # -Serial by either name: adb's (ip:port on Wi-Fi) or the phone's own; a phone on USB and Wi-Fi counts once
if (-not $devices.Count) { throw 'no adb devices connected (check "adb devices" and USB debugging)' }
$romNote = if ($SkipRom) { 'no ROM' } else { "ROM $(Split-Path $Rom -Leaf)" }
Write-Host ("APK {0:N1} MB, {1}; device(s): {2}" -f ((Get-Item $ApkPath).Length / 1MB), $romNote, ($devices -join ', '))

$tmp = Join-Path ([IO.Path]::GetTempPath()) ('sm64coopdx-install-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmp | Out-Null
$script:Children = New-Object System.Collections.Generic.List[System.Diagnostics.Process]
$held = New-Object System.Collections.Generic.List[string]
$rows = @{}
$sw = [Diagnostics.Stopwatch]::StartNew()

function Invoke-AdbParallel([string[]]$Targets, [string]$Step, [scriptblock]$ArgsFor) {
    $jobs = foreach ($d in $Targets) {
        $safe = $d -replace '[^\w.-]', '_'
        $out = Join-Path $tmp "$safe-$Step.out"
        $err = Join-Path $tmp "$safe-$Step.err"
        $p = Start-Process -FilePath $adb -ArgumentList (& $ArgsFor $d) -NoNewWindow -PassThru `
            -RedirectStandardOutput $out -RedirectStandardError $err
        $script:Children.Add($p)
        [pscustomobject]@{ Device = $d; Process = $p; Out = $out; Err = $err }
    }
    foreach ($j in $jobs) { $j.Process.WaitForExit() }
    $res = @{}
    foreach ($j in $jobs) {
        $text = @((Get-Content $j.Out -ErrorAction SilentlyContinue) + (Get-Content $j.Err -ErrorAction SilentlyContinue)) -join "`n"
        $ok = $j.Process.ExitCode -eq 0 -and $text -notmatch 'Failure|failed|error:'
        $last = ($text -split "`n" | Where-Object { $_ -match '\S' } | Select-Object -Last 1)
        $res[$j.Device] = @($ok, $last, $text)
    }
    return $res
}

function Invoke-DeviceJob([string[]]$Targets) {
    if ($Reinstall) {
        $null = Invoke-AdbParallel $Targets 'uninstall' { param($d) @('-s', $d, 'uninstall', $Package) }
        Start-Sleep -Seconds 2   # let the package manager finish the teardown before install -r
    }
    $inst = Invoke-AdbParallel $Targets 'install' { param($d) @('-s', $d, 'install', '-r', '-d', "`"$ApkPath`"") }
    foreach ($d in $Targets) {
        $ok, $last, $text = $inst[$d]
        if ($text -match 'INSTALL_FAILED_UPDATE_INCOMPATIBLE') {
            $last = 'signature differs from the installed build: use -Reinstall (wipes app data) or sign with the same key'
        }
        $rows[$d] = [pscustomobject]@{ Device = $d; Install = $(if ($ok) { 'ok' } else { 'FAILED' }); Rom = '-'; Detail = $last }
        $null = Update-AdbLock $d
    }
    $ready = @($Targets | Where-Object { $rows[$_].Install -eq 'ok' })
    if (-not $SkipRom -and $ready.Count) {
        $push = Invoke-AdbParallel $ready 'push-rom' { param($d) @('-s', $d, 'push', "`"$Rom`"", '/sdcard/Download/') }
        foreach ($d in $ready) {
            $ok, $last, $null = $push[$d]
            $rows[$d].Rom = $(if ($ok) { 'pushed' } else { 'FAILED' })
            if ($last) { $rows[$d].Detail = $last }
            $null = Update-AdbLock $d
        }
    }
}

try {
    $pending = New-Object System.Collections.Generic.List[string]
    foreach ($d in $devices) { $pending.Add($d) }
    $deadline = [DateTime]::UtcNow.AddMinutes($WaitMinutes)
    while ($pending.Count) {
        $got = @()
        foreach ($d in @($pending)) {
            switch (Request-AdbLock $d) {
                'Acquired' { $held.Add($d); $got += $d; $null = $pending.Remove($d) }
                'Held' { $got += $d; $null = $pending.Remove($d) }
            }
        }
        if ($got.Count) {
            try { Invoke-DeviceJob $got }
            finally { foreach ($d in $got) { if ($held.Contains($d)) { Unlock-AdbDevice $d; $null = $held.Remove($d) } } }
        }
        if (-not $pending.Count) { break }
        if ($NoWait -or [DateTime]::UtcNow -gt $deadline) {
            foreach ($d in $pending) {
                $rows[$d] = [pscustomobject]@{ Device = $d; Install = 'skipped'; Rom = '-'; Detail = "locked by $(Get-AdbLockOwner $d)" }
            }
            break
        }
        foreach ($d in $pending) { Write-Host "    $d is locked by $(Get-AdbLockOwner $d); retrying in 15s" -ForegroundColor DarkYellow }
        Start-Sleep -Seconds 15
    }
} finally {
    foreach ($p in $script:Children) { if (-not $p.HasExited) { try { $p.Kill() } catch {} } }
    foreach ($d in @($held)) { Unlock-AdbDevice $d }
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
}

$rows.Values | Sort-Object Device | Format-Table -AutoSize
Write-Host ("Done in {0:N1}s" -f $sw.Elapsed.TotalSeconds)
if ($rows.Values | Where-Object { $_.Install -ne 'ok' -or ($_.Rom -eq 'FAILED') }) { exit 1 }
