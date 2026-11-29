# =====================================================================
#  tools/async_build.ps1 -- host-side front end for tools/async_build.sh
# ---------------------------------------------------------------------
#  The VM writes build/async_build.{status,log,summary} into the SHARED
#  FOLDER, so progress queries do not need an SSH round trip at all (each
#  vm-run.bat call costs ~30 s on this host).  Only `start` and `stop`
#  actually talk to the Linux VM.
#
#  Usage (PowerShell 7 / 5.1, from anywhere):
#     pwsh -File E:\NexOS\NexOS\tools\async_build.ps1 start
#     pwsh -File E:\NexOS\NexOS\tools\async_build.ps1 status    # instant
#     pwsh -File E:\NexOS\NexOS\tools\async_build.ps1 log        # instant
#     pwsh -File E:\NexOS\NexOS\tools\async_build.ps1 wait       # block
#     pwsh -File E:\NexOS\NexOS\tools\async_build.ps1 follow     # tail -f
#     pwsh -File E:\NexOS\NexOS\tools\async_build.ps1 stop
#
#     # pass extra make arguments through to the VM:
#     pwsh -File tools\async_build.ps1 start NEX_DEMO_ONLY=0 build/os_v2.img
#     pwsh -File tools\async_build.ps1 start csharp-all
#     pwsh -File tools\async_build.ps1 start -Jobs 1   # lower VM I/O pressure
# =====================================================================
param(
    [ValidateSet('start', 'status', 'log', 'wait', 'stop', 'follow')]
    [string]$Action = 'status',
    [int]$TimeoutSec = 1800,
    [int]$Jobs = 2,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$MakeArgs
)

$ErrorActionPreference = 'Continue'
$root       = Split-Path -Parent $PSScriptRoot
$build      = Join-Path $root 'build'
$statusFile = Join-Path $build 'async_build.status'
$logFile    = Join-Path $build 'async_build.log'
$summary    = Join-Path $build 'async_build.summary'
$flag       = Join-Path $build '.building'
$heartbeat  = Join-Path $build 'async_build.heartbeat'
$image      = Join-Path $build 'os_v2.img'
$vmrun      = Join-Path $env:windir 'vm-run.bat'

# The worker rewrites this file every 5 s; a read can land on the brief
# moment where it is truncated/empty.  Never treat that as a dead worker --
# parsing "0" once made wait clear .building while the build was still
# writing os_v2.img.  Return $null for any unreadable/implausible value.
function Get-HeartbeatAge {
    if (-not (Test-Path $heartbeat)) { return $null }
    $raw = Get-Content $heartbeat -Raw -ErrorAction SilentlyContinue
    if (-not $raw) { return $null }
    $ts = [long]0
    if (-not [long]::TryParse($raw.Trim(), [ref]$ts)) { return $null }
    if ($ts -lt 1700000000) { return $null }
    return ([DateTimeOffset]::UtcNow.ToUnixTimeSeconds() - $ts)
}

function Show-AsyncStatus {
    '---- async build status ----'
    if (Test-Path $statusFile) { Get-Content $statusFile }
    else { 'IDLE (no build recorded yet)' }

    if (Test-Path $flag) {
        $pidText = ''
        $pidFile = Join-Path $build 'async_build.pid'
        if (Test-Path $pidFile) { $pidText = "  pid=$((Get-Content $pidFile -Raw).Trim())" }
        $age = Get-HeartbeatAge
        if ($null -ne $age -and $age -gt 90) {
            "state  : STALE (heartbeat stopped ${age}s ago -- VM may have crashed); build/.building kept for safety"
        }
        else {
            "state  : RUNNING$pidText   build/.building present"
            if ($null -ne $age) { "heart  : ${age}s since last tick" }
        }
        if (Test-Path $logFile) {
            $n = (Get-Content $logFile | Measure-Object -Line).Lines
            "log    : $n lines, $((Get-Item $logFile).Length) bytes"
        }
    }
    else { 'state  : settled (build/.building cleared)' }

    if (Test-Path $image) {
        $i = Get-Item $image
        "image  : $($i.Length) bytes, modified $($i.LastWriteTime)"
    }

    if (Test-Path $summary) {
        '---- summary ----'
        Get-Content $summary
    }
    elseif (Test-Path $logFile) {
        '---- log tail ----'
        Get-Content $logFile -Tail 12
    }
}

function Invoke-RemoteAction([string]$remote) {
    if (-not (Test-Path $vmrun)) { throw "vm-run.bat not found: $vmrun" }
    & $vmrun $remote
    if ($LASTEXITCODE -ne 0) { throw "vm-run failed rc=$LASTEXITCODE ($remote)" }
}

switch ($Action) {
    'start' {
        $remote = "NEX_JOBS=$Jobs bash tools/async_build.sh start"
        if ($MakeArgs -and $MakeArgs.Count -gt 0) {
            $remote += ' ' + ($MakeArgs -join ' ')
        }
        # The VM-side script already prints its full status; avoid a duplicate.
        Invoke-RemoteAction $remote
    }
    'stop' {
        Invoke-RemoteAction 'bash tools/async_build.sh stop'
        Show-AsyncStatus
    }
    'status' { Show-AsyncStatus }
    'log' {
        if (-not (Test-Path $logFile)) { '[async] no log yet' }
        else { Get-Content $logFile -Tail 60 }
    }
    'follow' {
        if (-not (Test-Path $logFile)) { '[async] no log yet' }
        else { Get-Content $logFile -Wait -Tail 20 }
    }
    'wait' {
        $t0 = Get-Date
        while (Test-Path $flag) {
            # A dead VM never runs the bash EXIT trap, so .building would
            # linger forever.  The heartbeat detects that -- but do NOT
            # clear the flag here: that would let vbox_sync convert a
            # half-written os_v2.img.  `start` clears a genuinely stale
            # flag after verifying the old worker's pid is gone.
            $age = Get-HeartbeatAge
            if ($null -ne $age -and $age -gt 90) {
                Write-Host "[async] worker heartbeat stopped ${age}s ago; VM likely crashed. build/.building kept for safety."
                Show-AsyncStatus
                exit 70
            }
            if (((Get-Date) - $t0).TotalSeconds -ge $TimeoutSec) {
                Write-Host "[async] timed out after ${TimeoutSec}s; build still running."
                Show-AsyncStatus
                exit 124
            }
            Start-Sleep -Seconds 2
        }
        Show-AsyncStatus
        $line = ''
        if (Test-Path $statusFile) { $line = (Get-Content $statusFile -TotalCount 1) }
        if ($line -match '\brc=(\d+)') { exit [int]$Matches[1] }
        exit 0
    }
}
