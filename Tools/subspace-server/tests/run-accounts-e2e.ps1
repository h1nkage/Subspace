# Runs accounts_e2e.py against a server file on 127.0.0.1 with a new data folder under -Work.
# Windows PowerShell 5.1. Nothing here contacts a live server: the test starts its own process.
#
#   .\run-accounts-e2e.ps1 -Work C:\some\scratch\folder
#   .\run-accounts-e2e.ps1 -Work ... -OldServer C:\path\to\old\subspace-server.py -Quick
#
# -Server     the subspace-server.py to test; default: the one next to this tests folder.
# -OldServer  a copy of the server from before accounts (old-app comparison, migration, going back).
# -Work       where the run's data folders, logs and results.txt go (a run-<time> folder is made in it).
# -Only       scenario names, comma separated (status, guest, register-rules, name-taken, sign-in,
#             sign-out-sessions, password-change, sign-in-limits, queue, friends, block, search,
#             social-limits, live-presence, live-invite, live-limits, live-slow, rooms, old-app,
#             migration, token-expiry, leaks).
# -Quick      leaves out live-slow (the 60 s and 20 s waits).
param(
    [string]$Server = '',
    [string]$OldServer = '',
    [Parameter(Mandatory = $true)][string]$Work,
    [string]$Only = '',
    [switch]$Quick
)
$ErrorActionPreference = 'Stop'
# The script's own folder (not read in the param block: it is empty there on some hosts).
$here = $PSScriptRoot
if (-not $here) { $here = Split-Path -Parent $MyInvocation.MyCommand.Path }
if (-not $Server) { $Server = Join-Path (Split-Path -Parent $here) 'subspace-server.py' }
$test = Join-Path $here 'accounts_e2e.py'
if (-not (Test-Path -LiteralPath $Server)) { throw "No server file: $Server" }
if (-not (Test-Path -LiteralPath $test)) { throw "No test file: $test" }
if ($OldServer -and -not (Test-Path -LiteralPath $OldServer)) { throw "No old server file: $OldServer" }
New-Item -ItemType Directory -Force -Path $Work | Out-Null

$python = (Get-Command python -ErrorAction Stop).Source
Write-Output ("server     " + $Server + "  SHA-1 " + (Get-FileHash -LiteralPath $Server -Algorithm SHA1).Hash)
if ($OldServer) {
    Write-Output ("old server " + $OldServer + "  SHA-1 " + (Get-FileHash -LiteralPath $OldServer -Algorithm SHA1).Hash)
}
Write-Output ("test       " + $test + "  SHA-1 " + (Get-FileHash -LiteralPath $test -Algorithm SHA1).Hash)

$arguments = @('-B', $test, '--server', $Server, '--work', $Work)
if ($OldServer) { $arguments += @('--old-server', $OldServer) }
if ($Only) { $arguments += @('--only', $Only) }
if ($Quick) { $arguments += '--quick' }

$env:PYTHONIOENCODING = 'utf-8'
$out = Join-Path $Work 'last-run.txt'
& $python @arguments | Tee-Object -FilePath $out
$code = $LASTEXITCODE
Write-Output "exit code $code; the whole output is in $out"
exit $code
