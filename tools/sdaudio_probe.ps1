# sdaudio_probe.ps1 - decisive test that bypasses Windows default device entirely.
# SDL_AUDIODRIVER=disk makes SDL dump the audio QEMU feeds it into sdlaudio.raw.
# If that raw file has signal, HDA DMA -> QEMU audio layer is proven good, and the
# "no sound" is 100% a Windows output-routing issue. If silent, the fault is in
# the QEMU audio layer / HDA handoff.
$ErrorActionPreference = "SilentlyContinue"
$q    = "D:\Program Files\qemu\qemu-system-x86_64.exe"
$img  = "E:\NexOS\NexOS\build\os_v2.img"
$data = "E:\NexOS\NexOS\build\data_vol.raw"
$wk   = "E:\NexOS\NexOS\build"
$raw  = "$wk\sdlaudio.raw"
$log  = "$wk\sdaudio_serial.log"
$ser  = 1270
$mon  = 1271

Get-Process qemu-system-x86_64 -EA SilentlyContinue | Stop-Process -Force
Remove-Item $raw -Force -EA SilentlyContinue
Set-Content -Path $log -Value ("===== sdl disk probe {0} =====" -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss"))

$qargs = @(
  "-drive", "format=raw,file=$img",
  "-drive", "format=raw,file=$data,if=ide,index=2",
  "-audiodev", "driver=sdl,id=snd0",
  "-device", "intel-hda",
  "-device", "hda-duplex,audiodev=snd0",
  "-m", "512", "-accel", "tcg", "-display", "none",
  "-monitor", "tcp:127.0.0.1:$mon,server,nowait",
  "-serial", "tcp:127.0.0.1:$ser,server,nowait",
  "-no-reboot"
)
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $q
$psi.Arguments = ($qargs -join " ")
$psi.WorkingDirectory = $wk
$psi.UseShellExecute = $false
$psi.EnvironmentVariables["SDL_AUDIODRIVER"] = "disk"
$p = [System.Diagnostics.Process]::Start($psi)
Write-Host "QEMU launched with SDL_AUDIODRIVER=disk pid=$($p.Id)"

$client=$null
for($i=0;$i -lt 40;$i++){ try{$client=New-Object System.Net.Sockets.TcpClient("127.0.0.1",$ser);if($client.Connected){break}}catch{Start-Sleep -Seconds 1} }
if(-not $client -or -not $client.Connected){Write-Host "SERIAL FAIL";exit 1}
$stream=$client.GetStream(); $bytes=New-Object byte[] 65536; $seen=""
$deadline=(Get-Date).AddSeconds(120)
while((Get-Date) -lt $deadline){
  if($stream.DataAvailable){$n=$stream.Read($bytes,0,$bytes.Length);if($n -gt 0){$s=[Text.Encoding]::UTF8.GetString($bytes,0,$n);$seen+=$s;Add-Content $log $s.TrimEnd()}}
  if($seen -match "DESKTOP_SHELL_UP"){break}
  Start-Sleep -Milliseconds 100
}
if($seen -notmatch "DESKTOP_SHELL_UP"){Write-Host "SHELL TIMEOUT";exit 1}
Write-Host "SHELL UP"
$sw=New-Object System.IO.StreamWriter($stream);$sw.AutoFlush=$true
$sw.WriteLine("pkgs launch nexos.app.player")
Write-Host "PLAYER LAUNCHED - recording for 15s"
Start-Sleep -Seconds 15
while($stream.DataAvailable){$n=$stream.Read($bytes,0,$bytes.Length);if($n -gt 0){$s=[Text.Encoding]::UTF8.GetString($bytes,0,$n);$seen+=$s;Add-Content $log $s.TrimEnd()}}
"audio_chunks=" + ([regex]::Matches($seen,"play frames=")).Count
try{$m=New-Object System.Net.Sockets.TcpClient("127.0.0.1",$mon);$ms=$m.GetStream();$mw=New-Object System.IO.StreamWriter($ms);$mw.AutoFlush=$true;$mw.WriteLine("quit");Start-Sleep -Milliseconds 500;$m.Close()}catch{}
Get-Process qemu-system-x86_64 -EA SilentlyContinue | Stop-Process -Force
Start-Sleep -Seconds 1
if(Test-Path $raw){ Write-Host "RAW_SIZE=$((Get-Item $raw).Length)" } else { Write-Host "NO_RAW"; Get-ChildItem $wk -Filter "*audio*.raw" | Select-Object Name,Length }
