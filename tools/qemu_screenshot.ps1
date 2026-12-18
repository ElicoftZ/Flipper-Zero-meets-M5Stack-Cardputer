<#
.SYNOPSIS
    Build the Cardputer ADV firmware for QEMU, run it, and turn the frames the
    QEMU display sink writes into numbered PNGs.

.DESCRIPTION
    Two stages:

      1. BUILD   idf.py -B build_qemu -DFLIPPER_BOARD=<board>
                 -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.<board>;sdkconfig.qemu" build

      2. RUN     idf.py -B build_qemu qemu --qemu-extra-args "<extra>"
                 QEMU is killed -RunSeconds after the qemu-system-xtensa process
                 appears (not from the start of the command, so the incremental
                 build before it does not eat the window).

    While QEMU runs, the script polls the frame artefact the display sink writes
    (a PPM, or a raw image that embeds P6 blocks) and snapshots every change.
    Every snapshot is re-encoded as a canonical P6 PPM, then converted to PNG
    with System.Drawing - no ImageMagick, no ffmpeg, no external tools.

.PARAMETER RunSeconds
    Seconds to let QEMU run after it starts. Alias: -TimeoutSeconds (default 45).

.PARAMETER SampleMs
    Poll interval in milliseconds while QEMU runs (default 400).

.PARAMETER MaxFrames
    Hard ceiling on captured frames (default 240).

.PARAMETER FramePath
    File or directory to watch, if auto-discovery does not find the sink output.
    Auto-discovery already covers <build>/qemu_frames, <build>/frames,
    <build>/display, <repo>/qemu_frames, *.ppm in the build dir, and the
    qemu_flash.bin / *.img / *.raw / *.bin containers in the build dir.

.PARAMETER QemuExtraArgs
    Verbatim string handed to idf.py --qemu-extra-args. idf.py splits this on
    spaces and appends it to the QEMU command line, so paths here must not
    contain spaces. Empty by default: the sink's own discovery needs no flags.

.PARAMETER Rgb565ByteOrder
    Byte order assumed when a frame turns out to be RGB565 (2 bytes/pixel) rather
    than P6 RGB888 (3 bytes/pixel). 'le' default, 'be' if colours come out
    swapped.

.PARAMETER SyncReplay
    The replay script is embedded in the image from targets/<board>/qemu_input.txt
    (EMBED_FILES in components/input/CMakeLists.txt). This switch copies
    tools/qemu_input.txt there before the build; without it a mismatch is only
    reported.

.EXAMPLE
    powershell -NoProfile -File tools\qemu_screenshot.ps1 -RunSeconds 45

.EXAMPLE
    powershell -NoProfile -File tools\qemu_screenshot.ps1 -NoBuild -NoQemu -KeepPpm
