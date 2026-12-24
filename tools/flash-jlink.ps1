param(
    [switch]$NoBuild,
    [string]$HexPath = "",
    [string]$Device = "STM32F407ZE",
    [int]$SpeedKhz = 1000,
    [string]$JLinkPath = "",
    [int]$TimeoutSeconds = 60
)

$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not $HexPath) {
    $HexPath = Join-Path $repoRoot "firmware\mdk\Objects\lock.hex"
}

if (-not $NoBuild) {
    & pwsh -NoProfile -File (Join-Path $PSScriptRoot "build-keil.ps1")
    if ($LASTEXITCODE -ne 0) {
        exit $LASTEXITCODE
    }
}

if (-not (Test-Path $HexPath)) {
    throw "Hex file not found: $HexPath. Run tools/build-keil.ps1 first."
}

if (-not $JLinkPath) {
    $candidates = @(@(
        $env:JLINK_EXE,
        "D:\Keil_STM32\ARM\Segger\JLink.exe",
        "C:\Program Files\SEGGER\JLink\JLink.exe",
        "C:\Program Files (x86)\SEGGER\JLink\JLink.exe"
    ) | Where-Object { $_ -and (Test-Path $_) })
    if ($candidates.Count -eq 0) {
        throw "JLink.exe not found. Pass -JLinkPath or set JLINK_EXE."
    }
    $JLinkPath = $candidates[0]
}

# J-Link Commander V4.96d (bundled with MDK 5.14) cannot reliably open
# non-ASCII paths, so copy the hex to an ASCII-only temp directory first.
$tempDir = Join-Path $env:TEMP ("opencode\jlink-flash-" + $PID)
New-Item -ItemType Directory -Force -Path $tempDir | Out-Null
$tempHex = Join-Path $tempDir "lock.hex"
Copy-Item -LiteralPath $HexPath -Destination $tempHex -Force

$scriptFile = Join-Path $tempDir "flash.jlink"
$stdoutFile = Join-Path $tempDir "jlink.out.txt"
$stderrFile = Join-Path $tempDir "jlink.err.txt"
$script = @"
device $Device
si 1
speed $SpeedKhz
r
h
loadfile "$tempHex"
r
g
q
"@
Set-Content -LiteralPath $scriptFile -Value $script -Encoding ASCII

$proc = Start-Process -FilePath $JLinkPath `
    -ArgumentList "-CommanderScript `"$scriptFile`"" `
    -WorkingDirectory (Split-Path -Parent $JLinkPath) `
    -RedirectStandardOutput $stdoutFile `
    -RedirectStandardError $stderrFile `
    -PassThru -NoNewWindow
if (-not $proc.WaitForExit($TimeoutSeconds * 1000)) {
    try { $proc.Kill() } catch {}
    throw "J-Link flash timed out after $TimeoutSeconds seconds."
}

$output = @()
if (Test-Path $stdoutFile) { $output += Get-Content -LiteralPath $stdoutFile -Encoding UTF8 }
if (Test-Path $stderrFile) {
    $errText = Get-Content -LiteralPath $stderrFile -Encoding UTF8
    if ($errText) { $output += $errText }
}
$text = ($output -join "`n")
Write-Host $text

# J-Link Commander V4.96d returns exit code 1 even after a successful
# script, so success is judged from its output. "Flash contents already
# match" replaces "Programming Done" when the same image is re-flashed.
$ok = ($text -match "Found Cortex-M4") -and
      ($text -match "(?m)^O\.K\.\s*$") -and
      ($text -match "Script processing completed") -and
      ($text -notmatch "(?im)^\s*(error|failed|fatal)\b") -and
      ($text -notmatch "(?i)(programming|verify) failed")
if (-not $ok) {
    Write-Error "J-Link flash failed: expected output markers not found (exit code $($proc.ExitCode))."
    exit 1
}

Remove-Item -LiteralPath $tempDir -Recurse -Force -ErrorAction SilentlyContinue
Write-Host "J-Link flash OK: $HexPath"
exit 0
