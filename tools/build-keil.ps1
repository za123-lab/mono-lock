param(
    [switch]$Rebuild,
    [string]$Target = "Lock_F407ZE",
    [string]$Uv4Path = "",
    [int]$TimeoutSeconds = 120,
    # 仅测试构建使用的附加宏（逗号分隔），如 M0_STAGE_PF9_PROBE；构建结束恢复 lock.uvprojx 原文。
    [string]$ExtraDefines = ""
)

$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$projectDir = Join-Path $repoRoot "firmware\mdk"
$projectFile = Join-Path $projectDir "lock.uvprojx"

if (-not $Uv4Path) {
    $candidates = @(@(
        $env:KEIL_UV4,
        "D:\Keil_STM32\UV4\UV4.exe",
        "C:\Keil_v5\UV4\UV4.exe"
    ) | Where-Object { $_ -and (Test-Path $_) })
    if ($candidates.Count -eq 0) {
        throw "UV4.exe not found. Pass -Uv4Path or set KEIL_UV4."
    }
    $Uv4Path = $candidates[0]
}

if (-not (Test-Path $projectFile)) {
    throw "Project not found: $projectFile"
}

$outDir = Join-Path $projectDir "Objects"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$logFile = Join-Path $outDir "build.log"
Remove-Item $logFile -ErrorAction SilentlyContinue

$mode = if ($Rebuild) { "-r" } else { "-b" }
$arguments = "$mode `"$projectFile`" -t `"$Target`" -j0 -o `"$logFile`""

$projectBackup = $null
if ($ExtraDefines) {
    # 整机 LOCK_INTEG 构建需统一启用各业务模块的实现宏，避免模块源文件静默未编入（QA23 教训，docs/27 §8）。
    # 说明：03 lock_pin_policy.c 用 LOCK_INTEG 即可；02 lock_access.c 另需 LOCK_ACCESS_INTEG。
    if (($ExtraDefines.Split(',')) -contains 'LOCK_INTEG') {
        $ExtraDefines = "$ExtraDefines,LOCK_ACCESS_INTEG,LOCK_PIN_POLICY_INTEG"
        Write-Host "LOCK_INTEG 构建追加业务模块宏: $ExtraDefines"
    }
    $projectBackup = [System.IO.File]::ReadAllText($projectFile)
    $defineTag = '<Define>STM32F40_41xxx,STM32F407xx,HSE_VALUE=8000000,USE_HAL_DRIVER</Define>'
    if (-not $projectBackup.Contains($defineTag)) {
        throw "Cannot inject -ExtraDefines: expected Define tag not found in $projectFile"
    }
    $patched = $projectBackup.Replace($defineTag, $defineTag.Replace('</Define>', ",$ExtraDefines</Define>"))
    [System.IO.File]::WriteAllText($projectFile, $patched, (New-Object System.Text.UTF8Encoding($false)))
}

try {
    $proc = Start-Process -FilePath $Uv4Path -ArgumentList $arguments -PassThru
    if (-not $proc.WaitForExit($TimeoutSeconds * 1000)) {
        try { $proc.Kill() } catch {}
        throw "UV4 timed out after $TimeoutSeconds seconds."
    }
    $exitCode = $proc.ExitCode
} finally {
    if ($null -ne $projectBackup) {
        [System.IO.File]::WriteAllText($projectFile, $projectBackup, (New-Object System.Text.UTF8Encoding($false)))
    }
}

if (Test-Path $logFile) {
    Get-Content -LiteralPath $logFile -Encoding UTF8 | ForEach-Object { Write-Host $_ }
} else {
    Write-Warning "UV4 did not produce $logFile"
}

$axf = Join-Path $outDir "lock.axf"
$hex = Join-Path $outDir "lock.hex"
if ($exitCode -ge 2) {
    Write-Error "Keil build failed with UV4 exit code $exitCode."
    exit $exitCode
}
if (-not (Test-Path $axf) -or -not (Test-Path $hex)) {
    Write-Error "Build reported success but lock.axf / lock.hex is missing."
    exit 1
}
if ($exitCode -eq 1) {
    Write-Warning "Build succeeded with warnings (UV4 exit code 1)."
} else {
    Write-Host "Keil build OK: $axf"
    Write-Host "Keil build OK: $hex"
}
exit 0