#>
[CmdletBinding()]
param(
    [Alias('TimeoutSeconds')]
    [int]$RunSeconds = 45,
    [string]$BuildDir = 'build_qemu',
    [string]$OutputDir = 'docs/qemu_screenshots',
    [int]$SampleMs = 400,
    [int]$MaxFrames = 240,
    [int]$BuildTimeoutSeconds = 1800,
    [string]$FramePath = '',
    [string]$QemuExtraArgs = '',
    [string]$Board = 'm5stack_cardputer_adv',
    [ValidateSet('le', 'be')]
    [string]$Rgb565ByteOrder = 'le',
    [switch]$ForceRgb565,
    [string]$Replay = 'tools/qemu_input.txt',
    [string]$IdfPath = 'D:\Espressif\frameworks\esp-idf-v5.4.1',
    [string]$IdfToolsPath = 'D:\Espressif',
    [string]$IdfPython = 'D:\Espressif\tools\idf-python\3.11.2\python.exe',
    [switch]$KeepPpm,
    [switch]$NoBuild,
    [switch]$NoQemu,
    [switch]$SyncReplay,
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------
$repoRoot = if ($PSScriptRoot) { Split-Path -Parent $PSScriptRoot } else { (Get-Location).Path }

$buildDirAbs = if ([System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $repoRoot $BuildDir }
$outDirAbs = if ([System.IO.Path]::IsPathRooted($OutputDir)) { $OutputDir } else { Join-Path $repoRoot $OutputDir }
$ppmDirAbs = Join-Path $buildDirAbs 'qemu_screenshot_ppm'
$replayAbs = if ($Replay -and ([System.IO.Path]::IsPathRooted($Replay)) ) { $Replay } else { Join-Path $repoRoot $Replay }
$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) 'flipper_qemu'
$buildLog = Join-Path $buildDirAbs 'qemu_screenshot_build.log'
$runLog = Join-Path $buildDirAbs 'qemu_screenshot_run.log'
$runErrLog = Join-Path $buildDirAbs 'qemu_screenshot_run.err.log'

# python_env first, then the bare idf-python: export.bat shells out to `python`
# and the Microsoft Store alias on PATH exits 1, which silently drops every tool
# (qemu included) off PATH. The absolute interpreters are both real.
$idfPythonDir = Split-Path -Parent $IdfPython
$idfEnvPythonDir = Join-Path $IdfToolsPath 'python_env\idf5.4_py3.11_env\Scripts'
$exportBat = Join-Path $IdfPath 'export.bat'

$sdkconfigDefaults = "sdkconfig.defaults;sdkconfig.defaults.$Board;sdkconfig.qemu"

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
function Write-Step([string]$Text) {
    Write-Host ("[qemu] " + $Text) -ForegroundColor Cyan
}

function Write-Note([string]$Text) {
    Write-Host ("[qemu] " + $Text) -ForegroundColor DarkGray
}

function New-IdfBatchFile {
    param([string]$Path, [string[]]$Commands)
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add('@echo off')
    $lines.Add('set "IDF_TOOLS_PATH=' + $IdfToolsPath + '"')
    $lines.Add('set "IDF_PATH=' + $IdfPath + '"')
    $lines.Add('set "PATH=' + $idfEnvPythonDir + ';' + $idfPythonDir + ';%PATH%"')
    $lines.Add('call "' + $exportBat + '"')
    $lines.Add('if errorlevel 1 (echo [qemu] export.bat failed & exit /b 10)')
    $lines.Add('cd /d "' + $repoRoot + '"')
    foreach ($c in $Commands) { $lines.Add($c) }
    $lines.Add('exit /b %errorlevel%')
    if ([System.IO.File]::Exists($Path)) { [System.IO.File]::Delete($Path) }
    [System.IO.File]::WriteAllLines($Path, $lines, [System.Text.Encoding]::ASCII)
}

function Get-FrameWatchFiles {
    $found = New-Object System.Collections.ArrayList
    $dirs = @(
        (Join-Path $buildDirAbs 'qemu_frames'),
        (Join-Path $buildDirAbs 'frames'),
        (Join-Path $buildDirAbs 'display'),
        (Join-Path $repoRoot 'qemu_frames')
    )
    foreach ($d in $dirs) {
        if (-not (Test-Path -LiteralPath $d)) { continue }
        foreach ($f in (Get-ChildItem -LiteralPath $d -Recurse -File -ErrorAction SilentlyContinue)) {
            [void]$found.Add($f)
        }
    }
    if (Test-Path -LiteralPath $buildDirAbs) {
        foreach ($f in (Get-ChildItem -LiteralPath $buildDirAbs -File -ErrorAction SilentlyContinue)) {
            if ($f.Extension -eq '.ppm' -or $f.Name -match 'qemu_flash\.bin$|\.img$|\.raw$') {
                [void]$found.Add($f)
            }
        }
    }
    if ($FramePath) {
        $p = if ([System.IO.Path]::IsPathRooted($FramePath)) { $FramePath } else { Join-Path $repoRoot $FramePath }
        if (Test-Path -LiteralPath $p) {
            $item = Get-Item -LiteralPath $p
            if ($item.PSIsContainer) {
                foreach ($f in (Get-ChildItem -LiteralPath $p -Recurse -File -ErrorAction SilentlyContinue)) { [void]$found.Add($f) }
            } else {
                [void]$found.Add($item)
            }
        }
    }
    # A frame file is at most 240x135x3 bytes plus a header; containers are the
    # flash image (8 MB) or a FAT slab. Anything past 64 MB is not a frame sink.
    $list = @($found | Where-Object { $_.Length -le 67108864 } | Sort-Object FullName -Unique)
    return $list
}

# P6 header at $Index: "P6" <ws> width <ws> height <ws> maxval <ws> raster
function Read-PpmHeader {
    param([string]$Latin, [int]$Index)
    $len = $Latin.Length
    $p = $Index + 2
    $vals = New-Object System.Collections.Generic.List[int]
    $guard = 0
    while ($vals.Count -lt 3 -and $p -lt $len -and $guard -lt 4096) {
        $c = [int]$Latin[$p]
        if ($c -eq 35) { # '#'
            while ($p -lt $len -and [int]$Latin[$p] -ne 10 -and [int]$Latin[$p] -ne 13) { $p++ }
            $guard++
            continue
        }
        if ($c -eq 32 -or $c -eq 9 -or $c -eq 10 -or $c -eq 13) { $p++; $guard++; continue }
        if ($c -lt 48 -or $c -gt 57) { return $null }
        $start = $p
        while ($p -lt $len -and [int]$Latin[$p] -ge 48 -and [int]$Latin[$p] -le 57) { $p++ }
        $vals.Add([int]$Latin.Substring($start, $p - $start))
        $guard++
    }
    if ($vals.Count -lt 3) { return $null }
    if ($p -ge $len) { return $null }
    $w = $vals[0]
    $h = $vals[1]
    $m = $vals[2]
    if ($w -lt 1 -or $w -gt 4096 -or $h -lt 1 -or $h -gt 4096 -or $m -lt 1 -or $m -gt 65535) { return $null }
    # exactly one whitespace byte separates the header from the raster
    return [pscustomobject]@{ Width = $w; Height = $h; MaxVal = $m; DataOffset = ($p + 1) }
}

function Convert-BlobToRgb {
    param(
        [byte[]]$Bytes,
        [int]$Offset,
        [int]$Width,
        [int]$Height,
        [int]$MaxVal,
        [bool]$Is565
    )
    $count = $Width * $Height
    $rgb = New-Object byte[] ($count * 3)
    if ($Is565) {
        $swap = ($Rgb565ByteOrder -eq 'be')
        for ($i = 0; $i -lt $count; $i++) {
            $lo = [int]$Bytes[$Offset + $i * 2]
            $hi = [int]$Bytes[$Offset + $i * 2 + 1]
            if ($swap) { $v = ($lo -shl 8) -bor $hi } else { $v = ($hi -shl 8) -bor $lo }
            # 5/6/5 fields, expanded by bit replication so 0x1F -> 255 and
            # 0x3F -> 255 exactly, no rounding table
            $r5 = ($v -shr 11) -band 0x1F
            $g6 = ($v -shr 5) -band 0x3F
            $b5 = $v -band 0x1F
            $rgb[$i * 3 + 0] = [byte](($r5 -shl 3) -bor ($r5 -shr 2))
            $rgb[$i * 3 + 1] = [byte](($g6 -shl 2) -bor ($g6 -shr 4))
            $rgb[$i * 3 + 2] = [byte](($b5 -shl 3) -bor ($b5 -shr 2))
        }
        return $rgb
    }
    if ($MaxVal -le 255) {
        [System.Array]::Copy($Bytes, $Offset, $rgb, 0, $count * 3)
        return $rgb
    }
    # 16-bit samples, PPM is big-endian per channel: keep the high byte
    for ($i = 0; $i -lt ($count * 3); $i++) {
        $rgb[$i] = $Bytes[$Offset + $i * 2]
    }
    return $rgb
}

# Scan arbitrary bytes for embedded P6 blocks. A .ppm is a single block; the
# flash image or a FAT slab written by the sink holds many back-to-back.
function Get-PpmBlocks {
    param([byte[]]$Bytes, [string]$Origin)
    $blocks = New-Object System.Collections.ArrayList
    if ($Bytes.Length -lt 12) { return $blocks }
    $latin = [System.Text.Encoding]::GetEncoding(28591).GetString($Bytes)
    $i = 0
    while ($i -lt ($Bytes.Length - 4) -and $blocks.Count -lt 32) {
        $idx = $latin.IndexOf('P6', $i, [StringComparison]::Ordinal)
        if ($idx -lt 0) { break }
        $hdr = Read-PpmHeader -Latin $latin -Index $idx
        if ($null -eq $hdr) { $i = $idx + 2; continue }

        $w = $hdr.Width
        $h = $hdr.Height
        $off = $hdr.DataOffset
        $avail = $Bytes.Length - $off
        $need24 = $w * $h * 3
        $need16 = $w * $h * 2
        $need48 = $w * $h * 6
        $use565 = $false
        $stride = 0

        if ($hdr.MaxVal -gt 255) {
            # 16 bits per sample, big-endian: 6 bytes per pixel
            if ($avail -lt $need48) { $i = $idx + 2; continue }
            $stride = $need48
        } elseif ($ForceRgb565) {
            if ($avail -lt $need16) { $i = $idx + 2; continue }
            $use565 = $true
        } else {
            # Two layouts reach this file: RGB888 (spec P6) and the driver's raw
            # RGB565. Back-to-back blocks give it away - the next header lands
            # exactly at off+2Bpp or off+3Bpp. With no second block, an exact
            # size match decides; otherwise assume spec P6 (RGB888).
            $next3 = -1
            if (($off + $need24 + 2) -le $latin.Length) {
                if ($latin.Substring($off + $need24, 2) -ceq 'P6') { $next3 = $off + $need24 }
            }
            $next2 = -1
            if (($off + $need16 + 2) -le $latin.Length) {
                if ($latin.Substring($off + $need16, 2) -ceq 'P6') { $next2 = $off + $need16 }
            }
            if ($next2 -ge 0 -and $next3 -lt 0) {
                $use565 = $true
            } else {
                $exact24 = ($avail -eq $need24)
                $exact16 = ($avail -eq $need16)
                if ($exact16 -and -not $exact24) { $use565 = $true }
                elseif ($exact24 -and -not $exact16) { $use565 = $false }
                elseif ($avail -ge $need24) { $use565 = $false }
                elseif ($avail -ge $need16) { $use565 = $true }
                else { $i = $idx + 2; continue }
            }
        }

        $stride = if ($use565) { $need16 } else { $need24 }
        if ($hdr.MaxVal -gt 255) { $stride = $need48 }

        # The sink prefixes each PPM with "QMPM" + a little-endian frame counter
        # (components/furi_hal/furi_hal_display_qemu.c). The counter is what
        # makes a torn flash write detectable from the host.
        $seq = $null
        $seqOffset = -1
        if ($idx -ge 8) {
            if ($latin.Substring($idx - 8, 4) -ceq 'QMPM') {
                $seqOffset = $idx - 4
                if (($seqOffset + 4) -le $Bytes.Length) {
                    $seq = [System.BitConverter]::ToUInt32($Bytes, $seqOffset)
                }
            }
        }
        if ($use565) {
            $rgb = Convert-BlobToRgb -Bytes $Bytes -Offset $off -Width $w -Height $h -MaxVal 255 -Is565 $true
        } else {
            $rgb = Convert-BlobToRgb -Bytes $Bytes -Offset $off -Width $w -Height $h -MaxVal $hdr.MaxVal -Is565 $false
        }
        [void]$blocks.Add([pscustomobject]@{
            Width       = $w
            Height      = $h
            Rgb         = $rgb
            Origin      = $Origin
            Offset      = $idx
            HeaderLen   = ($off - $idx)
            PayloadLen  = $stride
            Rgb565      = $use565
            Seq         = $seq
            SeqOffset   = $seqOffset
        })
        $i = $off + $stride
    }
    return $blocks
}

function Write-Ppm {
    param([string]$Path, [byte[]]$Rgb, [int]$Width, [int]$Height)
    $header = [System.Text.Encoding]::ASCII.GetBytes("P6`n$Width $Height`n255`n")
    $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write)
    try {
        $fs.Write($header, 0, $header.Length)
        $fs.Write($Rgb, 0, $Rgb.Length)
    } finally {
        $fs.Dispose()
    }
}

