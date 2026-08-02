# build.ps1 - One-shot build script for the sm64coopdx Android APK.
#
# Usage:
#   .\build.ps1            # full clean-ish build (skips already-done steps)
#   .\build.ps1 -Clean     # wipe build outputs first, force a full rebuild
#   .\build.ps1 -Verbose   # show verbose output (PowerShell built-in)
#
# Place baserom.us.z64 (SHA1 9bef1128717f958171a4afac3ed78ee2bb4e86ce) in the
# repo root before running. Everything else is handled below.
#
# Output:
#   .\sm64coopdx-debug.apk         (copied here for convenience)
#   .\platform\app\build\outputs\apk\debug\app-debug.apk

[CmdletBinding()]
param(
    [switch]$Clean
)

# 'Continue' rather than 'Stop': native tools (gcc, make, ndk-build) emit benign
# warnings/progress on stderr, which 'Stop' misreads as fatal. We instead check
# $LASTEXITCODE explicitly after each native call and Die() on real failures.
$ErrorActionPreference = 'Continue'
$Root = $PSScriptRoot

function Write-Step($msg) { Write-Host "`n=== $msg ===" -ForegroundColor Cyan }
function Write-Ok($msg)   { Write-Host "  [OK] $msg" -ForegroundColor Green }
function Write-Warn($msg) { Write-Host "  [!]  $msg" -ForegroundColor Yellow }
function Die($msg)        { Write-Host "  [X]  $msg" -ForegroundColor Red; exit 1 }

# --- Locate required external tools ------------------------------------------------

# Python via the 'py' launcher (avoid the broken Windows Store 'python3' stub).
$Py = (Get-Command py -ErrorAction SilentlyContinue).Source
if (-not $Py) { Die "Python 'py' launcher not found. Install Python 3 (python.org) or MSYS2 python." }

# MSYS2 MinGW provides native gcc/g++ and mingw32-make for the host tools + asset make.
$MingwBin = 'C:\msys64\mingw64\bin'
if (-not (Test-Path "$MingwBin\mingw32-make.exe")) { Die "mingw32-make.exe not found at $MingwBin. Install MSYS2 'mingw-w64-x86_64-gcc' and 'make'." }

# Android SDK.
$Sdk = $env:ANDROID_HOME
if (-not $Sdk) { $Sdk = $env:ANDROID_SDK_ROOT }
if (-not $Sdk) { $Sdk = "$env:LOCALAPPDATA\Android\Sdk" }
if (-not (Test-Path $Sdk)) { Die "Android SDK not found. Set ANDROID_HOME or install via Android Studio." }

# JDK 17 - AGP 8.7.2's javac breaks on JDK 21 (com/sun/tools/javac/util/Context).
$Jdk17Candidates = @(
    'C:\Program Files\Eclipse Adoptium\jdk-17.0.20.8-hotspot',
    'C:\Program Files\Eclipse Adoptium\jdk-17*'
)
$Jdk17 = $null
foreach ($c in $Jdk17Candidates) {
    $hits = Get-ChildItem -Path $c -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($hits -and (Test-Path "$($hits.FullName)\bin\javac.exe")) { $Jdk17 = $hits.FullName; break }
}
# Fall back to a PATH lookup.
if (-not $Jdk17) {
    $javac = (Get-Command javac -ErrorAction SilentlyContinue).Source
    if ($javac) {
        $ver = & "$javac" -version 2>&1
        if ($ver -match '17\.') { $Jdk17 = Split-Path (Split-Path $javac) }
    }
}
if (-not $Jdk17) {
    Die "JDK 17 not found. Install Temurin 17: winget install EclipseAdoptium.Temurin.17.JDK"
}

Write-Host "Tools:"
Write-Host "  Python : $Py"
Write-Host "  MinGW  : $MingwBin"
Write-Host "  SDK    : $Sdk"
Write-Host "  JDK 17 : $Jdk17"

# --- Sanity: ROM -------------------------------------------------------------------

Write-Step 'Check ROM'
$Rom = Join-Path $Root 'baserom.us.z64'
if (-not (Test-Path $Rom)) {
    Die "baserom.us.z64 not found in repo root. Place your US SM64 ROM (SHA1 9bef1128717f958171a4afac3ed78ee2bb4e86ce) there."
}
Write-Ok 'baserom.us.z64 present'

# --- Optional clean ----------------------------------------------------------------

if ($Clean) {
    Write-Step 'Clean'
    Remove-Item -Recurse -Force (Join-Path $Root 'build') -ErrorAction SilentlyContinue
    Remove-Item -Recurse -Force (Join-Path $Root 'platform\app\build') -ErrorAction SilentlyContinue
    Write-Ok 'Build outputs removed'
}

