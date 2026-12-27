# Runs bench_exe.ps1 for the named binaries in C:\Dev\kyty_tools\exe in the given order (repeat names for ABBA).
param([string[]]$Names, [switch]$Game, [int]$Settle = 60, [int]$Seconds = 90, [string]$Out = 'C:\Dev\kyty_tools\bench_results.txt')
foreach ($name in $Names) {
    $line = & 'C:\Dev\kyty_tools\bench_exe.ps1' -Exe "C:\Dev\kyty_tools\exe\$name.exe" -Tag $name -Game:$Game -Settle $Settle -Seconds $Seconds
    "$(Get-Date -Format HH:mm:ss) $line" | Tee-Object -FilePath $Out -Append
}
