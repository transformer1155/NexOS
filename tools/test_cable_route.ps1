# test_cable_route.ps1 - decouple test: does Windows system audio actually route
# to VB-Cable?  Generate a 440Hz tone, play it with .NET SoundPlayer, record
# CABLE Output with ffmpeg, then analyze.  This is independent of QEMU.
$ErrorActionPreference = "SilentlyContinue"
$ff   = "D:\Users\transform1155\AppData\Local\Programs\Python\Python311\Scripts\ffmpeg.exe"
$tone = "E:\NexOS\NexOS\build\tone440.wav"
$cap  = "E:\NexOS\NexOS\build\cable_route.wav"

# --- generate 3s 440Hz S16LE 44.1k mono WAV ---
$rate=44100; $dur=3; $n=$rate*$dur
$ms = New-Object IO.MemoryStream
$bw = New-Object IO.BinaryWriter($ms)
$ascii=[Text.Encoding]::ASCII
$bw.Write($ascii.GetBytes("RIFF")); $bw.Write([int](36+$n*2)); $bw.Write($ascii.GetBytes("WAVE"))
$bw.Write($ascii.GetBytes("fmt ")); $bw.Write([int]16); $bw.Write([int16]1); $bw.Write([int16]1)
$bw.Write([int]$rate); $bw.Write([int]($rate*2)); $bw.Write([int16]2); $bw.Write([int16]16)
$bw.Write($ascii.GetBytes("data")); $bw.Write([int]($n*2))
for($i=0;$i -lt $n;$i++){ $v=[int16]([Math]::Sin(2*[Math]::PI*440*$i/$rate)*12000); $bw.Write($v) }
$bw.Flush(); [IO.File]::WriteAllBytes($tone,$ms.ToArray()); $bw.Close(); $ms.Close()
Write-Host "TONE generated $((Get-Item $tone).Length) bytes"

# --- start recording CABLE Output for 6s ---
Remove-Item $cap -Force -EA SilentlyContinue
$capDev = '"audio=CABLE Output (VB-Audio Virtual Cable)"'
$ffargs = @("-y","-f","dshow","-i",$capDev,"-t","6","-acodec","pcm_s16le","-ar","44100","-ac","1",$cap)
$ffp = Start-Process -FilePath $ff -ArgumentList $ffargs -WindowStyle Hidden -PassThru -RedirectStandardError "E:\NexOS\NexOS\build\cable_route_ff.err"
Write-Host "recording started"
Start-Sleep -Milliseconds 500

# --- play the tone via .NET SoundPlayer (system default render device) ---
Add-Type -AssemblyName System.Windows.Forms
$player = New-Object System.Media.SoundPlayer($tone)
$player.PlaySync()
Write-Host "tone played"

$ffp.WaitForExit(12000) | Out-Null
if(Test-Path $cap){
  Write-Host "CAP_SIZE=$((Get-Item $cap).Length)"
} else {
  Write-Host "NO_CAPTURE"
  Get-Content "E:\NexOS\NexOS\build\cable_route_ff.err" -EA SilentlyContinue | Select-Object -Last 5
}
