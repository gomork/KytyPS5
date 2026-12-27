# Compute lane on the compute-only queue. The start-up switch kyty_asyncqueue_on must exist BEFORE the boot (the
# caller creates it). Here: routing on (kyty_asyncqueue_route) for 25 s with a screenshot, then off/on rounds;
# -Overlap also turns the dependency rules on (kyty_queue2_overlap) for the whole run. Ends with all off.
param([int]$Rounds = 2, [int]$Seconds = 22, [switch]$Overlap)
$r = 'C:\Dev\kyty_asyncqueue_route'
$o = 'C:\Dev\kyty_queue2_overlap'
$m = 'C:\Dev\kyty_tools\ab_marks_async.txt'
if ($Overlap) { New-Item -ItemType File -Path $o -Force | Out-Null }
New-Item -ItemType File -Path $r -Force | Out-Null
Start-Sleep 25
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "async_on" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $r -Rounds $Rounds -Seconds $Seconds -Out $m
Remove-Item $r -ErrorAction SilentlyContinue
Remove-Item $o -ErrorAction SilentlyContinue
Remove-Item C:\Dev\kyty_asyncqueue_on -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_async.txt -Force
