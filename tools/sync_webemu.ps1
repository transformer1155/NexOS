# Sync the NexOS build image to the webemu folder at logon.
# Copies build/os_v2.img -> E:\NexOS\webemu\os_v2.img only when they differ,
# so a QEMU boot marker write doesn't cause a pointless copy churn (the marker
# changes the file every run; the copy is cheap either way, but skipping keeps
# the log clean).  Result is appended to build\sync_webemu.log.
$ErrorActionPreference = "SilentlyContinue"
$src = "E:\NexOS\NexOS\build\os_v2.img"
$dst = "E:\NexOS\webemu\os_v2.img"
$log = "E:\NexOS\NexOS\build\sync_webemu.log"

if (-not (Test-Path $src)) { exit 0 }
if (-not (Test-Path "E:\NexOS\webemu")) { New-Item -ItemType Directory -Path "E:\NexOS\webemu" | Out-Null }

$changed = $true
if (Test-Path $dst) {
    $h1 = (Get-FileHash $src -Algorithm SHA256).Hash
    $h2 = (Get-FileHash $dst -Algorithm SHA256).Hash
    $changed = ($h1 -ne $h2)
}

if ($changed) {
    Copy-Item $src $dst -Force
    $h = (Get-FileHash $dst -Algorithm SHA256).Hash.Substring(0, 16)
    Add-Content -Path $log -Value ("{0}  synced  sha256={1}..." -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss"), $h)
}
exit 0
