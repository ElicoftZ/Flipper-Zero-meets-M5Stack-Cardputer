<#
  qemu_probe.ps1 — launch the Espressif QEMU esp32s3 machine headless for a
  fixed wall-clock budget, capture the UART and (optionally) QEMU's own
  -d guest_errors/int trace, then kill the process.

  Used for boot-failure forensics: -serial file: is used instead of stdio so
  nothing is lost when the process is killed, and Stop-Process is always run so
  the flash image is never left locked.
#>
param(
    [Parameter(Mandatory = $true)][string]$Flash,
    [string]$Efuse = 'build_qemu\qemu_efuse.bin',
    [int]$Seconds = 8,
    [string]$Tag = 'probe',
    [string]$Extra = '',
    [string]$DebugItems = '',
    [string]$StrapMode = '',
    [switch]$NoEfuse,
    [switch]$NoWdtDisable
)

$ErrorActionPreference = 'Stop'

$qemu = 'D:\Espressif\tools\qemu-xtensa\esp_develop_9.0.0_20240606\qemu\bin\qemu-system-xtensa.exe'
if (-not (Test-Path $qemu)) { throw "qemu not found: $qemu" }

$outDir = Join-Path (Get-Location) 'qemu_probe'
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$serialLog = Join-Path $outDir "$Tag.serial.txt"
$stdoutLog = Join-Path $outDir "$Tag.stdout.txt"
$stderrLog = Join-Path $outDir "$Tag.stderr.txt"
foreach ($f in @($serialLog, $stdoutLog, $stderrLog)) { if (Test-Path $f) { Remove-Item $f -Force } }

$args = @(
    '-M', 'esp32s3'
)
if ($Flash) {
    $args += @('-drive', "file=$Flash,if=mtd,format=raw")
}
if (-not $NoEfuse) {
    $args += @(
        '-drive', "file=$Efuse,if=none,format=raw,id=efuse",
        '-global', 'driver=nvram.esp32c3.efuse,property=drive,value=efuse'
    )
}
if (-not $NoWdtDisable) {
    $args += @('-global', 'driver=timer.esp32s3.timg,property=wdt_disable,value=true')
}
if ($StrapMode) {
    # IDF's qemu_ext.py uses strap_mode 0x07 only for download mode (--boot);
    # a normal SPI-flash boot must not pass it, it selects UART0_BOOT.
    $args += @('-global', "driver=esp32s3.gpio,property=strap_mode,value=$StrapMode")
}
$args += @('-display', 'none')
$args += @('-serial', "file:$serialLog")
$args += @('-monitor', 'none')
if ($DebugItems) {
    $guestLog = Join-Path $outDir "$Tag.qemu-d.log"
    if (Test-Path $guestLog) { Remove-Item $guestLog -Force }
    $args += @('-d', $DebugItems, '-D', $guestLog)
}
if ($Extra) {
    $args += $Extra.Split(' ')
}

Write-Host ("QEMU: " + $qemu + " " + ($args -join ' '))

$p = Start-Process -FilePath $qemu -ArgumentList $args -NoNewWindow -PassThru `
    -RedirectStandardOutput $stdoutLog -RedirectStandardError $stderrLog
Start-Sleep -Seconds $Seconds
if (-not $p.HasExited) {
    Stop-Process -Id $p.Id -Force
    Write-Host "killed pid $($p.Id) after ${Seconds}s"
} else {
    Write-Host "qemu exited on its own after $($p.ExitCode) code"
}
Start-Sleep -Milliseconds 300
# catch any stray instance that outlived the parent
Get-Process -Name qemu-system-xtensa -ErrorAction SilentlyContinue | Stop-Process -Force

Write-Host '--- serial ---'
if (Test-Path $serialLog) { Get-Content $serialLog -Raw } else { Write-Host '(no serial file)' }
Write-Host '--- stderr ---'
if (Test-Path $stderrLog) { Get-Content $stderrLog -Raw } else { Write-Host '(no stderr)' }
