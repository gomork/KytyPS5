# 12-25: gameplay check of the partly-mapped heap textures fix: build (unless -NoBuild), one gameplay boot with seven
# screenshots (run_lazyshots.ps1), the series moved to _diag_screens\series_<Name>\ with a contact sheet.
param([string]$Name = 'fixp1', [switch]$NoBuild, [string[]]$Env = @('KYTY_DIAG_HEAP_PARTIAL=1'))
$tools = 'C:\Dev\kyty_tools'
if ($NoBuild) { & "$tools\run_lazyshots.ps1" -Name $Name -NoBuild -Env $Env } else { & "$tools\run_lazyshots.ps1" -Name $Name -Env $Env }
$dir = "C:\Dev\KytyPS5\_diag_screens\series_$Name"
New-Item -ItemType Directory -Path $dir -Force | Out-Null
Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'lazyshot_*.png' | Move-Item -Destination $dir -Force
& "$tools\make_sheet2.ps1" -Dir $dir -Filter 'lazyshot_*.png' -Out "$dir\sheet_$Name.png" -Scale 0.6 -Cols 4
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_full.txt" -Force
(Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern '\[heapnull\] \d' | Select-Object -Last 2).Line
"heappartial lines: $((Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern '\[heappartial\]').Count); fatal/device lost: $((Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern 'ErrorDeviceLost|Fatal').Count)"
