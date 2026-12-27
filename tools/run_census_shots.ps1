# 12-24: do Logan's bare legs go away when the material census is WAITED for (file C:\Dev\kyty_splitnowait_off
# from the start)? N gameplay boots of the installed build, seven screenshots each, one contact sheet per boot.
param([string]$Name = 'cw', [int]$Boots = 3)
$tools = 'C:\Dev\kyty_tools'
for ($i = 1; $i -le $Boots; $i++) {
    $tag = "${Name}$i"
    "== $(Get-Date -Format HH:mm) $tag"
    & "$tools\run_lazyshots.ps1" -Name $tag -NoBuild -Files 'kyty_splitnowait_off' | Select-Object -First 2
    $dir = "C:\Dev\KytyPS5\_diag_screens\series_$tag"
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'lazyshot_*.png' | Move-Item -Destination $dir -Force
    & "$tools\make_sheet.ps1" -Dir $dir -Out "$dir\sheet_$tag.png"
    Copy-Item "$tools\bench_log_lazyshots_full.txt" "$tools\bench_log_${tag}_shots_full.txt" -Force
    (Select-String -Path "$tools\bench_log_${tag}_shots_full.txt" -Pattern 'split census' | Select-Object -Last 1).Line | ForEach-Object { $_.Substring(0, [Math]::Min(260, $_.Length)) }
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
