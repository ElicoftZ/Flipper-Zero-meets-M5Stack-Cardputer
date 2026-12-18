# Compile each NFC translation unit this change touches with the exact command
# line CMake recorded for the Cardputer ADV firmware build.
#
# Reads build_cardputer_adv/compile_commands.json, rewrites "-o <obj> -c <file>"
# into "-fsyntax-only <file>" (the compiler, defines, include order and flags are
# byte-identical to the firmware build), and reports per-file status.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$cc = Join-Path $root 'build_cardputer_adv\compile_commands.json'
if (-not (Test-Path $cc)) { Write-Error "missing $cc"; exit 2 }

function Split-CommandLine([string]$s) {
    $out = New-Object System.Collections.Generic.List[string]
    $cur = ''
    $inq = $false
    foreach ($ch in $s.ToCharArray()) {
        if ($ch -eq '"') { $inq = -not $inq; continue }
        if (($ch -eq ' ' -or $ch -eq "`t") -and -not $inq) {
            if ($cur -ne '') { $out.Add($cur); $cur = '' }
            continue
        }
        $cur += $ch
    }
    if ($cur -ne '') { $out.Add($cur) }
    return $out
}

$files = @(
    'components/nfc/nfc.c',
    'components/nfc/nfc_poller.c',
    'components/nfc/protocols/iso14443_3a/iso14443_3a_poller.c',
    'components/nfc/protocols/iso14443_3a/iso14443_3a_poller_i.c',
    'components/nfc/helpers/iso14443_crc.c'
)

$db = Get-Content $cc -Raw | ConvertFrom-Json
$failed = 0
foreach ($rel in $files) {
    $abs = (Join-Path $root $rel).Replace('\', '/')
    $entry = $db | Where-Object { $_.file.Replace('\', '/') -ieq $abs } | Select-Object -First 1
    if (-not $entry) { Write-Output ("MISSING FROM DB: " + $rel); $failed++; continue }

    $trimmed = [regex]::Replace($entry.command, '\s+-o\s+(\S+)\s+-c\s+.*$', '')
    $argv = Split-CommandLine $trimmed
    $exe = $argv[0]
    $rest = @($argv[1..($argv.Count - 1)]) + @('-fsyntax-only', $entry.file)

    Write-Output ("=== " + $rel)
    $out = & $exe @rest 2>&1
    $rc = $LASTEXITCODE
    if ($out) { $out | ForEach-Object { Write-Output ("    " + $_) } }
    if ($rc -ne 0) { Write-Output ("    FAILED (exit " + $rc + ")"); $failed++ }
    else { Write-Output "    ok" }
}

Write-Output ("`n" + ($(if ($failed) { "FAILED" } else { "ALL COMPILED" }) + ": " + $failed + " failure(s)"))
exit $(if ($failed) { 1 } else { 0 })
