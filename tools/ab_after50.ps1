# Profile of the graphics queue's work in gameplay (wall samples of the GPU thread, only samples inside
# ProcessGraphicsQueue), 40 s. For bench_exe.ps1 -After; the per-function focus profiles follow from -Focus.
& C:\Dev\kyty_tools\profile_queue.ps1 -Only ProcessGraphicsQueue -Seconds 40 -Out C:\Dev\kyty_tools\profile_draws_graphics.txt
& C:\Dev\kyty_tools\profile_queue.ps1 -Only DrawAuto -Seconds 40 -Out C:\Dev\kyty_tools\profile_draws_drawauto.txt
