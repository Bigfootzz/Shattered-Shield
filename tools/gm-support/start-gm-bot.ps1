# Shattered Shield GM bot host (Ed's PC, outbound only).
# Starts bot + SSH reverse tunnel to VPS, restarts either on failure.
# Guardrails: named dir only, no automatic variables, no deletes.
$ErrorActionPreference = "Continue"
$botDir = "C:\Users\owner\ss-gm-bot"
if (-not (Test-Path $botDir)) { throw "bot dir missing: $botDir" }
Set-Location $botDir
Get-Content "$botDir\gm.env" | ForEach-Object {
    if ($_ -match '^\s*([^#=]+)=(.*)$') {
        [Environment]::SetEnvironmentVariable($matches[1].Trim(), $matches[2].Trim(), "Process")
    }
}
$pythonExe = "$botDir\python\python.exe"
if (-not (Test-Path $pythonExe)) { $pythonExe = "python" }
while ($true) {
    $tunnel = Start-Process ssh -ArgumentList @(
        "-N", "-o", "BatchMode=yes", "-o", "ServerAliveInterval=30",
        "-o", "ExitOnForwardFailure=yes",
        "-i", "$botDir\id_ed25519",
        "-R", "17171:127.0.0.1:17171", "root@135.126.196.208"
    ) -PassThru -WindowStyle Hidden
    & $pythonExe "$botDir\gm_bot.py" *>> "$botDir\gm-bot.log"
    if (-not $tunnel.HasExited) { Stop-Process -Id $tunnel.Id -Force }
    Start-Sleep -Seconds 10
}
