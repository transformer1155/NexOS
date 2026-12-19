# wavcap_audio_win.ps1 - DECISIVE probe.  Boot with the EXACT same audio config
# the user runs (hda-duplex + dsound), then use the QEMU monitor's `wavcapture`
# to record what the QEMU AUDIO SUBSYSTEM actually receives from the guest HDA
# device (before it reaches dsound/speakers).
#   - non-silent WAV  => guest pushes real PCM; fault is host dsound->speaker
#   - silent WAV      => guest HDA never streamed data to QEMU audio; guest fault
$ErrorActionPreference = "SilentlyContinue"
Get-Process qemu-system-x86_64 -EA SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 2
$q    = "D:\Program Files\qemu\qemu-system-x86_64.exe"
$img  = "E:\NexOS\NexOS\build\os_v2.img"
$data = "E:\NexOS\NexOS\build\data_vol.raw"
$wav  = "E:\NexOS\NexOS\build\wavcap.wav"
$log  = "E:\NexOS\NexOS\build\wavcap_serial.log"
$ser_port = 1238
$mon_port = 1239
Remove-Item $wav -Force -EA SilentlyContinue
Set-Content -Path $log -Value ("===== wavcap probe {0} =====" -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss"))

$qargs = @(
  "-drive", "format=raw,file=$img",
  "-drive", "format=raw,file=$data,if=ide,index=2",
  "-audiodev", "driver=dsound,id=snd0",
  "-device", "intel-hda",
  "-device", "hda-duplex,audiodev=snd0",
  "-m", "512",
  "-accel", "tcg",
  "-vga", "std", "-display", "none",
  "-monitor", "tcp:127.0.0.1:$mon_port,server,nowait",
  "-serial", "tcp:127.0.0.1:$ser_port,server,nowait",
  "-no-reboot"
)
Start-Process -FilePath $q -ArgumentList $qargs -WindowStyle Hidden
Write-Host "QEMU launched (hda-duplex + dsound, wavcapture armed)"

# monitor connection helper
function Mon-Send([string]$cmd) {
    $m = New-Object System.Net.Sockets.TcpClient("127.0.0.1", $mon_port)
    $ms = $m.GetStream(); $mw = New-Object System.IO.StreamWriter($ms); $mw.AutoFlush = $true
    $mw.WriteLine($cmd); Start-Sleep -Milliseconds 400
    $m.Close()
}

$c = $null
for ($i=0; $i -lt 40; $i++) {
    try { $c = New-Object System.Net.Sockets.TcpClient("127.0.0.1", $ser_port); if ($c.Connected){ break } } catch { Start-Sleep -Seconds 1 }
}
if (-not $c -or -not $c.Connected){ Write-Host "SERIAL FAIL"; exit 1 }
$s = $c.GetStream(); $w = New-Object System.IO.StreamWriter($s); $w.AutoFlush = $true
$bytes = New-Object byte[] 65536
$script:SEEN = ""
function Read-Until([string]$pattern, [int]$seconds) {
    $deadline = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $deadline) {
        if ($s.DataAvailable) {
            $n = $s.Read($bytes,0,$bytes.Length)
            if ($n -gt 0) {
                $t = [Text.Encoding]::UTF8.GetString($bytes,0,$n)
                $script:SEEN += $t
                Add-Content -Path $log -Value $t.TrimEnd()
                if ($script:SEEN -match $pattern){ return $true }
            }
        } else { Start-Sleep -Milliseconds 100 }
    }
    return ($script:SEEN -match $pattern)
}

if (-not (Read-Until "DESKTOP_SHELL_UP" 150)){ Write-Host "DESKTOP timeout"; exit 1 }
Write-Host "desktop up"

# start wavcapture on the first input (index 0)
Mon-Send "wavcapture $($wav -replace '\\','/') 44100 16 2"
Write-Host "wavcapture started"

$w.WriteLine("pkgs launch nexos.app.player")
Write-Host ">> pkgs launch nexos.app.player"
if (-not (Read-Until "play frames=" 90)){ Write-Host "no audio feed"; exit 1 }
Write-Host "audio feeding; capturing 15s..."
Start-Sleep -Seconds 15
Mon-Send "stopcapture 0"
Start-Sleep -Seconds 2
Mon-Send "quit"
Start-Sleep -Seconds 2
Get-Process qemu-system-x86_64 -EA SilentlyContinue | Stop-Process -Force
if (Test-Path $wav){ Write-Host ("WAV_SIZE={0}" -f (Get-Item $wav).Length) } else { Write-Host "NO_WAV" }
exit 0
