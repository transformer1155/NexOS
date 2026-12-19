# record_cable_win.ps1 - decisive test: run NexOS mp3 player with QEMU dsound
# backend (follows Windows default device = VB-Cable Input), capture the
# CABLE Output loopback with ffmpeg, then analyze the WAV for non-silence.
$ErrorActionPreference = "SilentlyContinue"
$q    = "D:\Program Files\qemu\qemu-system-x86_64.exe"
$ff   = "D:\Users\transform1155\AppData\Local\Programs\Python\Python311\Scripts\ffmpeg.exe"
$img  = "E:\NexOS\NexOS\build\os_v2.img"
$data = "E:\NexOS\NexOS\build\data_vol.raw"
$wav  = "E:\NexOS\NexOS\build\cable_capture.wav"
$log  = "E:\NexOS\NexOS\build\cable_serial.log"
$ser  = 1260
$mon  = 1261

# clean slate
Get-Process qemu-system-x86_64 -EA SilentlyContinue | Stop-Process -Force
Remove-Item $wav -Force -EA SilentlyContinue
Set-Content -Path $log -Value ("===== cable capture {0} =====" -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss"))

$qargs = @(
  "-drive", "format=raw,file=$img",
  "-drive", "format=raw,file=$data,if=ide,index=2",
  "-audiodev", "driver=dsound,id=snd0",
  "-device", "intel-hda",
  "-device", "hda-duplex,audiodev=snd0",
  "-m", "512", "-accel", "tcg", "-display", "none",
  "-monitor", "tcp:127.0.0.1:$mon,server,nowait",
  "-serial", "tcp:127.0.0.1:$ser,server,nowait",
  "-no-reboot"
)
Start-Process -FilePath $q -ArgumentList $qargs -WindowStyle Hidden
Write-Host "QEMU launched (headless, dsound follows default device)"

# connect serial, wait for shell
$client = $null
for ($i=0; $i -lt 40; $i++) {
    try { $client = New-Object System.Net.Sockets.TcpClient("127.0.0.1", $ser); if($client.Connected){break} } catch { Start-Sleep -Seconds 1 }
}
if (-not $client -or -not $client.Connected) { Write-Host "SERIAL FAIL"; exit 1 }
$stream = $client.GetStream()
$bytes = New-Object byte[] 65536
$seen = ""
$deadline = (Get-Date).AddSeconds(120)
while ((Get-Date) -lt $deadline) {
    if ($stream.DataAvailable) {
        $n = $stream.Read($bytes,0,$bytes.Length)
        if($n -gt 0){ $s=[Text.Encoding]::UTF8.GetString($bytes,0,$n); $seen+=$s; Add-Content $log $s.TrimEnd() }
    }
    if ($seen -match "DESKTOP_SHELL_UP") { break }
    Start-Sleep -Milliseconds 100
}
if ($seen -notmatch "DESKTOP_SHELL_UP") { Write-Host "SHELL TIMEOUT"; exit 1 }
Write-Host "SHELL UP"

# start ffmpeg recording CABLE Output in background (8 seconds)
# device name contains spaces -> must be passed as ONE quoted argument
$capDev = '"audio=CABLE Output (VB-Audio Virtual Cable)"'
$ffargs = @("-y","-f","dshow","-i",$capDev,"-t","9","-acodec","pcm_s16le","-ar","44100","-ac","2",$wav)
$ffproc = Start-Process -FilePath $ff -ArgumentList $ffargs -WindowStyle Hidden -PassThru -RedirectStandardError "E:\NexOS\NexOS\build\cable_ff.err" -RedirectStandardOutput "E:\NexOS\NexOS\build\cable_ff.out"
Write-Host "ffmpeg recording started pid=$($ffproc.Id)"

# launch player via serial
$sw = New-Object System.IO.StreamWriter($stream); $sw.AutoFlush=$true
$sw.WriteLine("pkgs launch nexos.app.player")
Write-Host "PLAYER LAUNCHED"

# wait for recording to finish
$ffproc.WaitForExit(15000) | Out-Null
Write-Host "ffmpeg exited=$($ffproc.HasExited)"

# drain serial
Start-Sleep -Seconds 1
while($stream.DataAvailable){ $n=$stream.Read($bytes,0,$bytes.Length); if($n -gt 0){$s=[Text.Encoding]::UTF8.GetString($bytes,0,$n);$seen+=$s;Add-Content $log $s.TrimEnd()} }
Write-Host "=== serial evidence ==="
($seen -split "`n" | Where-Object { $_ -match "clip|play frames|PCM probe|K64-AUDIO" } | Select-Object -First 6) | ForEach-Object { Write-Host $_.Trim() }

# close qemu gracefully
try { $m=New-Object System.Net.Sockets.TcpClient("127.0.0.1",$mon); $ms=$m.GetStream(); $mw=New-Object System.IO.StreamWriter($ms);$mw.AutoFlush=$true; $mw.WriteLine("quit"); Start-Sleep -Milliseconds 500; $m.Close() } catch {}
Get-Process qemu-system-x86_64 -EA SilentlyContinue | Stop-Process -Force

# analyze wav
if (-not (Test-Path $wav)) { Write-Host "NO_WAV"; exit 1 }
$len = (Get-Item $wav).Length
Write-Host "WAV_SIZE=$len"
$fs=[IO.File]::OpenRead($wav); $br=New-Object IO.BinaryReader($fs)
$hdr=[Text.Encoding]::ASCII.GetString($br.ReadBytes(4))
Write-Host "RIFF=$hdr"
$br.Close(); $fs.Close()
