<#
  qemu_efuse_scan.ps1 - find which bytes of the QEMU eFuse image carry the
  BLK_VERSION / chip revision fields.

  QEMU's nvram.esp32c3.efuse device takes a raw eFuse image. Its layout is not
  documented, so locate fields empirically: set a window of bytes to 0xFF, boot
  for a moment, and watch the bootloader's "chip revision" / "efuse block
  revision" lines move. The window that changes them holds the revision fields;
  BLK_VERSION_MAJOR (BLK2 bit 128) then follows from the block base.

  Usage: -Start 0 -Stride 8 -Width 8 -Label win
#>
param(
    [string]$Flash = 'qemu_probe\flash_ok.bin',
    [string]$Efuse = 'qemu_probe\efuse_idf_default.bin',
    [int]$Start = 0,
    [int]$Width = 8,
    [int]$Count = 32,
    [int]$Stride = 8,
    [int]$Milliseconds = 1100,
    [string]$Tag = 'efusescan'
)

$ErrorActionPreference = 'Stop'
$qemu = 'D:\Espressif\tools\qemu-xtensa\esp_develop_9.0.0_20240606\qemu\bin\qemu-system-xtensa.exe'
$outDir = Join-Path (Get-Location) 'qemu_probe'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$base = [System.IO.File]::ReadAllBytes((Resolve-Path $Efuse))
$serialLog = Join-Path $outDir "$Tag.serial.txt"
$patchPath = Join-Path $outDir "$Tag.efuse.bin"

for ($i = 0; $i -lt $Count; $i++) {
    $off = $Start + $i * $Stride
    if ($off -ge $base.Length) { break }

    $img = [byte[]]$base.Clone()
    for ($b = $off; $b -lt [Math]::Min($off + $Width, $img.Length); $b++) { $img[$b] = 0xFF }
    [System.IO.File]::WriteAllBytes($patchPath, $img)

    if (Test-Path $serialLog) { Remove-Item $serialLog -Force }
    $args = @(
        '-M', 'esp32s3',
        '-drive', "file=$Flash,if=mtd,format=raw",
        '-drive', "file=$patchPath,if=none,format=raw,id=efuse",
        '-global', 'driver=nvram.esp32c3.efuse,property=drive,value=efuse',
        '-global', 'driver=timer.esp32s3.timg,property=wdt_disable,value=true',
        '-display', 'none', '-serial', "file:$serialLog", '-monitor', 'none'
    )
    $p = Start-Process -FilePath $qemu -ArgumentList $args -NoNewWindow -PassThru
    Start-Sleep -Milliseconds $Milliseconds
    if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
    Start-Sleep -Milliseconds 80

    $log = if (Test-Path $serialLog) { Get-Content $serialLog -Raw } else { '' }
    $chip = ([regex]::Match($log, 'chip revision: (v\d+\.\d+)')).Groups[1].Value
    $blk = ([regex]::Match($log, 'efuse block revision: (v\d+\.\d+)')).Groups[1].Value
    $note = if ($log -match 'assert failed') { 'ASSERT' } elseif ($log -match 'o_code calibration fail') { 'ocode' } else { '' }
    Write-Host ("0x{0:x3} (+{1}) chip={2,-6} blk={3,-6} {4}" -f $off, $Width, $chip, $blk, $note)
}
