<#
  qemu_run.ps1 — launch build_qemu on the Espressif QEMU esp32s3 machine with a
  flash image and an eFuse image the emulator can actually boot.

  Two things `idf.py qemu` cannot give the firmware:

  1. Console.  The board defaults put the console on USB-Serial-JTAG; QEMU does
     not model that block, so every firmware print is lost.  sdkconfig.qemu
     routes the console to UART0 (see there); this script captures UART0.

  2. eFuse ADC calibration.  IDF's own default eFuse blob (tools/idf_py_actions/
     qemu_ext.py) leaves BLK_VERSION_MAJOR of BLOCK2 at 0 = "no calib".  With it
     IDF's esp_adc constructor takes the ADC self-calibration path and parks in
     read_cal_channel() waiting for a SAR "done" bit, which QEMU never raises
     (the machine has no SENS model).  Byte 0x40 bit 0 of the eFuse image is
     BLK_VERSION_MAJOR; setting it to 1 ("ADC calib V1") makes the firmware use
     the eFuse calibration values instead and boot straight through.

  The offset was found empirically with tools/qemu_efuse_scan.ps1: setting the
  word at 0x40 moved the bootloader's "efuse block revision" from v0.0 to v3.0
  while "chip revision" stayed v0.3.

  Usage:
    powershell -File tools\qemu_run.ps1                 # interactive, Ctrl-C ends
    powershell -File tools\qemu_run.ps1 -Seconds 20      # run 20 s, dump UART log
#>
param(
    [string]$BuildDir = 'build_qemu',
    [int]$Seconds = 0,
    [string]$Tag = 'qemu_run',
    [switch]$NoEfuseFix,
    [string]$Extra = ''
)

$ErrorActionPreference = 'Stop'
$qemu = 'D:\Espressif\tools\qemu-xtensa\esp_develop_9.0.0_20240606\qemu\bin\qemu-system-xtensa.exe'
$python = 'D:\Espressif\python_env\idf5.4_py3.11_env\Scripts\python.exe'

$buildAbs = (Resolve-Path $BuildDir).Path
$flash = Join-Path $buildAbs 'qemu_flash.bin'
$efuse = Join-Path $buildAbs 'qemu_efuse.bin'
$argsJson = Get-Content (Join-Path $buildAbs 'flasher_args.json') -Raw | ConvertFrom-Json

# 8 MB image, as the Cardputer-ADV's ESP32-S3FN8 and CONFIG_ESPTOOLPY_FLASHSIZE_8MB.
$image = New-Object byte[] (8MB)
for ($i = 0; $i -lt $image.Length; $i++) { $image[$i] = 0xFF }
$flashFiles = $argsJson.flash_files.PSObject.Properties
foreach ($p in $flashFiles) {
    $offset = [Convert]::ToInt64($p.Name, 16)
    $path = Join-Path $buildAbs $p.Value
    $data = [System.IO.File]::ReadAllBytes($path)
    [Array]::Copy($data, 0, $image, $offset, $data.Length)
    Write-Host ("[flash] 0x{0:x6} {1} ({2} B)" -f $offset, $p.Value, $data.Length)
}
[System.IO.File]::WriteAllBytes($flash, $image)

# eFuse: IDF's default for esp32s3, plus BLK_VERSION_MAJOR = 1 when asked.
& $python (Join-Path $PSScriptRoot 'qemu_efuse_gen.py') $efuse | Out-Null
if (-not $NoEfuseFix) {
    $e = [System.IO.File]::ReadAllBytes($efuse)
    $e[0x40] = $e[0x40] -bor 0x01   # BLK_VERSION_MAJOR of BLOCK2 -> "ADC calib V1"
    [System.IO.File]::WriteAllBytes($efuse, $e)
    Write-Host '[efuse] BLK_VERSION_MAJOR=1 (eFuse ADC calib, no SAR self-cal under QEMU)'
}

$serialLog = Join-Path (Get-Location) "qemu_probe\$Tag.serial.txt"
New-Item -ItemType Directory -Force -Path (Split-Path $serialLog) | Out-Null

$qemuArgs = @(
    '-M', 'esp32s3',
    '-drive', "file=$flash,if=mtd,format=raw",
    '-drive', "file=$efuse,if=none,format=raw,id=efuse",
    '-global', 'driver=nvram.esp32c3.efuse,property=drive,value=efuse',
    '-global', 'driver=timer.esp32s3.timg,property=wdt_disable,value=true',
    '-display', 'none'
)
if ($Extra) { $qemuArgs += $Extra.Split(' ') }

if ($Seconds -gt 0) {
    $qemuArgs += @('-serial', "file:$serialLog", '-monitor', 'none')
    $p = Start-Process -FilePath $qemu -ArgumentList $qemuArgs -NoNewWindow -PassThru
    Start-Sleep -Seconds $Seconds
    if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
    Get-Process -Name qemu-system-xtensa -ErrorAction SilentlyContinue | Stop-Process -Force
    if (Test-Path $serialLog) { Get-Content $serialLog -Raw }
} else {
    $qemuArgs += @('-serial', 'mon:stdio')
    Write-Host ('qemu ' + ($qemuArgs -join ' '))
    & $qemu $qemuArgs
}
