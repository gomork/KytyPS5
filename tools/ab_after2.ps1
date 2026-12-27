# Same-session A/B of the two buffer-binding switches, one after the other (marks per switch).
& C:\Dev\kyty_tools\ab_toggle.ps1 -File C:\Dev\kyty_bindmemo_off -Rounds 2 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_memo.txt
& C:\Dev\kyty_tools\ab_toggle.ps1 -File C:\Dev\kyty_trackgaps_off -Rounds 2 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_gaps.txt
