# install.ps1 - Install the built APK onto every connected adb device.
#
# Usage:
#   .\install.ps1              # install sm64coopdx-debug.apk to all devices,
#                              # then push the base ROM to each
#   .\install.ps1 -Reinstall   # uninstall first, then install (clears old data)
#   .\install.ps1 -SkipRom     # skip the ROM push (app only)
#   .\install.ps1 -ApkPath C:\path\to\other.apk
#
# Requires exactly one connected device by default; with multiple devices it
# installs to ALL of them. Exits non-zero if no devices are found or any
# install fails.
#
# Tip: chain it after a build -
#   .\build.ps1; .\install.ps1

[CmdletBinding()]
param(
    [string]$ApkPath,
    [switch]$Reinstall,
    [switch]$SkipRom
)

$ErrorActionPreference = 'Continue'
$Root = $PSScriptRoot

function Write-Step($m) { Write-Host "`n=== $m ===" -ForegroundColor Cyan }
function Write-Ok($m)   { Write-Host "  [OK] $m" -ForegroundColor Green }
function Write-Warn($m) { Write-Host "  [!]  $m" -ForegroundColor Yellow }
function Die($m)        { Write-Host "  [X]  $m" -ForegroundColor Red; Write-Host "`nPress Enter to exit..." -ForegroundColor DarkGray; Read-Host; exit 1 }

# --- Locate adb --------------------------------------------------------------------

$adb = (Get-Command adb -ErrorAction SilentlyContinue).Source
if (-not $adb) {
    # Fall back to the SDK platform-tools location.
    $sdk = $env:ANDROID_HOME; if (-not $sdk) { $sdk = $env:ANDROID_SDK_ROOT }
    if (-not $sdk) { $sdk = "$env:LOCALAPPDATA\Android\Sdk" }
    $candidate = Join-Path $sdk 'platform-tools\adb.exe'
    if (Test-Path $candidate) { $adb = $candidate }
}
if (-not $adb) { Die "adb not found. Install Android platform-tools or set ANDROID_HOME." }
Write-Ok "adb: $adb"

# --- Resolve the APK ---------------------------------------------------------------

if (-not $ApkPath) {
    $ApkPath = Join-Path $Root 'sm64coopdx-debug.apk'
}
# Resolve relative paths and ~ so adb gets a clean absolute Windows path.
$ApkPath = $PSCmdlet.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ApkPath)
if (-not (Test-Path $ApkPath)) { Die "APK not found: $ApkPath`n  Build it first with .\build.ps1" }
$sizeMB = [math]::Round((Get-Item $ApkPath).Length / 1MB, 1)
Write-Ok "APK: $ApkPath ($sizeMB MB)"

# --- Resolve the ROM ---------------------------------------------------------------
# After installing we push the base ROM to /sdcard/Download/ via copy_rom.ps1.
# Resolve it up front so we can fail fast instead of after a successful install.
$CopyRom = Join-Path $Root 'copy_rom.ps1'
if (-not $SkipRom -and -not (Test-Path $CopyRom)) {
    Die "copy_rom.ps1 not found at $CopyRom (expected next to install.ps1)."
}

# The package name to (optionally) uninstall. Matches app/build.gradle applicationId.
$Package = 'com.maniscat2.sm64coopdx'

# --- Enumerate devices -------------------------------------------------------------

Write-Step 'Connected devices'
# Skip the header/list-footer lines adb prints.
$devices = & $adb devices 2>$null | Select-String '\bdevice$' |
    ForEach-Object { ($_ -split '\s+')[0] }
if (-not $devices) { Die "No devices connected. Enable USB debugging and plug one in." }
foreach ($d in $devices) { Write-Ok $d }
Write-Host "  Found $($devices.Count) device(s)."

# --- Install to each ---------------------------------------------------------------

foreach ($serial in $devices) {
    Write-Step "Installing to $serial"
    $target = "-s $serial"

    if ($Reinstall) {
        Write-Host "  uninstalling $Package ..."
        & $adb -s $serial uninstall $Package 2>$null | Out-Null
        # ignore uninstall failure (package may not be installed yet)

        # Give the package manager a moment to finalize the teardown before the
        # next install - otherwise install -r can race the removal and fail
        # transiently with INSTALL_FAILED_* (especially right after a reconnect).
        Start-Sleep -Seconds 2
    }

    # -r replaces the existing app but KEEPS its data. Add -d to allow
    # downgrade if you ever build with a lower versionCode. Capture adb's
    # output so on failure we can show the real reason (e.g.
    # INSTALL_FAILED_UPDATE_INCOMPATIBLE) instead of a bare "failed".
    Write-Host "  installing ..."
    $installOutput = & $adb -s $serial install -r -d "$ApkPath" 2>&1 | Out-String
    Write-Host $installOutput.Trim()
    if ($LASTEXITCODE -ne 0 -or $installOutput -notmatch '(?i)\bSuccess\b') {
        Write-Warn "install failed on $serial (exit $LASTEXITCODE)."
        Write-Warn "  the message above is adb's actual reason."
        Write-Warn "  common fix: '.\install.ps1 -Reinstall' (uninstalls first, wipes app data),"
        Write-Warn "  or manually: adb -s $serial uninstall $Package"
        $failed = $true
    } else {
        Write-Ok "installed on $serial"

        # Push the base ROM to the device. copy_rom.ps1 runs a bare 'adb push'
        # (no -s), so set ANDROID_SERIAL to target this device when several are
        # connected. Skip with -SkipRom if you don't need the ROM refreshed.
        if (-not $SkipRom) {
            Write-Host "  pushing ROM ..."
            $oldSerial = $env:ANDROID_SERIAL
            $env:ANDROID_SERIAL = $serial
            try {
                & $CopyRom
                if ($LASTEXITCODE -ne 0) {
                    Write-Warn "ROM copy reported a failure on $serial (exit $LASTEXITCODE)."
                }
            } finally {
                $env:ANDROID_SERIAL = $oldSerial
            }
        }
    }
}

Write-Step 'Done'
if ($failed) {
    Die "One or more installs failed (see above)."
} else {
    Write-Host "All devices updated." -ForegroundColor Green
    Write-Host "`nPress Enter to exit..." -ForegroundColor DarkGray
    Read-Host
}
