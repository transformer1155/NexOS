# play_audio_win.ps1 - boot NexOS with audio, launch the player on SONG.MP3,
# verify the codec is being fed, then LEAVE THE QEMU WINDOW OPEN for the user
# to listen.  (qemu_win.ps1 sends monitor 'quit' and closes the VM at the end;
# this script deliberately does NOT.)
$ErrorActionPreference = "SilentlyContinue"
$q    = "D:\Program Files\qemu\qemu-system-x86_64.exe"
$img  = "E:\NexOS\NexOS\build\os_v2.img"
$data = "E:\NexOS\NexOS\build\data_vol.raw"
$log  = "E:\NexOS\NexOS\build\audio_listen.log"
$ser_port = 1240
$mon_port = 1241

Set-Content -Path $log -Value ("===== audio listen {0} =====" -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss"))

$qargs = @(
  "-drive", "format=raw,file=$img",
  "-drive", "format=raw,file=$data,if=ide,index=2",
  "-audiodev", "driver=sdl,id=snd0",
  "-device", "intel-hda",
  "-device", "hda-duplex,audiodev=snd0",
  "-m", "512",
  "-accel", "tcg",
  "-vga", "std",
  "-display", "gtk",
  "-monitor", "tcp:127.0.0.1:$mon_port,server,nowait",
  "-serial", "tcp:127.0.0.1:$ser_port,server,nowait",
  "-no-reboot"
)
Start-Process -FilePath $q -ArgumentList $qargs -WindowStyle Normal
Write-Host "QEMU launched (TCG + SDL(WASAPI) + hda-duplex, window stays open)"

$client = $null
for ($i=0; $i -lt 40; $i++) {
    try {
        $client = New-Object System.Net.Sockets.TcpClient("127.0.0.1", $ser_port)
        if ($client.Connected) { Write-Host "SERIAL connected"; break }
    } catch { Start-Sleep -Seconds 1 }
}
if (-not $client -or -not $client.Connected) { Write-Host "SERIAL FAIL"; exit 1 }

$stream = $client.GetStream()
$sw = New-Object System.IO.StreamWriter($stream); $sw.AutoFlush = $true

# Accumulate EVERYTHING ever read.  A single Read() can swallow several lines
# at once (e.g. PLAYER_READY and the following "[PLAYER] clip" line arrive in
# the same chunk), so matching only the current buffer produces false
# timeouts.  Check the accumulated history instead.
$script:SEEN = ""
function Read-Until([string]$pattern, [int]$seconds) {
    $deadline = (Get-Date).AddSeconds($seconds)
    $bytes = New-Object byte[] 65536
    while ((Get-Date) -lt $deadline) {
        if ($stream.DataAvailable) {
            $n = $stream.Read($bytes, 0, $bytes.Length)
            if ($n -gt 0) {
                $s = [System.Text.Encoding]::UTF8.GetString($bytes, 0, $n)
                $script:SEEN += $s
                Add-Content -Path $log -Value $s.TrimEnd()
                if ($script:SEEN -match $pattern) { return $true }
            }
        } else { Start-Sleep -Milliseconds 100 }
    }
    # last chance: the line may already have been consumed by an earlier Read
    return ($script:SEEN -match $pattern)
}

function Send-Cmd([string]$cmd) {
    $sw.WriteLine($cmd)
    Write-Host ">> $cmd"
}

# 1) wait for the desktop to be up
if (-not (Read-Until "DESKTOP_SHELL_UP" 150)) { Write-Host "DESKTOP timeout"; exit 1 }
Write-Host "desktop up"

# 2) launch the player; it auto-scans and opens SONG.MP3 (auto-play)
Send-Cmd "pkgs launch nexos.app.player"
if (-not (Read-Until "PLAYER_READY" 60)) { Write-Host "PLAYER_READY timeout"; exit 1 }
Write-Host "player window up"

# 3) wait for the clip + several fed chunks (proof the codec is being fed)
if (-not (Read-Until "\[PLAYER\] clip " 40)) { Write-Host "clip timeout"; exit 1 }
if (-not (Read-Until "\[K64-AUDIO\] play frames=" 60)) { Write-Host "no audio chunks"; exit 1 }
Write-Host "AUDIO FEEDING - leave this window open and listen"

Add-Content -Path $log -Value "===== LISTENING (QEMU left running) ====="
# script exits; the QEMU process keeps running (Start-Process, independent)
exit 0
