# 12-24: is Logan drawn with bare legs WITHOUT lazy readback too? Build (lazy = opt-in again), then N gameplay
# boots without any switch, seven screenshots each (ab_after_lazyshots.ps1; its off-files do nothing here), then
# M boots with C:\Dev\kyty_lazyreadback_on from the start (-On M).
param([string]$Name = 'base', [int]$Boots = 3, [int]$On = 0, [switch]$NoBuild)
$tools = 'C:\Dev\kyty_tools'
if (-not $NoBuild) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
function Boot([string]$tag, [string[]]$env) {
    "== $(Get-Date -Format HH:mm) $tag"
    & "$tools\run_lazyshots.ps1" -Name $tag -NoBuild -Env $env | Select-Object -First 2
    $dir = "C:\Dev\KytyPS5\_diag_screens\series_$tag"
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'lazyshot_*.png' | Move-Item -Destination $dir -Force
    (Get-ChildItem $dir).Name -join ' '
}
for ($i = 1; $i -le $Boots; $i++) { Boot "${Name}$i" @() }
for ($i = 1; $i -le $On; $i++) { Boot "${Name}on$i" @('KYTY_LAZY_READBACK=1') }
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