# --- Patch extract_assets.py for Windows (once) ------------------------------------
# The script hardcodes 'python3', which on Windows hits the Store stub (exit 9009).
# Use sys.executable instead. Idempotent.

Write-Step 'Patch extract_assets.py (Windows python3 fix)'
$eaPath = Join-Path $Root 'extract_assets.py'
$ea = Get-Content $eaPath -Raw
if ($ea -match '"python3"') {
    $ea = $ea -replace '"python3",\s*\n(\s*)"tools/disassemble_sound.py"', 'sys.executable,`n            "tools/disassemble_sound.py"'
    Set-Content -Path $eaPath -Value $ea -NoNewline
    Write-Ok 'Patched python3 -> sys.executable'
} else {
    Write-Ok 'Already patched'
}

# --- Extract assets from the ROM ---------------------------------------------------
# Generates source assets (.png/.aiff/.m64) from the ROM. Skip if already done.

Write-Step 'Extract ROM assets'
$marker = Join-Path $Root 'build\us_pc\sound\sound_data.ctl.inc.c'
if (-not (Test-Path $marker)) {
    & $Py (Join-Path $Root 'extract_assets.py') us
    if ($LASTEXITCODE -ne 0) { Die "Asset extraction failed." }
    Write-Ok 'Assets extracted'
} else {
    Write-Ok 'Already extracted (skipping)'
}

# --- Build host tools --------------------------------------------------------------
# n64graphics, n64graphics_ci, n64cksum, vadpcm_enc, tabledesign, etc. are needed
# to convert .png -> .inc.c during the asset make. We build them directly with the
# MinGW gcc because make's subshells lose a writable TMP/TEMP on Windows.

Write-Step 'Build host tools'
$env:TMP = Join-Path $env:LOCALAPPDATA 'Temp\gccbuild'
$env:TEMP = $env:TMP
New-Item -ItemType Directory -Force -Path $env:TMP | Out-Null
$oldPath = $env:PATH
$env:PATH = "$MingwBin;$oldPath"
Push-Location (Join-Path $Root 'tools')
try {
    # audiofile lib (needed by tabledesign). Skip if already built.
    if (-not (Test-Path 'audiofile\libaudiofile.a')) {
        Push-Location 'audiofile'
        & "$MingwBin\g++.exe" -std=c++11 -O2 -I. -c audiofile.cpp -o audiofile.o 2>$null
        & "$MingwBin\ar.exe" rcs libaudiofile.a audiofile.o 2>$null
        Pop-Location
        if (-not (Test-Path 'audiofile\libaudiofile.a')) { Die 'Failed to build audiofile lib' }
    }

    $cflags = '-I../include -I. -Wall -Wextra -Wno-unused-parameter -Wno-error=implicit-function-declaration -pedantic -std=c99 -O2 -s'
    # (name, extra cflags, sources, extra ldflags)
    $tools = @(
        ,@('n64graphics_ci', '', 'n64graphics_ci_dir/n64graphics_ci.c n64graphics_ci_dir/exoquant/exoquant.c n64graphics_ci_dir/utils.c', '')
        ,@('n64cksum', '-DN64CKSUM_STANDALONE', 'n64cksum.c utils.c', '')
        ,@('textconv', '', 'textconv.c utf8.c hashtable.c', '')
        ,@('patch_libultra_math', '', 'patch_libultra_math.c', '')
        ,@('aifc_decode', '', 'aifc_decode.c', '')
        ,@('aiff_extract_codebook', '', 'aiff_extract_codebook.c', '')
        ,@('extract_data_for_mio', '', 'extract_data_for_mio.c', '')
        ,@('vadpcm_enc', '-Wno-unused-result -Wno-uninitialized -Wno-sign-compare -Wno-absolute-value', 'sdk-tools/adpcm/vadpcm_enc.c sdk-tools/adpcm/vpredictor.c sdk-tools/adpcm/quant.c sdk-tools/adpcm/util.c sdk-tools/adpcm/vencode.c', '')
        ,@('tabledesign', '-Iaudiofile -Wno-uninitialized', 'sdk-tools/tabledesign/codebook.c sdk-tools/tabledesign/estimate.c sdk-tools/tabledesign/print.c sdk-tools/tabledesign/tabledesign.c', '-Laudiofile -laudiofile -lstdc++')
        ,@('mio0', '-DMIO0_STANDALONE', 'libmio0.c', '')
        ,@('n64graphics', '-DN64GRAPHICS_STANDALONE', 'n64graphics.c utils.c', '')
        ,@('skyconv', '', 'skyconv.c n64graphics.c utils.c', '')
    )
    foreach ($t in $tools) {
        $name = $t[0]; $cf = $t[1]; $src = $t[2]; $ld = $t[3]
        $out = "$name.exe"
        if (Test-Path $out) { continue }
        Write-Host "  building $name"
        $args = @()
        $args += ($cflags -split ' ')
        if ($cf) { $args += ($cf -split ' ') }
        $args += ($src -split ' ')
        $args += '-o', $out, '-lm'
        if ($ld) { $args += ($ld -split ' ') }
        & "$MingwBin\gcc.exe" @args 2>$null
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path $out)) { Die "Failed to build tool: $name" }
    }
    Write-Ok 'Host tools ready'
} finally {
    Pop-Location
    $env:PATH = $oldPath
}

