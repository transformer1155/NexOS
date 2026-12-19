# probe_audio_win.ps1 - DECISIVE audio probe: record QEMU's hda-duplex output
# to a WAV via the 'wav' audiodev backend, then we analyse the samples in Python.
# If the WAV is non-silent, the guest is feeding real PCM and the problem is
# purely the Windows dsound->speaker route.  If silent, the guest is at fault.
$ErrorActionPreference = "SilentlyContinue"
$q    = "D:\Program Files\qemu\qemu-system-x86_64.exe"
$img  = "E:\NexOS\NexOS\build\os_v2.img"
$data = "E:\NexOS\NexOS\build\data_vol.raw"
$wav  = "E:\NexOS\NexOS\build\audio_probe.wav"
$log  = "E:\NexOS\NexOS\build\audio_probe.log"
$ser_port = 1236
$mon_port = 1237

Remove-Item $wav -Force -EA SilentlyContinue
Set-Content -Path $log -Value ("===== audio probe {0} =====" -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss"))

$qargs = @(
  "-drive", "format=raw,file=$img",
  "-drive", "format=raw,file=$data,if=ide,index=2",
  "-audiodev", "driver=wav,id=snd0,path=$wav,frequency=44100",
  "-device", "intel-hda",
  "-device", "hda-output,audiodev=snd0",
  "-m", "512",
  "-accel", "tcg",
  "-vga", "std",
  "-display", "none",
  "-monitor", "tcp:127.0.0.1:$mon_port,server,nowait",
  "-serial", "tcp:127.0.0.1:$ser_port,server,nowait",
  "-no-reboot"
)
Start-Process -FilePath $q -ArgumentList $qargs -WindowStyle Hidden
Write-Host "QEMU probe launched (wav backend -> $wav)"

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
    return ($script:SEEN -match $pattern)
}

if (-not (Read-Until "DESKTOP_SHELL_UP" 150)) { Write-Host "DESKTOP timeout"; exit 1 }
$sw.WriteLine("pkgs launch nexos.app.player")
Write-Host ">> pkgs launch nexos.app.player"
if (-not (Read-Until "\[K64-AUDIO\] play frames=" 90)) { Write-Host "no audio feed"; exit 1 }
Write-Host "audio feeding; recording 12s of WAV..."
Start-Sleep -Seconds 12

# flush/close QEMU via monitor 'quit' so the WAV header is finalised
try {
    $m = New-Object System.Net.Sockets.TcpClient("127.0.0.1", $mon_port)
    $ms = $m.GetStream(); $mw = New-Object System.IO.StreamWriter($ms); $mw.AutoFlush = $true
    $mw.WriteLine("quit"); Start-Sleep -Seconds 2; $m.Close()
} catch {}
Start-Sleep -Seconds 2
if (Test-Path $wav) { Write-Host ("WAV size = {0} bytes" -f (Get-Item $wav).Length) }
else { Write-Host "WAV NOT CREATED" }
exit 0
