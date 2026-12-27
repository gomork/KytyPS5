# Sampling profiles of the GPU thread split by guest queue (30 s each).
& C:\Dev\kyty_tools\profile_queue.ps1 -Only ProcessGraphicsQueue -Seconds 30 -Out C:\Dev\kyty_tools\profile_gq_graphics.txt
& C:\Dev\kyty_tools\profile_queue.ps1 -Only ProcessComputeQueue -Seconds 20 -Out C:\Dev\kyty_tools\profile_gq_compute.txt