# --- Generate build/us_pc assets (the .inc.c files) --------------------------------
# Run the desktop make to generate all the texture/sound .inc.c files into build/.
# The desktop build is expected to FAIL at the final link step (missing SDL2/GLEW
# for a .exe we don't need) - by then every asset .inc.c is already written.

Write-Step 'Generate build assets (.inc.c)'
if (-not (Test-Path (Join-Path $Root 'build\us_pc\actors\bowser_key\bowser_key_left.rgba16.inc.c'))) {
    Push-Location $Root
    try {
        $env:TMP = Join-Path $env:LOCALAPPDATA 'Temp\gccbuild'
        $env:TEMP = $env:TMP
        $env:PATH = "$MingwBin;$oldPath"
        # make writes progress + the expected final link error to stderr. The
        # build is expected to fail at the link step - by then every asset .inc.c
        # is already written, which is all we need.
        & "$MingwBin\mingw32-make.exe" -j4 VERSION=us TARGET_N64=0 2>&1 | Out-Null
        Write-Ok 'Desktop asset make complete (link step may have failed - that is expected)'
    } finally {
        Pop-Location
        $env:PATH = $oldPath
    }
} else {
    Write-Ok 'build/us_pc assets already present (skipping)'
}

# --- Android-only touch-control textures -------------------------------------------
# The desktop make never builds these (no touch UI), but the Android ndk-build
# compiles controller_touchscreen_textures.c which #includes them. Generate directly.

Write-Step 'Touch-control textures'
$touchDir = Join-Path $Root 'textures\touchcontrols'
$buildTouchDir = Join-Path $Root 'build\us_pc\textures\touchcontrols'
New-Item -ItemType Directory -Force -Path $buildTouchDir | Out-Null
$missing = Get-ChildItem $touchDir -Filter '*.rgba16.png' | Where-Object {
    -not (Test-Path (Join-Path $buildTouchDir "$($_.BaseName).inc.c"))
}
if ($missing) {
    foreach ($png in $missing) {
        $out = Join-Path $buildTouchDir "$($png.BaseName).inc.c"
        & (Join-Path $Root 'tools\n64graphics.exe') -s u8 -i $out -g $png.FullName -f rgba16 2>$null
        if ($LASTEXITCODE -ne 0) { Die "Failed to convert $($png.Name)" }
    }
    Write-Ok "Generated $($missing.Count) touch textures"
} else {
    Write-Ok 'Touch textures already present (skipping)'
}

# --- Gradle / Android APK ----------------------------------------------------------

Write-Step 'Build Android APK (assembleDebug)'
$env:ANDROID_SDK_ROOT = $Sdk
$env:ANDROID_HOME = $Sdk
$env:JAVA_HOME = $Jdk17
Push-Location (Join-Path $Root 'platform')
try {
    # --no-daemon: a stale daemon on JDK 21 will reproduce the JdkJavaCompiler failure.
    & '.\gradlew.bat' assembleDebug --no-daemon
    if ($LASTEXITCODE -ne 0) { Die "Gradle assembleDebug failed." }
} finally {
    Pop-Location
}

# --- Copy output -------------------------------------------------------------------

Write-Step 'Output'
$apk = Join-Path $Root 'platform\app\build\outputs\apk\debug\app-debug.apk'
if (-not (Test-Path $apk)) { Die "APK not found at $apk" }
$dest = Join-Path $Root 'sm64coopdx-debug.apk'
Copy-Item $apk $dest -Force
$sizeMB = [math]::Round((Get-Item $dest).Length / 1MB, 1)
Write-Ok "APK: $dest ($sizeMB MB)"
Write-Host "`nDone. Install with:  adb install `"$dest`"" -ForegroundColor Green