function Convert-RgbToPng {
    param([byte[]]$Rgb, [int]$Width, [int]$Height, [string]$Path)
    $bmp = New-Object System.Drawing.Bitmap($Width, $Height, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $rect = New-Object System.Drawing.Rectangle(0, 0, $Width, $Height)
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::WriteOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    try {
        # Format24bppRgb is B,G,R in memory, the PPM raster is R,G,B: the swap
        # is done per pixel here, and the row is copied into the locked stride.
        $stride = [Math]::Abs($data.Stride)
        $rowBytes = $Width * 3
        $row = New-Object byte[] $stride
        for ($y = 0; $y -lt $Height; $y++) {
            $src = $y * $rowBytes
            for ($x = 0; $x -lt $Width; $x++) {
                $s = $src + $x * 3
                $d = $x * 3
                $row[$d] = $Rgb[$s + 2]
                $row[$d + 1] = $Rgb[$s + 1]
                $row[$d + 2] = $Rgb[$s]
            }
            $dst = [IntPtr]::Add($data.Scan0, $y * $stride)
            [System.Runtime.InteropServices.Marshal]::Copy($row, 0, $dst, $stride)
        }
    } finally {
        $bmp.UnlockBits($data)
    }
    try {
        $bmp.Save($Path, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $bmp.Dispose()
    }
}

# ---------------------------------------------------------------------------
# Dry run: print the exact invocations and stop before touching anything
# ---------------------------------------------------------------------------
$buildCommand = 'idf.py -B ' + $BuildDir + ' -DFLIPPER_BOARD=' + $Board + ' -DSDKCONFIG_DEFAULTS="' + $sdkconfigDefaults + '" build'
$qemuCommand = 'idf.py -B ' + $BuildDir + ' qemu'
if ($QemuExtraArgs) { $qemuCommand += ' --qemu-extra-args "' + $QemuExtraArgs + '"' }

# The replay script is compiled into the image (EMBED_FILES in
# components/input/CMakeLists.txt), from targets/<board>/qemu_input.txt. Editing
# tools/qemu_input.txt alone changes nothing until it is copied there and rebuilt.
$embeddedReplay = Join-Path $repoRoot ('targets\' + $Board + '\qemu_input.txt')

if ($DryRun) {
    Write-Host '--- build batch ---'
    Write-Host ('set IDF_TOOLS_PATH=' + $IdfToolsPath)
    Write-Host ('set IDF_PATH=' + $IdfPath)
    Write-Host ('set PATH=' + $idfEnvPythonDir + ';' + $idfPythonDir + ';%PATH%')
    Write-Host ('call "' + $exportBat + '"')
    Write-Host ('cd /d "' + $repoRoot + '"')
    Write-Host $buildCommand
    Write-Host '--- qemu batch ---'
    Write-Host ('call "' + $exportBat + '"')
    Write-Host ('cd /d "' + $repoRoot + '"')
    Write-Host $qemuCommand
    Write-Host ('kill every qemu-system-xtensa after ' + $RunSeconds + ' s of runtime')
    Write-Host ('watch: ' + ((Get-FrameWatchFiles | ForEach-Object { $_.FullName }) -join ', '))
    Write-Host ('png out: ' + $outDirAbs)
    Write-Host ('replay embedded in image: ' + $embeddedReplay)
    exit 0
}

# ---------------------------------------------------------------------------
# Preflight
# ---------------------------------------------------------------------------
foreach ($p in @($IdfPython, $exportBat)) {
    if (-not (Test-Path -LiteralPath $p)) { throw "missing prerequisite: $p" }
}

Add-Type -AssemblyName System.Drawing

if (-not (Test-Path -LiteralPath $buildDirAbs)) { New-Item -ItemType Directory -Path $buildDirAbs | Out-Null }

if (-not $NoQemu -and -not (Test-Path -LiteralPath (Join-Path $buildDirAbs 'project_description.json'))) {
    throw ('no configured build in ' + $buildDirAbs + ' - run without -NoBuild first (idf.py qemu depends on the "all" target).')
}

if (-not (Test-Path -LiteralPath $outDirAbs)) { New-Item -ItemType Directory -Path $outDirAbs | Out-Null }
if (-not (Test-Path -LiteralPath $tempDir)) { New-Item -ItemType Directory -Path $tempDir | Out-Null }
if (Test-Path -LiteralPath $ppmDirAbs) { Remove-Item -LiteralPath $ppmDirAbs -Recurse -Force }
New-Item -ItemType Directory -Path $ppmDirAbs | Out-Null

# Only our own generated frames are cleared; nothing else in docs/ is touched.
Get-ChildItem -LiteralPath $outDirAbs -Filter 'frame_*.png' -File -ErrorAction SilentlyContinue |
    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force }

Write-Step ('repo       ' + $repoRoot)
Write-Step ('build dir  ' + $buildDirAbs)
Write-Step ('png dir    ' + $outDirAbs)

# The image embeds targets/<board>/qemu_input.txt, not this file. Say so loudly
# when they differ, and offer an explicit copy.
if (Test-Path -LiteralPath $replayAbs) {
    $embeddedHash = $null
    $sourceHash = (Get-FileHash -LiteralPath $replayAbs -Algorithm SHA256).Hash
    if (Test-Path -LiteralPath $embeddedReplay) {
        $embeddedHash = (Get-FileHash -LiteralPath $embeddedReplay -Algorithm SHA256).Hash
    }
    if ($SyncReplay) {
        Copy-Item -LiteralPath $replayAbs -Destination $embeddedReplay -Force
        Write-Step ('replay synced -> ' + $embeddedReplay)
    } elseif ($embeddedHash -ne $sourceHash) {
        Write-Note ('WARNING: ' + $embeddedReplay + ' differs from ' + $replayAbs)
        Write-Note ('         the image replays the embedded one; re-run with -SyncReplay to copy yours over')
    } else {
        Write-Note ('replay matches the embedded script: ' + $embeddedReplay)
    }
}

# ---------------------------------------------------------------------------
# Stage 1 - build
# ---------------------------------------------------------------------------
$buildBat = Join-Path $tempDir 'build_qemu_variant.bat'
New-IdfBatchFile -Path $buildBat -Commands @($buildCommand)

if ($NoBuild) {
    Write-Step 'skipping build (-NoBuild)'
} else {
    Write-Step ('build: ' + $buildCommand)
    $swBuild = [System.Diagnostics.Stopwatch]::StartNew()
    & $env:ComSpec /c "`"$buildBat`"" 2>&1 | Tee-Object -FilePath $buildLog
    $buildExit = $LASTEXITCODE
    $swBuild.Stop()
    Write-Step ('build exit ' + $buildExit + ' in ' + [int]$swBuild.Elapsed.TotalSeconds + ' s')
    if ($buildExit -ne 0) {
        throw ('build failed (exit ' + $buildExit + '), log: ' + $buildLog)
    }
}

# ---------------------------------------------------------------------------
# Stage 2 - run QEMU and snapshot frames
# ---------------------------------------------------------------------------
$script:SnapSeq = 0
$script:LastSeen = @{}
$script:LastFrameRgb = $null
$script:SnapFrames = New-Object System.Collections.ArrayList
$script:SinkSlot = @{}

function Save-CapturedBlock {
    param($Block)
    if ($script:SnapSeq -ge $MaxFrames) { return $false }
    # collapse identical consecutive frames so the PNG set is an animation, not
    # forty copies of the idle screen
    if ($null -ne $script:LastFrameRgb -and $script:LastFrameRgb.Length -eq $Block.Rgb.Length) {
        if ([System.Linq.Enumerable]::SequenceEqual([byte[]]$script:LastFrameRgb, [byte[]]$Block.Rgb)) {
            return $false
        }
    }
    $script:SnapSeq++
    $ppmPath = Join-Path $ppmDirAbs ('frame_{0:D4}.ppm' -f $script:SnapSeq)
    Write-Ppm -Path $ppmPath -Rgb $Block.Rgb -Width $Block.Width -Height $Block.Height
    [void]$script:SnapFrames.Add([pscustomobject]@{
        Ppm    = $ppmPath
        Width  = $Block.Width
        Height = $Block.Height
        Origin = $Block.Origin
        Rgb565 = $Block.Rgb565
    })
    Write-Note ('frame ' + $script:SnapSeq + ' ' + $Block.Width + 'x' + $Block.Height + ' from ' + $Block.Origin + $(if ($Block.Rgb565) { ' [rgb565]' } else { '' }))
    $script:LastFrameRgb = $Block.Rgb
    return $true
}

function Read-BytesShared {
    param([string]$Path, [int]$MaxBytes = 67108864)
    try {
        # QEMU holds the flash image open for read+write: FileShare.Read alone
        # trips a sharing violation here, so open with ReadWrite sharing.
        $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        try {
            $len = $fs.Length
            if ($len -le 0 -or $len -gt $MaxBytes) { return $null }
            $buf = New-Object byte[] $len
            $read = 0
            while ($read -lt $len) {
                $n = $fs.Read($buf, $read, [int]($len - $read))
                if ($n -le 0) { break }
                $read += $n
            }
            if ($read -lt $len) { return $null }
            return $buf
        } finally {
            $fs.Dispose()
        }
    } catch {
        return $null
    }
}

function Read-RangeShared {
    param([string]$Path, [long]$Offset, [int]$Length)
    if ($Offset -lt 0 -or $Length -le 0) { return $null }
    try {
        $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        try {
            if ($fs.Length -lt ($Offset + $Length)) { return $null }
            $fs.Position = $Offset
            $buf = New-Object byte[] $Length
            $read = 0
            while ($read -lt $Length) {
                $n = $fs.Read($buf, $read, $Length - $read)
                if ($n -le 0) { return $null }
                $read += $n
            }
            return $buf
        } finally {
            $fs.Dispose()
        }
    } catch {
        return $null
    }
}

function Read-U32At {
    param([string]$Path, [int]$Offset)
    try {
        # QEMU keeps the flash image open for writing: share both ways or the
        # read fails with a sharing violation.
        $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        try {
            if ($fs.Length -lt ($Offset + 4)) { return $null }
            $fs.Position = $Offset
            $buf = New-Object byte[] 4
            $n = $fs.Read($buf, 0, 4)
            if ($n -lt 4) { return $null }
            return [System.BitConverter]::ToUInt32($buf, 0)
        } finally {
            $fs.Dispose()
        }
    } catch {
        return $null
    }
}

function Capture-FramesOnce {
    foreach ($file in (Get-FrameWatchFiles)) {
        if ($script:SnapSeq -ge $MaxFrames) { return }
        $key = [string]$file.Length + ':' + [string]$file.LastWriteTimeUtc.Ticks
        if ($script:LastSeen.ContainsKey($file.FullName) -and $script:LastSeen[$file.FullName] -eq $key) { continue }
        $script:LastSeen[$file.FullName] = $key
        if ($file.Length -le 12) { continue }

        # The flash image is 8 MB and changes on every commit. Once the frame
        # window is located, re-read only that slice and fall back to a full
        # scan the moment the slice stops parsing.
        $blocks = $null
        $sliceStart = 0
        $slot = $script:SinkSlot[$file.FullName]
        if ($null -ne $slot) {
            $slice = Read-RangeShared -Path $file.FullName -Offset $slot.Start -Length $slot.Total
            if ($null -ne $slice -and $slice.Length -ge 12) {
                if ([System.Text.Encoding]::ASCII.GetString($slice, 0, 4) -ceq 'QMPM') {
                    $blocks = @(Get-PpmBlocks -Bytes $slice -Origin $file.FullName)
                    $sliceStart = [int]$slot.Start
                }
            }
            if ($null -eq $blocks -or $blocks.Count -eq 0) { [void]$script:SinkSlot.Remove($file.FullName) }
        }
        if ($null -eq $blocks -or $blocks.Count -eq 0) {
            $bytes = Read-BytesShared -Path $file.FullName
            if ($null -eq $bytes) { continue }
            $blocks = @(Get-PpmBlocks -Bytes $bytes -Origin $file.FullName)
            $sliceStart = 0
        }

        foreach ($block in $blocks) {
            if ($script:SnapSeq -ge $MaxFrames) { return }
            $absSeqOffset = -1
            if ($block.SeqOffset -ge 0) { $absSeqOffset = $sliceStart + [int]$block.SeqOffset }
            if ($absSeqOffset -ge 0) {
                # the guest erases then rewrites the window, so a frame read
                # mid-write is garbage: the counter must not have moved
                $seqNow = Read-U32At -Path $file.FullName -Offset $absSeqOffset
                if ($null -ne $seqNow -and $seqNow -ne $block.Seq) { continue }
            }
            $saved = Save-CapturedBlock -Block $block
            if ($saved) {
                if ($absSeqOffset -ge 0) {
                    $script:SinkSlot[$file.FullName] = @{
                        Start = [long]($sliceStart + $block.Offset - 8)
                        Total = [int]($block.HeaderLen + $block.PayloadLen + 8)
                    }
                }
            }
        }
    }
}

if ($NoQemu) {
    Write-Step 'skipping qemu (-NoQemu), scanning existing artefacts once'
    Capture-FramesOnce
} else {
    $runBat = Join-Path $tempDir 'run_qemu.bat'
    New-IdfBatchFile -Path $runBat -Commands @($qemuCommand)

    Write-Step ('run: ' + $qemuCommand)
    Write-Step ('runtime window: ' + $RunSeconds + ' s after qemu-system-xtensa starts')

    if (Test-Path -LiteralPath $runLog) { Remove-Item -LiteralPath $runLog -Force }
    if (Test-Path -LiteralPath $runErrLog) { Remove-Item -LiteralPath $runErrLog -Force }

    $proc = Start-Process -FilePath $env:ComSpec -ArgumentList @('/c', "`"$runBat`"") -PassThru -NoNewWindow `
        -RedirectStandardOutput $runLog -RedirectStandardError $runErrLog

    $baseline = @()
    foreach ($p in (Get-Process -Name 'qemu-system-xtensa' -ErrorAction SilentlyContinue)) { $baseline += $p.Id }

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $qemuStart = $null
    $qemuPids = @()
    while ($true) {
        Start-Sleep -Milliseconds ([Math]::Max(50, $SampleMs))
        Capture-FramesOnce

        $running = @()
        foreach ($p in (Get-Process -Name 'qemu-system-xtensa' -ErrorAction SilentlyContinue)) {
            if ($baseline -notcontains $p.Id) { $running += $p.Id }
        }
        if ($running.Count -gt 0) {
            $qemuPids = $running
            if ($null -eq $qemuStart) {
                $qemuStart = $sw.Elapsed.TotalSeconds
                Write-Step ('QEMU up after ' + [int]$qemuStart + ' s of command time')
            }
        }
        if ($null -ne $qemuStart) {
            $elapsed = $sw.Elapsed.TotalSeconds - $qemuStart
            if ($elapsed -ge $RunSeconds) { Write-Step ('window closed at ' + [int]$elapsed + ' s'); break }
        } elseif ($sw.Elapsed.TotalSeconds -ge $BuildTimeoutSeconds) {
            Write-Step 'qemu never appeared, giving up on the window'
            break
        }
        $proc.Refresh()
        if ($proc.HasExited) {
            Write-Step ('qemu command exited on its own (code ' + $proc.ExitCode + ')')
            break
        }
    }

    # kill what we started, and only what we started
    foreach ($qid in $qemuPids) {
        $target = Get-Process -Id $qid -ErrorAction SilentlyContinue
        if ($target) { Stop-Process -Id $qid -Force -ErrorAction SilentlyContinue }
    }
    Start-Sleep -Milliseconds 500
    $proc.Refresh()
    if (-not $proc.HasExited) {
        & taskkill /PID $proc.Id /T /F 2>&1 | Out-Null
    }
    $proc.WaitForExit(5000) | Out-Null
    $sw.Stop()

    # one last pass: the sink may have flushed its final frame during teardown
    Capture-FramesOnce
}

# ---------------------------------------------------------------------------
# Stage 3 - PPM -> PNG
# ---------------------------------------------------------------------------
$ppms = @(Get-ChildItem -LiteralPath $ppmDirAbs -Filter 'frame_*.ppm' -File -ErrorAction SilentlyContinue | Sort-Object Name)
$written = New-Object System.Collections.ArrayList
$index = 0
foreach ($ppm in $ppms) {
    $bytes = [System.IO.File]::ReadAllBytes($ppm.FullName)
    $blocks = @(Get-PpmBlocks -Bytes $bytes -Origin $ppm.FullName)
    if ($blocks.Count -eq 0) { Write-Note ('no P6 payload in ' + $ppm.Name); continue }
    $frame = $blocks[0]
    $index++
    $pngPath = Join-Path $outDirAbs ('frame_{0:D4}.png' -f $index)
    Convert-RgbToPng -Rgb $frame.Rgb -Width $frame.Width -Height $frame.Height -Path $pngPath
    [void]$written.Add($pngPath)
    Write-Host ('[qemu] png ' + $pngPath + ' (' + $frame.Width + 'x' + $frame.Height + ')')
}

if ($written.Count -eq 0) {
    Write-Host '[qemu] no frames captured.' -ForegroundColor Yellow
    Write-Note ('watched: ' + ((Get-FrameWatchFiles | ForEach-Object { $_.FullName }) -join ', '))
    foreach ($log in @($runLog, $runErrLog)) {
        if (Test-Path -LiteralPath $log) {
            $tail = Get-Content -LiteralPath $log -Tail 40 -ErrorAction SilentlyContinue
            if ($tail) {
                Write-Host ('--- tail ' + $log + ' ---')
                $tail | ForEach-Object { Write-Host $_ }
            }
        }
    }
    exit 2
}

if (-not $KeepPpm) { Remove-Item -LiteralPath $ppmDirAbs -Recurse -Force }

Write-Step ('done, ' + $written.Count + ' png in ' + $outDirAbs)
