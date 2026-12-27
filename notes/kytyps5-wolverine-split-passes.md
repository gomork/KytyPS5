---
name: kytyps5-wolverine-split-passes
description: "KytyPS5 Wolverine (AMD): ruled-out log + fps work; per-object chain wait-free (opt-in, sound) as of 2026-12-24, frame now GPU-bound; local HEAD 3b7f8239, fork at fd42ec33"
metadata:
  node_type: memory
  type: project
  originSessionId: 63446a5f-7ab6-451c-bb00-7c6fd48f87bd
  modified: 2026-12-27T01:30:51.627Z
---

STATE 2026-12-27 EVENING - EVERYTHING PUSHED, MOVE TO LINUX
  The user said: "push everything we have.. i am going to reinstall linux". Done:
  - fork gomork/KytyPS5, branch wolverine-amd-fixes = 4e0de0c8 = the former local HEAD. Nothing is unpushed.
    Every "N commits not pushed" line further down is history.
  - fork branch wolverine-notes-and-tools (no shared history, the user chose to push it to the public fork):
    notes/ (these memory files), tools/ (the scripts of C:/Dev/kyty_tools + sources of gpuclock, sampler,
    spvval), tools/patches/ (all patch records, plus the diff of the throw-away branch
    exp-bound-and-drop-2026-12-23 against 7ab1a0cf), untracked-sources/ExecLiveness.cpp/.h.
  - NOT saved (large, can be made again): built exes, logs, traces, GPU profiler captures, _diag_screens,
    the pipeline cache. The game dump and the firmware files are the user's to carry over.
  On Linux: every C:/Dev path, switch file path and PowerShell script named below is Windows-only and has to
  be re-made; the fps figures were measured on the AMD Windows driver and do not carry over.

Repo C:\Dev\KytyPS5, branch wolverine-amd-fixes, pushed to fork gomork/KytyPS5 up to ccd6e119 (2026-12-18).
READ FIRST: docs/table-calls-design.md (our split-pass design + its "Open" list) and [[check-prior-work-before-proposing]].

*** CORRECTION 2026-12-24 (read before trusting the 12-23 entries below): every no-wait run of 12-23 and early
    12-24 (stage 2, stage 3, "bound and drop", window6-21, wenv1/2) hung the GPU on ONE BUG: a walker load whose
    value goes to a flat slot AND into a descriptor had no flat slots registered, so no GPU fill was issued and the
    shader formed its V# from the walker's stale value. Fixed in 3b7f8239. The verdicts written on those runs
    ("unsound", "poisons the cache", "does not converge", "do NOT retry learned ranges") are VOID as evidence;
    what stays true: megabyte bounds marked whole are costly, and W1 (cancel-based speculation) is ruled out.
    STATE: chain wait-free, sound, opt-in, measured (thread -10%, fps +1.5%): the frame is GPU-bound now. Search
    "nwab2 = THE MEASUREMENT" and "WHAT WOULD TURN THIS INTO FPS" below.

*** STEP BACK 2026-12-27 (user: "take a step back and look at everything. Also how you would do the port from
    the ground up. Maybe some ideas rise from this"). Whole log re-read (three digests + key entries).
    PICTURE (gameplay, lanes default, 12-14.5 fps): ~7300 operations per frame (~2300 draws, ~1750-2000 small
    compute dispatches, 3 material dispatches), REAL renderer work ~72 ms/frame (no hot spot, ~10 us per
    operation), GPU ~32-40 ms/frame (433 ms/s busy in ww1g). 30 fps = 33 ms: renderer x2.2, GPU x1.2-1.4.
    The game already renders small (G-buffer 1664x936, L4491): resolution is NOT a lever.
    EVERY GAIN SO FAR came from removing serialization once (chain side by side +21-30%, split passes side by
    side +15-26%, recording thread +7-9%, lazy readback +7%, walker batch +5%, lanes +3.5-7%); since 12-26
    ~12 experiments on waits/overlap = no gain: that vein is exhausted while the renderer is ~92% occupied.
    GROUND-UP VIEW: the console has (a) one memory, (b) shaders that fetch their own descriptors, (c) real
    calls, (d) compute beside graphics. A port from scratch would make the GPU copy of guest memory
    page-synced per frame with GPU-REPORTED writes and let shaders resolve descriptors themselves, so the CPU
    per draw is pipeline + user data only. We built each piece as an opt-in ON TOP of the per-binding cache
    (by-address, heaps, write bitmap, collect pass) and every hybrid lost because it had to feed the old
    contract ("guest memory is the truth unless a CPU-known range is marked") with megabyte bounds. Retrofit
    = rewrite of the buffer cache + phase C; NOT proposed (months, hang risk, +9-19% GPU).
    TWO THINGS THAT FELL OUT (both checked against this log; put to the user, nothing built):
    (1) REUSE BY CONTENT ("draw templates"): Program::FindModule's hit path is about a third of renderer time
        (L2353: lane 0 60-65k calls/s = 200-230 ms/s, lane 1 124-179 ms/s) and it is MaterializeResources
        bookkeeping, not the JIT walk (5-6%, L2770). 78-79% of lookups walk the SAME VALUES as last frame at
        another address (L3857, L4113); only the EXACT-key memo was judged dead (twice) - a memo keyed by the
        walked values (result = specialization + images + samplers + V#-loaded buffers, patch only the
        root-relative buffers) was never built. Other forks: "draw templates" (L3238), "native path ... reuse
        covers ~98% of draws (verify-proven)" (L3265). Also covers "share the caller's materialization across
        split passes" (L2801). FIRST STEP = counters only (hit rate by value hash within and across frames,
        time a hit would skip); CPU-only, changes nothing the GPU executes. Do NOT confuse with the dead
        exact-input / frame-repeat / materialization memos.
    (2) SEVERAL FUNCTIONS PER SPLIT PASS (KYTY_SPLIT_GROUP > 1): the ">30 min for 14 functions" figure is from
        before the format-decoder fix that cut a pass compile 34.7 -> 7.5 s (L5734); never re-measured
        (listed as never swept, L2809). Bound: split CPU ~11% of lane 0 + 0.2 ms GPU floor per used pass
        (~20 used per frame). Changes what the GPU runs -> title first.
    NOT PROPOSED after the review (reasons in the log): shared/sparse heap (GPU reads over PCIe, material
    passes 243 vs 155 ms/s), parallel caches / subrender workers (conflict order soak failed), any wait
    removal, LTO/PGO, lower resolution.
    *** USER 12-27 ~11:00: "Yes, build the counters and run the gameplay boot".
    BUILT + COMMITTED LOCALLY 4e0de0c8 "[diag] Reuse by content: counters for program lookups (KYTY_DIAG_REUSE=1)"
    (pipelineCache.cpp only: DiagReuseRecord in Program::FindModule after the module is found; line "[diag]
    reuse by content 2s"; input key = the walker-scratch slots of the image + sampler sources and the active
    flags, result key = snapshot images + samplers + module, full key = + buffers; keys kept 120 frames).
    LOCAL HEAD = 4e0de0c8 = FIVE commits not pushed; installed exe = 4e0de0c8.
    reuse1 = THE COUNTER BOOT (run_switch_ab.ps1 -Name reuse1 -Switch C:\Dev\kyty_reusedummy_on -Env
    KYTY_DIAG_REUSE=1; the switch is a dummy, all segments = default path; gameplay 14.2-14.6 fps, errors 0,
    fatal 0, clock 2850; log bench_log_reuse1_ab_full.txt, last 190 s):
      kind          lookups/s  input seen before (this frame / last frame)  other result  distinct  lookup ms/s
      draw stages     55,600   99.9% (93.1 / 5.3)                           1.1%          ~600      101
      plain compute   24,600   99.9% (87.5 / 10.5)                          0.0%          ~620      250 (walk waits)
      split passes     1,330   99.8% (50.0 / 49.5)                          0.1%          ~75        55
      other linked     8,460   99.9% (99.3 / 0.6)                           0.0%          ~6         58
      same input as the program's LAST lookup: 97.3 / 94.2 / 99.7 / 100%. Full key (with buffers) new 51-59%
      for draws and compute = buffers are per-frame memory (known). 42.8% of draw stages and 100% of split
      passes read tables; "other result" WITH tables 0.0-0.1% = how often a table changed under the same input.
      Module search is small (8.5 ms/s in all, 1.0-1.2 candidates).
    WHAT A HIT WOULD SKIP (same window, "materialize 2s" sections images + samplers + build, ms/s): draws
      14.0 + 30.0 + 9.7 = 53.7; split passes 21.8 + 3.4 + 2.7 = 27.9; other linked 16.9; compute 4.6 = ~103
      ms/s (+ module search 8.5) of ~890 ms/s real renderer work (lane holds 621 + 499 minus ~240 handed-over
      waits) = ~11-12%. The REST of the lookups is the walk (draws 24.6, split 34.6, other linked 38.8 ms/s)
      and compute's walker waits (238 ms/s) - not reachable by this memo.
    => VERDICT: hit rate is there (98-99.9%, a ONE-ENTRY memo per program already hits 94-100%), but the
      prize is ~+10% fps at most, NOT the "+15% if half of a third": my "a third of renderer time" (L2353)
      included the compute lane's walker waits and the walks. THE OPEN POINT IS VALIDITY: the saved sections
      are almost all table reads (indirect descriptors); a table that changes under the same input (0.1% of
      split-pass hits) would give stale textures. Options: (a) reuse only within one frame (covers 93% of
      draw stages, 50% of split passes, 99% of other linked = ~80 ms/s = ~9%; assumes no table write between
      two lookups of a frame); (b) a write signal for the table pages (not designed; unprotected pages take
      writes silently). NOT BUILT - user's call.
    USER 12-27 (while the boot ran): "What is hindering us from using the shaders unsplit?" / "Can we get the
      GPU function calls somehow working? What if we could extract the shaders from the gamefiles?" ANSWERED:
      AMD compile time (1 function 34 s, 14 > 30 min on 12-10, before the 34.7 -> 7.5 s fix; 125-205 targets
      now; "Driver ignores DontInline" L5771); game files hold only compiled machine code. NEVER TESTED:
      (1) RAY-TRACING CALLABLE SHADERS as real calls (design note dismissed them on paper for wave
      semantics); (2) how many DISTINCT FUNCTION BODIES the 125-205 targets are; (3) a static scan of the
      functions for cross-lane instructions. Offered (2) as a counter for the next boot.
    *** USER 12-27 ~11:40: "Do the within frame reuse first. Also side question. Would switching to Linux
    open up a reasonable amount of leeway?"
    WITHIN-FRAME REUSE BUILT, EXACT, NO MEASURABLE GAIN - NOT in the tree: patch
    kyty_tools\patches\within_frame_section_reuse_p72_p73_EXACT_BUT_NO_GAIN_2026-12-27.diff (+ p72/p73 .py;
    applies on 4e0de0c8). WHAT IT IS: in MaterializeImpl the image + sampler sections (+ the specialization
    build) of a lookup evaluated on the lane are recorded per plan (key = plan.srt_code): an ACCESS LOG of
    what the sections read of the walker's scratch (new SrtWalkerAccessLog in the four Walked* readers; the
    selector keys are re-resolved so every read is in the log), the bytes there, flat size before, workgroup
    counts; results = snapshot images/samplers, their specialization, the flat-data tail and the captured
    reads tail. Same frame + same bytes -> results copied (MaterializeFrameEnd at each flip). Switch files
    C:/Dev/kyty_reuse_on, C:/Dev/kyty_reuse_verify (evaluate anyway + compare; line "[diag] section reuse 2s").
    VERIFY (reusev1, reusev2, gameplay): 5.52 M + 2.13 M would-be reuses compared, 0 DIFFERED. Title boot
    with reuse on (reuset1, the bar scene with the cowboy hat, 13 fps): clean, picture right.
    A/B GAMEPLAY: reuseg1 (all lookups eligible) 15.65 vs 15.52 fps, real renderer work 903 vs 909 ms/s:
    draws' sections 58 -> 28 ms/s but plain compute 5 -> 27 (the memo costs ~0.3-0.8 us per lookup, more
    than evaluating a lookup without tables). reuseg2 (only plans with table descriptors, hit entry first,
    merged ranges; a noisy boot): 13.64 vs 13.88 fps, real work 918 vs 895 ms/s; draws' sections 51.8 ->
    26.2 ms/s, split passes and other linked UNCHANGED. All boots errors 0, clock 2850.
    WHY: the saving is ~15-25 ms/s of ~900 (2-3%), below what a live A/B resolves. The counter boot's "~103
    ms/s a hit would skip" was count-weighted wrong: the lookups that repeat within a frame are the cheap
    ones; the expensive ones (pass 0 = "other linked" ~24 ms/s in ~33 lookups/s, split passes' table work
    41-49 ms/s in this scene) do not repeat within a frame or are already cheap on their second evaluation
    (inner memos / image heap). => DO NOT re-propose within-frame reuse. What would reach those costs is
    reuse ACROSS frames = needs a reliable "this table page was written" signal (not designed; the access
    log + verify mode in the patch are the base to start from).
    LINUX (answered, nothing done): upstream builds on Linux (CMake + nix flake in the repo); our branch and
    all my tooling are untested/Windows-only there. Leeway: (1) the open AMD driver's compiler (large shaders
    in seconds -> unsplit or large grouped passes may compile; NOT verified; cheap test = dump the unsplit
    SPIR-V and compile it on a Linux live stick); (2) written-page tracking without a fault per page
    (soft-dirty / userfaultfd write-protect) against NtProtectVirtualMemory 5-7% + fault handling ~10% here;
    (3) an open driver can be changed (real calls / native shader code; far). Cost: port + re-validate every
    AMD-Windows fix (wave sizes), unknown hang behaviour.
    STATE: tree = HEAD = 4e0de0c8 (five local commits not pushed), exe rebuilt from it, nothing running.

TODO (user, 2026-12-18 evening; in this order, 1 started):
  1. Prepare draws ahead: draw resource preparation (FindModule<0>/materialization ~18% of GPU thread) and
     binding/recording (~15%) off the GPU thread's critical path (workers / pipeline). Est. +20-30% fps.
  2. Material shaders' GPU cost: profile pass 0 (full-screen caller) on the GPU; cutting it also shortens the
     census and walker waits (~25% of GPU thread). Raises the GPU ceiling (~12 fps at ~85 ms/frame).
  3. GPU-side descriptor resolution (phase C): removes walker GPU-sync waits (~9% + bubbles). Very large.
  USER 2026-12-20 ~10:15: "build the second stage of the draw look-ahead. Note resolving of the descriptors on
     the GPU as the next logical step, if it promises improvements" -> ORDER NOW: (a) draw look-ahead stage 2
     (whole draw materialization on workers), then (b) GPU-side resolution of the GPU-written descriptors the
     walker waits for (133 ms / 2 s = 6.7% of the thread, see SLOW COMPUTE READS 12-20) - ONLY IF a sizing
     first shows it pays (which readers/descriptors, how much of the wait goes away); report that sizing.
  USER 2026-12-20 ~12:45: "switch to the GPU cost of the material passes. And then the second queue" ->
     ORDER NOW: (1) GPU cost of the material passes (TODO 2), (2) the game's compute queue on its own host
     queue (base: opt-in queue yield, 427ce7af).
  USER 2026-12-20 ~18:00: "Note the split for maybe later and work on the queues own cost" -> ORDER NOW:
     the GRAPHICS QUEUE'S OWN COST (702 ms/s of the GPU thread = ~60 ms/frame: ~470 working, ~230 waiting for
     the GPU). PARKED FOR MAYBE LATER: THREAD SPLIT (one thread per guest queue): replay says +27% only with
     concurrent caches + two recorders (multi-week, GPU-order risk); big-lock variant +3.5% (see THREAD-SPLIT
     SIZING BY TRACE REPLAY). SECOND HOST QUEUE also parked (stage 1 opt-in, stage 2 ~2% of buffers).
  *** USER 2026-12-22 ~22:35: "Yes, start porting the staged pipeline with the recording thread. But keep
     notes on what was done, to resume later" => CURRENT WORK = STAGED GPU PIPELINE PORT (design of TheCruZ's
     fork, see "THE BIG ONE" below). GPU-side descriptor chain is set aside (patch kept). Section
     "STAGED PIPELINE PORT - LOG" right below is the running log: read it first when resuming.
  STAGED PIPELINE PORT - LOG (update at every step):
     REFERENCE SOURCES (GPL-2.0, same family as ours; attribute in commit messages + a comment at the top of
       ported files: "ported from the KytyPS5-GTA fork (TheCruZ), via simnJS/KytyPS5-GTA"): fetched into
       scratchpad 154027167877\ref_gta\ (commandRecorder.h/.cpp 649+416 lines, commandScheduler.h/.cpp,
       masterSemaphore, render.h), ref_anykyty\ (later versions of the same), ref_zm\ (Yotei fork: recorder
       split into packets). The scratchpad can be cleared: re-fetch with
       gh api "repos/simnJS/KytyPS5-GTA/contents/src/graphics/host_gpu/renderer/<file>?ref=main"
       -H "Accept: application/vnd.github.raw".
     THEIR STAGES: (4) recording worker <- (3) execution thread <- (2) resolve thread <- (1) command
       processor thread. I port from the back: stage 4 first (most self-contained, measurable alone).
     STAGE 4 DESIGN (theirs): CommandRecorder = a value type with vk::CommandBuffer's method names; either
       calls the Vulkan buffer directly or appends a trivially copyable callable + deep copies of its
       arrays to a CommandStream (64 KiB chunks, records up / arrays down, published through an SPSC ring,
       recycled). CommandBuffer::Handle() returns the recorder, so recording code does not know the mode;
       Custom(lambda) records anything without a method of its own. Submit(): End, tick = NextTick() on
       the execution thread, a Submit record {SubmitInfo, tick} goes into the stream, Publish; the
       RecordingThread replays chunks into a real command buffer (CommandPool::CommitDeferred, busy until
       Retire(index, tick)), on the Submit record ends it and does vkQueueSubmit(signal tick), stores
       m_submitted_tick. Wait(tick) needs nothing new: the timeline reaches the tick only after the
       recorder submitted it. Every OTHER user of the queue must first wait until the recorder has
       submitted what was enqueued before (presentation, helpers).
     PLAN FOR OUR TREE:
       R1 (mechanical, no behaviour change): add CommandRecorder (direct mode only), CommandBuffer::
          Handle() returns it, fix the ~100 vk::CommandBuffer parameter types / 76 Handle() users, add the
          methods ours needs and theirs lacks (timestamps, buffer markers, query resets, updateBuffer,
          mesh/indirect variants, RT) or use Custom. Boot must be identical. Commit.
       R2 (opt-in start-up switch file C:/Dev/kyty_recordthread_on): CommandStream + chunk queue +
          recording thread + deferred pool + recorded Submit. Direct queue users that must wait for the
          recorder first: BufferCache side copy (reads what a "submitted" buffer wrote), SignalReserved,
          sparse binds (streamBuffer.cpp), the presentation scheduler/swapchain, clock + queue probes.
          Raw-buffer users to convert: DiagFrameBegin/End stamps, GPU timers, breadcrumbs,
          ComputeBatchClose(Cmd().m_buffer), CommandBuffer::End, RawForDiag, upscalers (FSR/DLSS take a
          VkCommandBuffer -> Custom). FIRST VERSION EXCLUDES: thread split (kyty_threadsplit_*), second
          queue / async lanes (kyty_queue2_*, kyty_asyncqueue_*): the switch is ignored when those are on.
       Expected from stage 4 alone: the driver's own work on the GPU thread (~7.5% of the thread) + submits
          (~3.7%) minus the copying, i.e. ~+8% where the thread is the limit. Measure: thread working
          ms/s, cpu ms/frame, per-call costs, same-variant boots (start-up switch = no same-session A/B).
     STATE 2026-12-22 23:10: R1 WRITTEN, BUILDS (uncommitted while its gameplay boot rec_r1 runs,
       bench_results137.txt; exe rec_r1.exe). What R1 did:
       - new files src/common/spscQueue.h, src/graphics/host_gpu/renderer/commandRecorder.h/.cpp = the
         reference's, with an attribution comment; own additions at the end of class CommandRecorder
         ("Not in the fork this was ported from"): updateBuffer, writeTimestamp2, resetQueryPool,
         writeBufferMarkerAMD (takes PipelineStageFlagBits), buildAccelerationStructuresKHR (DIRECT ONLY:
         EXIT_NOT_IMPLEMENTED with a stream - nested geometry arrays; AnyKyty's recorder has RT, look
         there when needed).
       - render.h: CommandBuffer::Handle() returns CommandRecorder (still direct: CommandRecorder(m_buffer));
         new CommandBuffer::Recorder() = the same without Handle()'s bookkeeping; RawForDiag() returns a
         recorder; CommandBufferHook / ComputeBatchClose take a recorder.
       - signatures vk::CommandBuffer -> CommandRecorder: Image::Transit, DynamicState::Commit, occlusion
         queries, shaderResourceBarrier.* (barrier helpers, ComputeBatch*), rayTracing Barrier,
         TextureCache helper, renderCompute/renderDraw statics, RecordThreadDimsConversion, DiagGpuTimer*/
         DiagGpuDrawTimer*/DiagBreadcrumb*, Presenter::Frame::Transit.
       - context.cpp: Begin() uses m_buffer.begin (Handle() still called for its bookkeeping);
         begin/endRendering and the hook go through Recorder().
       R1 RESULT: gameplay boot clean, 10.92 fps / cpu 64.5 ms per frame / 9.6 us per lookup = unchanged.
       COMMITTED 225f8b1a (local).
     R2 WRITTEN + BUILDS (exe rec_r2.exe, uncommitted; patch script scratchpad dw\rec_r2.py): start-up switch
       file C:/Dev/kyty_recordthread_on (graphicsRun.cpp GuestGpu ctor; refused with kyty_threadsplit_on or
       kyty_asyncqueue_on; prints "[record] recording thread ON"). What it adds:
       - CommandBuffer: m_stream + m_open; IsInvalid() = !m_open with a stream; Recorder() gives the stream
         recorder; Begin()/End() skip the Vulkan begin/end with a stream.
       - CommandScheduler: EnableRecordingThread() (sets m_command.m_stream, starts the thread),
         RecordingThread() (replays chunks: first command takes a buffer with CommandPool::CommitDeferred
         and begins it), SubmitRecorded() (ends it, vkQueueSubmit under queue_mutex, Retire(index, tick),
         m_submitted_tick + notify), WaitRecorded() (atomic wait until m_submitted_tick >= m_recorded_tick),
         Submit(): with a stream, right after Cmd().End(): tick = NextTick(), signal added, RecordSpecial<
         RecordedSubmit>{SubmitInfo, tick}, Publish(), m_open = false, return (none of the lane / second
         queue code runs); BeginCommand(): m_open = true instead of a pool Commit; BeginOpenBuffer(): no
         Vulkan begin; Shutdown(): stops the chunk queue and joins after the last wait.
       - DiagFrameBegin/End take (key = &Cmd(), recorder): the per-buffer stamps are recorded commands now
         and the open map is keyed by the wrapper, so "frame breakdown" works in both modes.
       - BufferCache side copy: m_scheduler.WaitRecorded() before its own vkQueueSubmit (it reads what
         "submitted" buffers wrote). Presentation needs nothing: CompleteFlip is a deferred operation at the
         copy's tick, so a frame is only handed over when the GPU finished the copy.
       - NOT HANDLED YET (would EXIT in stream mode): acceleration structure builds, PSSR Upscale
         (.Direct()); sparse binds (only with the sparse heap opt-in) and the OpenXR path are not synced.
       TESTING: no same-session A/B (start-up switch) -> compare boots of the same scene variant and the
       per-call lines. Script kyty_tools/rec_boot.ps1 -Exe -Tag [-Game] [-Seconds] [-Off] [-LimitSeconds]
       (creates/removes the switch, runs bench_exe.ps1 in a job with a time limit, prints "[record]" and
       fatal counts).
       FIRST BOOT FAILED AT START (22:42, unnoticed for 37 min until the user asked "whats the state?":
       bench_exe.ps1 waits for ever when the emulator dies at start -> rec_boot.ps1's time limit): EXIT in
       EnableRecordingThread, "!m_command.IsInvalid()": the renderer's own start has already opened a
       command buffer when GuestGpu is constructed. FIX: EnableRecordingThread submits that buffer the
       direct way first, then switches to the stream and begins the next one.
       FIRST RESULT (23:28, boot rec_r2_title - went into GAMEPLAY by a script slip, [bool]$Game, $x in
       an argument list casts the whole array; fixed with ([bool]$Game)): clean, picture correct
       (rec_r2_title_bench_232756.png), same scene variant as the R1 boot (14-15k rows):
         R1 (direct):          11.00 fps, cpu 64.0 ms/frame, 9.6 us per lookup, waiting 268 ms/s
         R2 recording thread:  11.96 fps, cpu 56.5 ms/frame, 8.3 us per lookup, waiting 291 ms/s
       = +8.7% fps, -11.7% GPU-thread CPU per frame: what the sizing said (driver work + submits ~11%).
       SOAK + SAME-EXE BASELINE (bench_results139.txt): ON 5 min gameplay 11.74 fps, cpu 56.8 ms/frame,
       8.6 us per lookup, waiting 300 ms/s, 0 errors (21k-row variant); OFF 11.00 fps, 64.4 ms, 9.5 us,
       waiting 264 (15.6k variant). => ~+7-9% fps, -12% GPU-thread CPU per frame.
       R2 COMMITTED (local, 2026-12-23 ~00:05), OPT-IN (file C:/Dev/kyty_recordthread_on). Commits of the
       port so far: 225f8b1a (R1 recorder), then the R2 commit on top (see git log).
     (Paused 12-23 00:05 for the user's GPU; RESUMED 12-23 ~00:55 "GPU is free again, continue".)
     STAGE 1 (S1) = OPERATIONS + COMMAND PROCESSOR THREAD / EXECUTION THREAD - WRITTEN 12-23 ~01:20, patch script
       scratchpad dw\pipe_s1.py (applies to HEAD d750d151 in one go), NOT BUILT YET when this was written.
       Reference read: ref_gta\graphicsRun.cpp/.h, commandProcessor.h, gpuOperation.h, inlineFunction.h (fetched
       from simnJS/KytyPS5-GTA src/graphics/guest_gpu[/command_processor], src/common).
       WHAT IT IS:
       - new src/common/inlineFunction.h (fork's, verbatim), new command_processor/gpuOperation.h (GpuOperation:
         kind DrawIndex/DrawAuto/DrawIndirect/DispatchDirect/DispatchIndirect/Callback, processor, sequence,
         GpuRegisterState {ctx, ucfg, shaders pointers}, GpuNumInstances {value, sequence}, end_draw_window,
         union of args, GpuCallback = InlineFunction<96>).
       - CommandProcessor split into DECODE side (packet handlers: registers, CP state, decisions; they only
         MakeOperation/Emit/EmitCallback) and EXECUTION side (Execute + Execute* = the old handler bodies; the
         only code that touches the renderer). m_pipeline == nullptr: Emit executes inline with the live
         registers = old behaviour (S1a, the default). NumInstances: CP keeps {value, sequence}, the execution
         side keeps the indirect draw's count address + the sequence it ran under (ResolveNumInstances).
         GetCtx/GetUcfg/GetShCtx mark dirty; Reset/ResetQueue/ApplyContextStateOperation/scan restore too.
       - GuestGpu pipelined (S1b, start-up switch file C:/Dev/kyty_pipeline_on, refused with the thread
         split): m_thread = command processor thread (PipelineLoop; g_cp_gpu set, NOT the GPU thread),
         m_executor = ExecutionThread (g_gpu_state set = IsGpuThread, owns the renderer, wait service, core).
         SpscQueue<GpuOperation> 256 deep, ProgressCounter m_executed; register SnapshotRing (512 slots per
         register class per processor, slot reused after its last-use sequence executed); callbacks bind
         m_neutral_* registers. Execute (pipelined) per operation: queue id for diags, EndDrawWindow if the
         flag is set, scheduler.Begin(snapshot).
       - COMMANDS FROM OTHER THREADS (SendCommand: fault readbacks, label publishing): "urgent" list run by
         the execution thread before its next operation (+ SpscQueue::Interrupt to wake it), then
         m_work_available + m_idle signalled (blocked queues retry). From the CP thread: emitted in order
         (SendCommandSync/Fast from the CP thread = ExecuteSync = emit + wait for execution).
       - DECISIONS ON GUEST MEMORY (WAIT_REG_MEM, COND_EXEC, branch): ring of pending guest writes (16384)
         noted when ReleaseMem/WriteData/DmaData/clock/LOD stats/occlusion dump are emitted, with the value
         when known (<= 8 bytes); ReadDecision = newest overlapping pending write's value if known, else wait
         for that write, then memory + g_queued_labels overlay (map now under g_queued_labels_mutex, read
         BEFORE the lock because the read may fault into the GPU thread). KNOWN GAP (same as the fork): a
         decision on memory a SHADER writes is not ordered (no pending write is noted for dispatches);
         predication op 3 and WaitFlipDone wait for the whole execution; ZPASS predication publishes via
         RunOnExecution. NOT PORTED: PFP_SYNC_ME fetch sync (command buffers written by the GPU).
       - NOT IN PIPELINED MODE: draw look-ahead scan (ScanDrawWindow), queue yield (not armed),
         CommandBufferNotePacket diag, per-command trace lines.
       - Diag: "[diag] pipeline 2s: command processor thread X ms/s in submissions, N operations emitted;
         execution thread busy Y ms/s, M commands from other threads". "frame breakdown" = execution thread.
       S1 RESULTS 12-23 01:25-02:00 (exe pipe_s1.exe, built first try; bench_results141-143; script
         rec_boot.ps1 -Switches kyty_pipeline_on[,kyty_recordthread_on]). ALL THREE GAMEPLAY BOOTS = SAME
         HEAVY VARIANT (63k rows), so they compare directly:
           default (operations inline)     10.96 fps, cpu 65.3 ms/frame, 10.1 us per lookup  (= baseline)
           pipeline                        11.42 fps, cpu 61.4 ms/frame,  9.8 us   (+4%; decode off the thread)
           pipeline + recording thread     11.89 fps, cpu 55.5 ms/frame,  8.5 us   (+8.5%; last ~8 s of the
             120 s ran into the player's death fade: fps rose to 14.5 and the end screenshot is BLACK = the
             game's fade, the 10-min soak shows play going on after it; honest number ~11.6-11.7)
         title with pipeline: clean, picture correct, 14.6 fps, execution thread IDLE 348 ms/s (title is
         GPU-bound). Gameplay: execution thread busy 975 ms/s = still the limit; CP thread "944 ms/s in
         submissions" is mostly blocked on the full 256-deep queue. ~15-24k commands/s from other threads.
         0 errors in all. COMMITTED f40526ee (local). Recording thread 10-min soak (44k variant): clean, 11.66.
       NEXT = STAGE 2, THE RESOLVE THREAD (this is where the execution thread's per-draw cost comes down):
         existing pieces: PipelineCache m_draw_scan collect mode (GetProgram, pipelineCache.cpp ~840),
         DrawWalkJob / DrawWalkPool / RunDrawWalk / TakeDrawWalk (~2183-2350), RenderExecutor::ScanDraw
         (renderDraw.cpp ~1442), PrewalkSrt(own_scratch). The walk-only look-ahead failed ONLY on the scan's
         cost (re-decoding packets, state copies): an operation now carries the snapshot, so a resolve
         thread can feed the same job queue for free. Sizing from 12-20: walks = ~160 ms / 2 s of 329 draw
         materialize; whole materialization (buffers 78 + samplers 48 + images 21 + build 14 per 2 s) needs
         the cross-thread audit list of "DRAW LOOK-AHEAD STAGE 2 SIZING". The crux for ANY of it: program
         lookup from a second thread while the GPU thread inserts (collect mode runs on the GPU thread today).
     STAGE 2a = RESOLVE THREAD, WALK ONLY - BUILT, TESTED, COMMITTED 12-23 ~02:30 (see git log, commit after
       f40526ee; patch scripts dw\pipe_s2a.py + pipe_s2a_gpu.py; exe pipe_s2a.exe; bench_results144/145).
       Switch file C:/Dev/kyty_resolve_on (needs kyty_pipeline_on). rec_boot.ps1 knows all three switches.
       - GuestGpu: m_resolving, m_resolved queue (64 deep), ResolveThread (g_gpu_thread_role = 1,
         g_gpu_recorder = 1 = the thread split's per-recorder state gives it its own lookup key / register
         binding slot for free): pops m_operations, for DrawIndex/DrawAuto and GPU-read DrawIndirect calls
         RenderExecutor::ResolveDrawAhead(ctx, ucfg, shaders, offsets*) -> CommandScheduler::BindResolveBuffer
         (m_command1, role 1 binding) -> PipelineCache::ResolveGraphicsPrograms -> GetGraphicsPrograms with
         thread_local t_resolve_draw set -> GetProgram's resolve branch (key recorder forced to 0, shared
         lock m_program_mutex, find, PrewalkSrt(own scratch), then OUTSIDE the lock capture the dword of
         every walk.reads address). op.resolved = ResolvedDraw* (ring of 512, busy flag).
       - Execution: CommandProcessor::Execute sets UseResolvedDraw around the draw; GetProgram's non-call
         branch: TakeResolvedWalk = match program + shader_base + user_data, plan epoch equal, then per load
         SrtWalkerGpuDirty(address) false and the dword unchanged -> the walk is used (existing prewalk path
         of MaterializeResources). PlanWriteScope (exclusive lock + epoch++) from GetProgram's translation
         point to its end.
       - FIRST VERSION BUG (mine): captured the loads with TryReadBufferBacking, which returns false off the
         GPU thread for the GPU address range -> 93% "bailed". Fixed: dirty test + direct read.
       - RESULT (all three switches, gameplay): 64k stage walks / 2 s ahead, 62k used, 0 bailed / rejected /
         unmatched; "draw (plain) materialize" 360 -> 276 ms / 2 s (walk 159 -> 76), 3.38 -> 2.61 us per
         stage; thread cpu per lookup 9.1 -> 8.5 us; fps 11.81 (42k variant) vs 11.98 (60k variant) = not
         comparable across variants, per-lookup cost is the fair number (-6.6%). Clean, picture correct.
       - NOT COVERED (39% of the 105k stage lookups / 2 s): most likely indirect draws whose records the
         CPU reads (IndirectDrawOffsets false: index_offset / draw_index registers) - each draw of such a
         packet materializes on the GPU thread; also later draws of a GPU-read multi packet. CHECK FIRST
         with a counter per operation kind before building anything for it.
       SOAK 5 min all three switches (bench_results146, 60k variant): clean, 11.83 fps, cpu 56.3 ms/frame,
         8.6 us per lookup. Counter "[diag] resolve by kind 2s" (uncommitted in the tree, exe pipe_s2a2.exe):
         per 2 s indexed 2192 (2031 resolved), auto 10559 (all), indirect GPU-read 15824 (all), indirect
         CPU-read 2894 packets; draws executed from CPU-read records 16551 = THE UNCOVERED 39% CONFIRMED
         (each such draw = 2 stage lookups walked on the execution thread; covering them = ~55 ms / 2 s).
       PROFILE OF THE EXECUTION THREAD, ALL THREE ON (12-23 02:50, profile_pipe_prof1_CommandProcessor__Execute
         .txt, 11.74 fps; rec_boot.ps1 has -Focus now). Thread = 100%:
           compute dispatches (RunSplitPasses, ALL dispatches run through it) 45%: census read wait 20% +
             CPU ~25% (DispatchIndirectPass 13 + DispatchDirectPass 12; GetComputeProgram 11.6 of which walker
             slow loads 8.4 = GPU sync; RebindBuffers 7.6, ObtainBuffer 6.8)
           draws 22%: GetGraphicsPrograms 13 (MaterializeResources 18.4 incl. compute), ExecutePreparedDraw 9
           commands from other threads (RunUrgentCommands) 13.4%: DownloadBufferMemory 14, memcpy 9.8 self
           waits in all 30.8% (census 20.3 + others 10.5); idle in Pop 4.4%
         RESOLVE THREAD: 88% blocked on the full 64-deep queue = it has ~90% spare capacity.
         RECORDING THREAD: 92% waiting; driver work ~7%. A GAME THREAD (tid 2408): 14% in read faults
         (HandleFault -> SendCommandSync -> wait for the execution thread).
         => per-draw walking is no longer the item; the items are (1) compute dispatch CPU 25%, (2) commands
         from other threads 13% (readback downloads + memcpy into guest memory), (3) draw materialization
         remainder + binding prep ~20%, and the GPU waits 30% which CPU work cannot remove.
       RunUrgentCommands PROFILED (profile_pipe_prof2_*, 14.2% of the execution thread): read-fault service
         ~6%, PublishReadback ~6% (3.4 copy into guest memory, 1.8 tracker), UnmapMemory 0.7, lazy scan 0.4.
       TITLE CHECK 12-23 03:20 (bench_results149): title boots are NOT comparable unless the variant matches
         ("N distinct targets" of the call table: 14 / 70 / 165 seen; 165-target title with everything OFF =
         7.88 fps, 74 ms cpu/frame!). Same 14-target variant: pipeline 14.62, pipeline+resolve 14.58,
         pipeline+resolve+recording 15.00 fps -> the recording thread does NOT cost at the title; the 10.95
         of the first title-only run was another variant. All clean. Diag counter committed 428db0c0.
       STAGE 2b = CPU-READ INDIRECT DRAWS ON THE RESOLVE THREAD, COMMITTED 12-23 ~03:30 (after 428db0c0; scripts
         dw\pipe_s2b.py / pipe_s2b_gpu.py; exe pipe_s2b.exe; bench_results150/151): ResolveThread reads count +
         records (SrtWalkerGpuDirty pages skipped), patches a COPY of the snapshot shaders with PatchUserSgpr
         like CommandProcessor::PatchIndirectDrawOffsets, resolves up to 64 draws, ResolvedDraw::next chain;
         ExecuteDrawIndirect's CPU loop takes NextResolvedDraw per draw; ring 4096.
         RESULT (43k variant): fps 13.00, cpu 50.7 ms/frame, 7.7 us per lookup (default 10.1), draw
         materialize 2.10 us per stage, walk left on the execution thread 45 ms / 2 s. Clean, 0 rejected.
         11.3k of 27k draws from CPU-read loops covered: the other ~16k are draws of packets the resolve
         thread treats as GPU-read (IndirectDrawOffsets true) but which the renderer then DECLINES
         (executor.DrawAuto/DrawIndex with .indirect returns false -> CPU loop). Would need a hint from the
         execution thread per shader pair; worth only ~30 ms / 2 s = ~1.5%: NOT built.
       FINAL PAIR 12-23 03:50 (exe pipe_s2b.exe = HEAD fd42ec33, bench_results152), variants DID NOT MATCH:
         everything off 11.18 fps, cpu 63.5 ms/frame, 9.2 us per lookup (82-target variant, the lighter one);
         all three on   11.88 fps, cpu 54.4 ms/frame, 8.7 us (202-target variant, the heaviest).
         ALL BOOTS OF THE NIGHT: off = 10.96-11.18 fps / 63.5-65.3 ms; all on = 11.8-13.0 fps / 50.7-56.3 ms.
         HONEST HEADLINE: +6 to +12% fps, -14 to -20% execution-thread CPU per frame. The per-lookup number
         moves ~1 us with the variant, so do not quote single-boot percentages of it.
       STATE WHEN THE SESSION'S WORK BLOCK ENDED (12-23 ~04:00): HEAD fd42ec33, all local (fork at ccd6e119, 9
         commits ahead: 72a075a5, bc92f346, 225f8b1a, d750d151, f40526ee, b6d9a613, 428db0c0, fd42ec33 + the
         earlier ones). Switch files, ALL OPT-IN, default off: C:/Dev/kyty_recordthread_on, kyty_pipeline_on,
         kyty_resolve_on (resolve needs pipeline; pipeline refuses the thread split). Emulator stopped, switch
         files removed, GPU clock 2850. Asked the user whether to push.
         OPEN DECISIONS FOR THE USER: default-on of the three switches (soaked: 5 + 10 min gameplay, titles);
         push to the fork.
         (a) the rest of draw materialization on the resolve thread: buffers 97 + samplers 55 + images 28 +
             build 15 = 195 ms / 2 s (audit list in DRAW LOOK-AHEAD STAGE 2 SIZING: per-thread scratch for
             Walked*, selector_keys, image heap peek + replay, sampler groups, previous-specialization blocks);
         (b) the uncovered 39% (see above);
         (c) compute dispatches ahead (GetComputeProgram ~10% of the thread incl. its walker waits);
         (d) ExecutePreparedDraw's binding preparation (PrepareGraphicsBindings 15% of DrawAuto).
     PUSHED 12-23 ~07:30 with the user's OK: fork gomork/KytyPS5 wolverine-amd-fixes = fd42ec33 (61 commits, not
       "eight" as I had told the user - corrected in the report).
     STAGE 2c = DIRECT RESOURCE SECTIONS ON THE RESOLVE THREAD (user 12-23: "do option 1", = candidate (a)).
       WRITTEN + BUILT 12-23 08:10 (exe pipe_s2c.exe; patch scripts dw\pipe_s2c_lines.py, pipe_s2c_cache.py +
       direct edits). DESIGN (narrower than the old audit list, on purpose):
       - ResourcePlan::direct_sections (derived in DerivePlanState, not stored): bit 0 buffers / 1 images /
         2 samplers = every descriptor of the section comes straight from the walk's scratch (no descriptor
         table, image heap, sampler heap or keys). Only those sections move: they are a pure function of
         (plan, walk scratch) - no guest memory reads, no heap, no plan-mutable state. The indirect paths
         (image heap Acquire, sampler groups, keyed memos; 54 ms / 2 s) STAY on the execution thread.
       - MaterializeResources is now MaterializeImpl(take, make): make = resolve thread (only direct sections,
         into a ResourcePremat {snapshot, specialization, buffer_flags, buffers/images/samplers/built}; the
         Walked* readers read the walk's own scratch via SrtWalkerScratchOverride, thread-local); take =
         execution thread: swaps the sections in (vectors, O(1)) instead of evaluating them.
       - Previous-specialization dependence (empty buffer keeps its layout, layout memory apply/learn) is
         ApplyBufferHistory(flags): the resolve thread only records per-buffer flags, the taker applies them
         against the program's real previous specialization. Image specialization (Build) runs ahead only
         when images AND samplers are both direct.
       - Also for everyone: scalar_only_buffers derived once per plan (was 2 vector<bool> + a memory_info loop
         per call), previous_buffers swapped with a thread-local instead of copied per call.
       - PipelineCache: ResolvedDraw::Stage::premat; resolve branch calls PrematerializeResources under the
         shared lock after the walk; TakeResolvedWalk hands premat out with the verified walk; FindModule ->
         MaterializeResources(prewalk, premat). RUN-TIME SWITCH: file C:/Dev/kyty_resolve_sections_off (2 s
         poll) = resolve thread only walks, as before -> same-session A/B: kyty_tools\ab_after_sections.ps1
         (-After of bench_exe/rec_boot), analysis absplit_sections.py <log> ab_marks_sections.txt.
         Diag: "[diag] resolve sections 2s".
       RESULT 12-23 08:25, COMMITTED 2cf14215 (LOCAL, not pushed; fork = fd42ec33). Built first try; title clean +
       picture correct; gameplay clean, on/off/on screenshots consistent, 0 no-match / 0 rejected. Same-session
       A/B (3 rounds x 14 s, bench_log_sections_ab.txt), draw materialization per call:
         before this commit (final_on log)   2.19 us (walk 0.37, buffers 0.90, images 0.25, samplers 0.49, build 0.14)
         sections off (= only the per-call
           work removed, helps default too)  1.58 us (buffers 0.32)
         sections on                         1.44 us (buffers 0.17; images / samplers / build UNCHANGED)
       => -34% of draw materialization = ~40 ms/s = ~4% of the execution thread, NOT the ~10% I had told the
       user; fps change not measurable. Most of it came from removing the per-call allocations; the move
       itself gives 0.14 us/call. buffers ahead for 100% of walked stages, images+samplers+build for 58%, but
       those direct image/sampler sections cost ~nothing: the image (0.23) and sampler (0.50 us/call) time is
       ALL in the indirect paths (image heap "table heap", sampler heap "keys"), which need renderer state
       (heap Acquire / SamplerGroup) = the old audit list's hard part. Do not re-propose "rest of draw
       materialization" as a big item: what is left is ~1.1 us/call x ~57k calls/s = ~6% of the thread, of
       which the heap paths ~0.7.
     BOTTLENECK MEASUREMENT 12-23 08:35 (user asked; boot s2c_prof, all three switches + sections, 10.75 fps,
       profile_s2c_prof_CommandProcessor__Execute.txt, diags of bench_log_s2c_game.txt). Frame ~85-93 ms:
       - EXECUTION THREAD 98% busy = the limit. Of it: waiting on the GPU ~31% (census read 22%, walker slow
         loads ~7%, rest downloads); compute dispatches' CPU ~22% (RunSplitPasses 54.5% incl. its waits:
         DispatchIndirectPass 23, DispatchDirectPass 9, GetComputeProgram 16); draws ~18% (GetGraphicsPrograms
         8.5, ExecutePreparedDraw 7.9); commands from other threads 12%; idle 4%.
       - "wait anatomy": 295 ms/s of waits, of which 210 = the GPU still working through what was queued in
         front, 45 on the awaited buffer, 39 from its end to the wait's return -> in the waits the GPU is the
         limit. GPU busy 615-670 ms/s = 54-57 ms per frame (graphics 359, compute 246 ms/s).
       - CP thread / resolve thread / recording thread: blocked or idle 80-93% (their CPU% is queue spinning).
         Game thread tid 29956: 90% CPU, 84% guest code, 12.5% in read faults (waits for the execution thread).
       => two limits of about the same size: execution-thread CPU ~55 ms/frame and GPU ~55 ms/frame, joined
       by sync points (a wait per census). Removing either alone caps at ~18 fps. The compute dispatches
       (split material passes) are the largest block of BOTH: ~55% of the execution thread incl. waits, ~40%
       of GPU time.
     COMPUTE DISPATCHES + REVIEW OF THE RULED-OUT IDEAS AGAINST THE PIPELINE (12-23 ~09:15-10:30; user: "start on
       the compute dispatches", then "go through the previously ruled out ideas, to see if they make sense now
       after our other changes").
       COMPUTE DISPATCH CPU, FOCUS PROFILES (boot cd_prof, all three switches; profile_cd_prof_*.txt; rec_boot.ps1
       -Focus now takes several names): DispatchIndirectPass ~10-12% + DispatchDirectPass ~10% of the execution
       thread for ~30k dispatch passes/s (~7 us CPU each). Inside: GetComputeProgram ~10% (FindModule<1> 3.4,
       RefreshCallSource 2.6, FindModule<0> 2.1+ - mostly the known walker waits), PrepareBda->SynchronizeBda
       3.5, RebindBuffers->ObtainBuffer->SynchronizeBuffer 2.4-3, StampWrites+DiagNoteGpuWrite ~1.5 (not a pure
       diag: it queues the unstamped writes), rest < 0.5 each. "SubmitPeriodically 11%" in the first profile
       was symbol folding (the dispatch lambda), its own cost is 0.5%. SAME ANSWER AS 12-22: no single
       wasteful piece. SPLIT-DISPATCH FIXED COSTS per 2 s (78 dispatches, 44k variant): table read 11 + parse
       26, V# index: second read of the table 8.5 + build 29 = ~75 ms = 3.7% of the thread (~1 ms per split
       dispatch). Reuse by comparing the table (memcmp of 5.76 MB ~0.1-0.2 ms) eats most of the gain (~0.9%):
       NOT built. What would pay: ONE read + ONE scan for parse and index together (~1.5%), or a proof the
       table is unchanged without reading it (tracker generation; not designed).
       In this session's light variants only 0.4-3 of ~85-114 passes per dispatch run after the census, yet
       the census wait is 140-400 ms per 2 s (3-5 ms each = GPU backlog in front of pass 0).
       REVIEW, idea by idea (reason then -> now):
       - Census without waiting / split-predict / non-blocking census: (a) the wait moves to the next sync
         point, (b) every extra recorded pass costs 0.1-0.27 ms on the renderer's thread. -> BOTH UNCHANGED
         (pass recording is renderer work; the execution thread is still saturated). Still no.
       - Queue yield / compute-first: one host queue, q0 blocked on a guest wait for q1. -> unchanged. BUT
         the thread split's pause set later DID gain (+14% heavy scenes) with the same idea done by hand-over.
       - THREAD SPLIT BY GUEST QUEUE (parked by the user): fills this queue's GPU waits with the other
         queue's CPU work. Waits are now 31% of the execution thread (25% before the pipeline), so its case
         is STRONGER - but it is exclusive with the pipeline switches today. Combining = two operation
         streams + two execution roles + the recording thread with two streams. Big; needs the user's go.
       - Walk-only look-ahead, look-ahead stage 2: reason was the scan's cost -> GONE, built (resolve thread).
       - BUILD OPTIMIZATION (PGO / ThinLTO / AVX2, ruled out 12-19: hot paths were JIT walkers, driver and
         kernel calls): the walker moved to the resolve thread and the driver calls to the recording thread,
         so compiled C++ is a larger share of the execution thread now. -> RE-TEST RUNNING (kyty_tools\
         pgo_cycle.ps1: pgogen2 / pgo2 / lto2.exe, training with all three switches; hook KYTY_PGO_DUMP is
         now in PipelineCache::DiagFrameEnd, uncommitted at the time of writing).
       - Frame-repeat memo: inputs relocate per frame -> unchanged, dead.
       - Walker speculation, GPU-side descriptor chain (counts on the GPU): wrong values / the wait moves
         -> unchanged.
       - Replay by level (reordering GPU work; froze the PC), dropping conflict barriers, second host queue
         stage 2 (2% of buffers), side copy, render-pass restarts, 0xfb3c wave reduce, readback restriction:
         GPU-side reasons, the pipeline does not touch them -> unchanged. Replay by level stays forbidden.
       - NEVER BUILT, weight changed: readback publish copy off the execution thread (PublishReadback ~6% of
         it, 3.4 the memcpy); game-fault downloads without blocking the execution thread (flush, publish +
         reply as a deferred operation at the tick; ~93 ms / 2 s of waits = 4.6%; "the wait moves" applies).
       WHY "THE WAIT MOVES" (worked out 12-23, a way to size sync-point removals before building them): with
       sync points the frame takes the sum over segments of max(CPU_i, GPU_i); CPU and GPU work per frame
       are equal now (~55 ms each), so the lag never drains between syncs. Removing one sync only helps when
       the two segments it joins are unbalanced in opposite directions; ~20 syncs per frame (3 census, ~9
       walker, ~6 game write faults, ~2 read faults) keep every segment short. All of them gone = up to
       ~55 ms frames (+50%); any single kind gone = little. A trace of (sync kind, CPU time since the last
       sync, wait, GPU busy in the segment) + a small simulator would give the real number per subset.
       *** SYNC TRACE + REPLAY, BUILT 12-23 ~10:00, COMMITTED a1fa32d0 (local): file C:/Dev/kyty_trace_sync_on ->
       C:/Dev/kyty_trace_sync.txt ("G tick submit begin end queue", "W tick begin end kind", "F clock frames";
       kinds via DiagSetWaitKind: census, walker:*, game-write-fault, game-read-fault, other). Record with
       rec_boot.ps1 ... -After kyty_tools\ab_after_synctrace.ps1 (44 s), replay with kyty_tools\sync_sim.py
       <trace> (model in its header). USE THIS BEFORE BUILDING ANYTHING THAT REMOVES A WAIT OR CUTS CPU/GPU.
       FIRST TRACE (kyty_tools\trace_sync_1.txt, 44 s gameplay, 12.67 fps, all three switches; replay of the
       unchanged trace is off by +0.2% = the model holds). Waits 334 ms/s: census 221 (37/s, 6.0 ms each),
       walker 61 (127/s, 0.48 ms), game write faults 37 (83/s, 0.45 ms), read faults 9, other 5. GPU busy 653.
         without census waits            +9.5%      CPU work x 0.75             +13.3%
         without walker waits            +6.5%      CPU work x 0.5              +23.2%
         without game-fault waits        +4.9%      GPU work x 0.75             +11.5%
         without census + walker         +18.0%     GPU work x 0.5              +22.3%
         without census+walker+faults    +43.4%     CPU x 0.5 and GPU x 0.5     +87%
         without any wait                +50.3%     CPU x 0.5, without any wait +200% (38 fps)
       => "the wait moves" in numbers: single kinds give 5-10%, all three together 43% (super-additive). These
       are CEILINGS (a removed wait costs nothing in the model; the 12-22 no-wait census paid 3x the passes
       and came out at -4%). Halving the CPU work alone gives only +23%, halving the GPU work alone +22%:
       neither side alone gets anywhere, and the waits are worth as much as either.
       BUILD OPTIMIZATION RE-TEST (same day; kyty_tools\pgo_cycle.ps1, pgo_bench.ps1; bench_exe.ps1 now
       verifies the installed binary - one boot of round 2 probably ran the OLD binary after a failed copy):
       per-call numbers, variant in brackets:        thread cpu/lookup   draw materialize   cpu ms/frame
         base (pipe_s2c)  r1 [62k] / r2 [97k]          8.2 / 8.1 us         1.48 / 1.48       52.1 / 52.8
         ThinLTO + AVX2 (lto2)  r1 [43k]               7.0                  1.32              47.7
         PGO + ThinLTO + AVX2 (pgo2) r1 [21k]          7.0                  1.32              46.1
         ThinLTO, no AVX2 (ltob) r2 [44k]              8.2                  1.39              51.7
         "lto2" r2 [44k] (binary uncertain)            7.7                  1.41              48.8
       => PGO adds nothing over ThinLTO+AVX2 (dropped); LTO+AVX2 looks like -6 to -15% execution-thread CPU,
       LTO without AVX2 like nothing. ROUND 3 (binary verified each boot): lto2 7.6 us [21k] and 7.7 [64k],
       draw materialize 1.40 / 1.45; base 8.3 [62k], 1.46; ltob 7.5 [44k], 1.39. SAME VARIANT (62-64k): base
       8.2-8.3 vs lto2 7.7 = -6.5%. VERDICT: ThinLTO (+AVX2) = about -6% execution-thread CPU (round 1's 7.0
       was optimistic) = ~+3% fps by the replay; PGO nothing on top. NOT ADOPTED in the main build
       (_Build\windows is still /O2 /Ob2: a ThinLTO link on every incremental build slows my loop, AVX2
       raises the CPU requirement) - put to the user as a small, real gain; binaries exe\lto2.exe (HEAD
       2cf14215 + hook), build dirs _Build\windows_lto / _ltob / _pgo / _pgogen (mine, can be deleted).
       STATE 12-23 ~11:10: HEAD a1fa32d0 local (fork = fd42ec33; unpushed: 2cf14215, a1fa32d0); installed
       exe = HEAD (exe\trace1.exe); emulator stopped, no switch files, GPU clock 2850.
       OPEN DECISION PUT TO THE USER: (A) the wait-removal program (census + walker + game faults: +43%
       ceiling, three mechanisms; game faults = the exact, mechanical one; walker = GPU-side descriptor
       chain, 4 sub-mechanisms; census = cheap pass recording + prediction or all passes), or (B) thread
       split x pipeline (exact; +14% measured before the pipeline; each guest queue needs its own decode ->
       execute chain + the split's renderer hand-over + two recorded streams).
       *** USER 12-23 ~11:15: "No, start on A" (= the WAIT-REMOVAL PROGRAM, not the thread split) and "Will this
       resolve 'the wait moves'? By removing all waits?" -> answered yes: with all three kinds gone the replay
       leaves 34-62 ms/s of waits; the frame is then bounded by max(CPU, GPU) ~55 ms.
       ORDER (replay pairs, trace_sync_1): faults alone +4.9, census + faults +17.5, walker + faults +12.6,
       census + walker +18.0, all three +43.4 -> any order works, the last one closes most.
       STEP 1 = GAME-FAULT DOWNLOADS WITHOUT BLOCKING THE EXECUTION THREAD ("fault nesting"), BUILT 12-23
       ~11:00-11:40 (patch scripts dw\faultnest.py, faultnest2.py + small edits; exes nest1..nest4;
       UNCOMMITTED while its A/B runs). DESIGN: reuse of the thread split's stage 3c protocol (window clean in
       the books when the copy is recorded, bytes published later, askers first get the bytes), with the
       SAME thread doing the other work: in ReadMemory's remote fault (t_nest_allowed) DownloadBufferMemory
       <sync>: DeferPriorityOperation(sets copy_done) + Flush, g_nested_download {window, complete()},
       GuestGpu::ExecuteWhile(waiting, before_commands) runs the following operations (only from
       RunUrgentCommands at the loop top: CanExecuteWhileWaiting; never nested twice), then complete() =
       Wait + WaitPriorityOperations + publish; t_download_handed = true -> SettleDownloaded as in the split,
       write faults re-checked (GPU wrote the window meanwhile -> download again keeping the thread).
       WaitOtherDownload: an asker inside the nested operations completes the outer download itself;
       SettleOtherDownload settles via g_nested_settle; TryFastReadFault keeps off the window.
       Inside ExecuteWhile: commands from other threads keep running between operations (first version did
       NOT: game threads waited 5.3 s per 2 s instead of ~0.3) - before them before_commands() publishes the
       outer copy if it is done (a later readback publish must not be overwritten by it); the loop stops in
       front of a dispatch whose shader waited for a census before (RenderExecutor::DispatchWaits, set in
       RunSplitPasses), else the fault would stay open for 5-6 ms. Switch: file C:/Dev/kyty_faultnest_off.
       Diag "[diag] fault downloads 2s". ALSO: the per-byte "bytes the GPU changed" diag in the sync
       download's publish is opt-in now (file C:/Dev/kyty_diag_downloads; it was 1.9% self time).
       RESULTS SO FAR: title clean x2, gameplay clean, picture correct; trace on/off in one session:
       execution-thread fault waits 49 -> 12 ms/s, fault latency per fault 0.22 -> 0.20 ms (not worse).
       Alternating A/B (4 x 12 s, nest3): waits 339 -> 306 ms/s BUT fps 12.49 off vs 12.56 on: CPU per frame
       50.3 -> 52.3 ms = my completion poll (MasterSemaphore::Refresh before every nested operation = a driver
       call). Replaced by the copy_done flag (nest4, A/B running). LESSON: getSemaphoreCounterValue is not
       free on this driver - never poll it per operation.
       STEP 1 FINAL, COMMITTED 5716111d (local) 12-23 ~12:00: with the flag instead of the poll (nest5.exe), A B B A
       x 2 (kyty_tools\ab_abba.ps1 = drift-cancelling order; absplit_ops.py = numbers PER OPERATION, which do
       not depend on the scene - USE THESE TWO for every same-session A/B from now on): execution-thread time
       per operation 10.26 us on vs 10.92 off (one off round with a hitch left out) = -6%, fps 12.88 vs 11.99.
       The replay had said +5%. Redos (page written again by a nested operation) are ~0 per 2 s; the memory
       of such pages (g_nest_redo_pages) is in but hardly used. Default ON inside the pipeline, off file above.
       My earlier guess "extra downloads = redos" was WRONG (the on/off rounds simply differed in scene).
       STEP 2 = CENSUS, started 12-23 ~12:05: the 12-22 patch re-applied on 5716111d (one conflict, resolved;
       + ForgetDispatchWaits, + a timer of the predicted passes' recording), exe nowait2.exe, switch file
       C:/Dev/kyty_splitnowait_on (run time, present = on), scripts run_nowait.ps1 / ab_after_nowait.ps1.
       STEP 2 RESULT 12-23 ~12:25 (UNCOMMITTED in the tree; title clean, gameplay clean): A B B A x 2, per
       operation: waiting for the census 10.40 us vs NO-WAIT 9.68 us = -7.0% (fps 12.17 -> 12.93); CPU per
       operation unchanged (7.17 vs 7.13), wait 3.23 -> 2.55. => THE 12-22 "-4%" IS NOW "+7%" (driver work
       is on the recording thread, fault waits are gone). Passes recorded 11-14 per dispatch, 0.09 ms each
       (95 ms / 2 s); MISSES 0-3 per 2 s (1 function each) = a material newly in view is not shaded in that
       dispatch (its pixels keep the target's old content for one frame) -> INEXACT: THE USER'S DECISION,
       stays a run-time opt-in (C:/Dev/kyty_splitnowait_on) until then.
       AND THE WAIT MOVED TO THE WALKER, as the replay said: trace with no-wait on (trace_sync_nowait_on.txt):
       waits 266 ms/s = walker:flat+desc4 233 ms/s in 509/s. ONE READER: 0x0f28200e45df66db (q1 plain compute,
       ~8100 dispatches / 2 s, the third of the per-object chain 0xd500 -> 0xfb3c -> 0x0f28): 918 waits /
       2 s = 458 ms, 1095 pending loads of which 3 DIFFER from the unsynchronized value; writer of the
       pending bytes = 0xfb3ca6c727da6121 (905 flushes). Before, these loads were ready because the census
       wait had let the GPU catch up. Replay of that trace: without walker waits +23.6%, all waits +42.8%.
       => next = make 0x0f28's load not wait: what it reads (which V# field), what 0xfb3c really writes of
       that struct (exact store offsets vs the whole written binding), boot reader1 with KYTY_DIAG_READER.
       STEP 2 COMMITTED 44e9f4e9 (local, opt-in, 12-23 ~12:50). STATE: HEAD 44e9f4e9; fork = fd42ec33; unpushed:
       2cf14215, a1fa32d0, 5716111d, 44e9f4e9; installed exe = HEAD (exe\nowait2.exe); machine clean.
       *** USER DECISION 12-23 ~13:00: "i accept the no-wait census for now, but keep a note of it, to maybe later
       change it. now, continue with step 3". => the no-wait census is IN USE (to become the default with
       the pipeline); it is INEXACT ON PURPOSE AND ON LOAN: a material newly in view can be one frame late
       (0-3 dispatches per 2 s miss one function). TO REVISIT LATER (the user asked for the note): options =
       (a) wait only for the frame's first split dispatch and predict the other two from its census (measure
       first whether the three programs of a frame use the same functions), (b) a longer memory than 512
       censuses once a recorded pass is cheaper than 0.09 ms, (c) back to waiting (file switch). Mention it
       whenever rendering artefacts on materials are discussed.
       STEP 3 = THE WALKER, ANALYSED 12-23 ~12:45 (boot reader1, KYTY_DIAG_READER=0f28...,fb3c...; log
       bench_log_reader.txt): 0x0f28's waiting load = ONE dword at S+0x50 of the per-object 256-byte struct S
       (user data dword 0-1 = S); the value is a BYTE OFFSET (0x278..0x70a10) that forms buffer 0's V# base
       (S+0x100+offset, size 4, stride 4, READ ONLY, extent 4): one 4-byte read at a GPU-chosen address.
       0xfb3c's buffer 6 = W, base S, size 256, extent 176 -> it writes [S, S+176) which covers +0x50, so the
       load is pending after every 0xfb3c although the value almost never changes.
       THE EXACT FIX = "RUN-TIME BUFFER": compile that buffer access by address (the translator HAS the
       emitter path: ResourceKind::IndirectBuffer, PrepareIndirectBuffer / LoadIndirectBuffer /
       LoadBdaDword with the V# as shader values and the bounds checked in the shader) and give the shader
       the loaded dword through the existing GPU fill of flat SRT dwords (gpu_fills, today only for
       UseFlat-only loads). MISSING: a planner in ResourceTracking that leaves a GetBufferResource handle
       with run-time V# words WITHOUT the candidate machinery of indirect descriptors (TryMakeIndirectBuffer
       is for table-selected V#s), the program marked as reading by address (uses_dma -> PrepareBda), and a
       learned per-(shader, first_use_pc) hint that asks for it (the walker met pending bytes for that
       source N times) + retranslation. Covers the read-only readers 0x0f28 (offset), 0xf733 (pointer),
       0xd18a (counter block); 0xcb9a (count of a RW buffer) needs by-address WRITES + write tracking;
       0x4aea / 0x087a are CONDITIONS (which descriptors are live) = another mechanism. NOT STARTED.
       To size "0x0f28 alone": tag walker waits with the reader's hash in the trace (not done).
       STEP 3 BUILT 12-23 ~13:20 (patch script dw\rtbuf.py; exes rtbuf1/rtbuf2; UNCOMMITTED while testing; script
       kyty_tools\run_rtbuf.ps1 = build + title + gameplay with trace). SMALLER THAN FEARED: Tracker::Collect
       already turns a buffer load whose V# is not a CPU-trackable value into ResourceKind::IndirectBuffer.
       So: ResourceTracking: RequestRuntimeBuffer(hash, first_use_pc) / RuntimeBufferKey(hash) (global, mutex);
       Tracker::PlanRuntimeBuffers marks the GetBufferResource handles of a requested buffer (all handles
       with the same four words; only if every access is a load the by-address path supports) and Collect
       sets their loads to IndirectBuffer without interning a descriptor source -> the walker's load becomes
       flat-only -> the existing GPU fill of flat dwords takes it (no wait). SrtWalker: LoadSite::sources
       (descriptor sources a load feeds, from ClassifyLoads), NoteDescriptorWait in SlowLoadSynchronized's
       pending branch: 32 waits at one load of a compute program (plain = kind 4, or linked non-split = kind
       2) -> request for its read-only buffers with that source. PipelineCache::GetProgram: compute lookup
       key hash ^= RuntimeBufferKey -> the shader with requests is ANOTHER cache entry (fresh translation;
       nothing replaced in place; the shader store keeps both; requests are re-learned every boot - not
       persisted yet). Off: file C:/Dev/kyty_rtbuf_off (stops new requests). Log lines "[rtbuf] ...".
       Also in this build: no-wait census = default with the pipeline (off file C:/Dev/kyty_splitnowait_off).
       RESULT rtbuf1 (plain programs only): clean (title + gameplay, 0 errors); 0x0f28 (pc 148, 2 handles),
       0x7827 (pc 1056), 0x1877 (pc 408) read by address; 0x0f28: 918 -> 0 waits per 2 s. AND THE WAIT MOVED
       to the next shader of the per-object chain: 0xa19405f3da6f63be ("other linked", uses 3, 1732 waits =
       608 ms per 2 s, 0 differ). rtbuf2 = learning extended to linked programs (running).
       REFUSED so far (written buffers: by-address STORES are not built): 0xcb9a pc 356 RW, 0xd18a pc 1400 W,
       0xf733 pc 92 W, 0x7827 pc 320 RW, 0x1877 pc 356 W - each ~1 wait per frame; plus the two condition
       readers 0x4aea / 0x087a. Those ~6 sync points per frame will absorb the lag once the chain is done.
       RESULT rtbuf2 (linked programs too; clean): 0xa194 pc 76 + pc 140 and 0xef6b (7 buffers, 12 handles each,
       one retranslation per request - batch them some day) read by address. 0xa194 STILL waits 1507x / 2 s:
       its buffer 3 (pc 644, W, stride 64, extent 60) has base and record count from the same GPU-written
       header. Learning is now only on with the pipeline (SrtWalkerEnableRuntimeBuffers, graphicsRun.cpp).
       THE PARTICLE-LIKE CHAIN (boots reader1/reader2): per object a 256-byte header S (in the game's heap,
       0x12xxxxxxxx) + its arrays in the ~64-128 KB after it; 0xd500 writes S (incl. thread counts), 0xfb3c
       writes [S, S+176) (buffer 6 W) and arrays, 0x0f28 reads one dword at S+0x100+[S+0x50], 0xa194 reads
       arrays at S+[..] with counts from S and WRITES buffer 3 = S+0x3F00.. x count. The header fields the
       CPU needs (offsets, counts) hardly ever change (0 of 1507, 3 of 1095 differ).
       BY-ADDRESS STORES are not in the emitter (IndirectBuffer = loads only) and, worse, a store to a
       GPU-chosen address cannot be tracked exactly on the CPU (pages must be protected BEFORE the write:
       needs a bound). NOT the way.
       BEING CHECKED INSTEAD (exact, CPU side only): do the writers store to those header fields at all? If
       0xfb3c / 0xd500 store at constant offsets that leave +0x50 / +0x78.. out, marking only the bytes a
       binding can really write (per-buffer list of constant store ranges instead of the whole range) keeps
       those dwords clean -> no wait. Diag added: "[diag] store <hash> pc .. displacement / index / offset"
       (KYTY_DIAG_READER; needs a boot WITHOUT the shader cache: kyty_tools\run_stores.ps1 ->
       bench_log_stores.txt).
       STORE LIST 12-23 ~13:40 (bench_log_stores.txt): 0xfb3c buffer 6 (header S) stores ONLY bytes [152, 176)
       (index 0, constant) - BUT its buffer 1 = [S, S+45184) RW, stride 64, stores with VARIABLE index and
       offset -> the header cannot be proven untouched on the CPU side. "Mark only the bytes really
       written" = DEAD for this chain. 0xa194 buffer 3 stores displacement 0..60 of record[variable].
       ANOMALY 12-23 13:10-13:45, NOT REPRODUCED: right after the no-shader-cache title boot (run_stores) a
       gameplay boot never reached gameplay in 25 min (no log kept; rec_boot.ps1 now copies the log to
       bench_log_<tag>_timeout.txt) and the next one ran at 3.8 fps with the predicted split passes taking
       4 ms each (0.09 normal; "split dispatch: get program 176 ms" = passes being translated/compiled).
       The boot after that (rtchk) was normal: 11.35 fps, passes 0.075 ms. Suspect: the driver pipeline cache
       (575 MB, rewritten whole) or pass modules recompiling after the no-cache boot. Watch for it.
       RUN-TIME BUFFERS MADE OPT-IN (file C:/Dev/kyty_rtbuf_on, with the pipeline): alone no gain - after
       0x0f28 the same wait sits on 0xa194 (1342 waits = 584 ms per 2 s in rtchk; per-op thread time 11.2 us
       = cpu 7.2 + wait 4.0). Off/on pair of boots running (run_rtbuf_ab.ps1, exe rtbuf4).
       WHAT THE WRITTEN BUFFERS NEED (0xa194 pc 644, then cb9a / d18a / f733 / 7827 / 1877) - TWO WAYS:
       W1 "guarded prediction": the walk takes the stale guest value without waiting, binds as today, the
         shader compares the assumed dwords with the real ones (GPU-filled flat slots) and does nothing +
         raises a flag when they differ; the CPU reads the flag later and takes the waiting path for that
         object next time. INEXACT when a header changes (that dispatch is lost for a frame); only for
         readers whose values rarely differ (a194 0/1507, 0x0f28 3/1095, d18a, 4aea; NOT cb9a 25/25, 087a).
       W2 "bound + run-time window": the buffer stays a bound buffer over a CPU-known superset (anchor S
         from user data + the largest recent binding that began at S), tracked-written; the shader adds the
         GPU offset and checks the GPU count. Exact while the superset holds (a violation is detectable);
         needs tracking + emitter + materialization + binding changes = days, high risk.
       NOT BUILT; the user's call (W1 is a second inexact mechanism next to the census).
       *** USER DECISION 12-23 ~15:05: "build the guarded prediction, keep a note of it" => W1 IS BEING BUILT. It is
       the SECOND INEXACT MECHANISM ON LOAN (next to the no-wait census): when a predicted header value turns
       out wrong, that object's dispatch does nothing for that frame (the GPU check cancels it) and the CPU
       re-synchronizes the object afterwards. TO REVISIT LATER with the census note: the exact alternative is
       W2 (bound + run-time window). Mention it whenever particle / effect glitches are discussed.
       W1 BUILD LOG 12-23 ~15:10-16:00 (patch script dw\predict.py + edits; exes predict1..3; UNCOMMITTED):
       - Walker (SrtWalker.cpp): g_predict_sites (program, load) learn over PredictLearnWaits waits; TryPredictLoad
         in SlowLoadSynchronized answers a pending load with guest memory's value, listed in t_predictions
         (max 4 per walk, tag -> g_prediction_ring); MaterializeImpl: SrtWalkerAllowPredictions(compute only),
         snapshot.predictions (LoadPrediction {address, value, tag}, ResourceSnapshot.h).
       - GPU check WITHOUT touching game shaders: shaders\gpu_dispatch_guard.comp (push constants 112 bytes:
         groups, source, report, checks, limit, direct, address[4], assumed[4], tag[4]) = one invocation before
         the dispatch: reads the real dwords, writes the dispatch's group counts to m_guard_ring (zeros on a
         mismatch + {tag, assumed, actual} into m_guard_report); the dispatch becomes vkCmdDispatchIndirect
         from that slot. RenderExecutor::RecordDispatchGuard; DispatchDirectPass / DispatchIndirectPass call
         it before RebindBuffers; a guarded dispatch is not batched and takes no CPU shortcut (fill/clear).
         The report is read (no wait) whenever a check is recorded -> SrtWalkerNoteMisprediction.
       - BUG 1 (mine): device address of the args buffer taken BEFORE obtaining the predictions' buffers,
         which can merge cache buffers -> stale address. Fixed: obtain all once, then take the addresses.
       - RUN predict1 (title): DEVICE LOST after 5 predicted loads (PC fine). RUN predict2 (with the [diag]
         KYTY_DIAG_GUARD_LIMIT=1 safeguard + "[diag] guarded dispatch #n" log): the check WORKS (0xcb9a: GPU
         found 0x1a52 where 1 was assumed, dispatches cancelled) but then EXIT "BufferCache: invalid buffer
         discovery request" and 0 fps. CAUSE = MY PREDICTOR: "0 of 32 waits differed" held only while the
         title loaded (0xcb9a's count changes every frame afterwards), and for 0xf733 guest memory held 0x2fa
         where the GPU writes a pointer -> the HOST prepared bindings from garbage. A wrong prediction is
         cancelled on the GPU, but the CPU side already acted on the value: IT MUST BE A PLAUSIBLE ONE.
       - FIX (predict3): only an address whose last SYNCHRONIZED load read the value guest memory still holds
         is predicted (g_verified), PredictLearnWaits 32 -> 256, PredictWrongLimit = 4 wrong predictions and
         the site waits again; a wrong prediction erases g_verified[address] (next load waits = resync).
       - RUN predict3 (rtbuf off): title CLEAN (870 loads / 2 s predicted, 0 wrong), gameplay CLEAN (700-3000
         predicted / 2 s, 0 wrong, 7 sites: d18a x3, f733 x2, 4aea, a194 "uses 9"); but 0x0f28 was refused
         (52 of 256 differed while objects spawned) and still waited 781x / 2 s; thread 9.73 us per op.
       - predict4: learning judged only on loads that WOULD have been predicted (address verified + guest
         memory unchanged): site.checked / site.differ; and run-time buffers default on. => DEVICE LOST at the
         title (bench_log_predict4_title_devicelost.txt): right after 0x78272daf629b667c (the shader of the
         old GPU hangs) got its pc-1056 buffer read by address, one walker wait took 12.7 s, then the loss.
         !!! RUN-TIME BUFFERS ARE NOT SAFE AS BUILT: a bound buffer is made present and current when bound; a
         by-address read relies on the memory already being in a cache buffer (BDA table) - nothing ensures
         it. They ran clean ~8 boots before, so it is intermittent. BACK TO OPT-IN (kyty_rtbuf_on); do not
         turn on by default without a residency guarantee (e.g. still bind the predicted range).
       - predict5: rtbuf opt-in; a site may predict with up to 1% wrong among >= 64 checked loads; demotion =
         >= 4 wrong AND > 2% of its predictions. Goal: 0x0f28 predicted too, then 0xa194's loads learn.
       - RUN predict5 (12-23 ~14:50, title): THE GAME STALLED (no error: all queues empty, no flips, GPU idle)
         right after the 0xf733 / 0xd18a sites began predicting; "0 found wrong" printed, but the report is only
         read when the next check is recorded and none was. With predict2 (0xcb9a's dispatches cancelled, then
         0 fps) this says: A CANCELLED DISPATCH IS NOT "ONE FRAME LATE" - the game (or later GPU work) can
         depend on its effect and stops. => W1 AS BUILT ("cancel on mismatch") IS NOT USABLE. It needs the
         cancelled dispatch to RUN AFTER ALL: the host keeps each guarded dispatch (operation + copies of its
         register snapshots, ~3.4 KB) and re-executes it, synchronized, when the report names it - late and
         out of order (cf. the ban on reordering GPU work), also the report must be polled every few
         operations, and linked programs with several passes need care (a pass whose check held would run
         twice). NOT BUILT. Runs so far: predict3 clean (title + 2 min gameplay), predict1/2/4/5 failed.
         WORK IN PROGRESS SAVED, NOT COMMITTED: kyty_tools\patches\guarded_prediction_w1_2026-12-23_STALLS_
         GAME.diff (+ gpu_dispatch_guard.comp.2026-12-23, an untracked file); the tree still holds it.
         Installed exe put back to HEAD e1c555d9 (exe\rtbuf4.exe) so nothing with W1 is installed.
       - USER 12-23 (after the stall report): "no, go on and make it work. We need this waits to be gone".
       - CORRECTION of the predict5 reading: its stall came 6 s AFTER the last predicted load, at the title's
         scene change, no mismatch reported until then (predict3 passed the same point). Either a cancelled
         dispatch whose report was never read, or unrelated - not proven.
       - predict6 = RE-RUN BUILT (uncommitted; patch script scratchpad\dw\rerun.py):
         * gpu_dispatch_guard.comp reports {tag, assumed, actual, guard<<2|kind}; RenderExecutor::GuardCount /
           GuardReportPending / GuardFailures (report read by the execution thread before EVERY operation).
         * GuestGpu::KeepGuardedDispatch (ring of 2048: processor, kind, args, COPIES of Context/UserConfig/
           Shader), HandleGuardReport (failed checks -> their kept dispatches run again in order, with
           SrtWalkerForbidPredictions(true), end_draw_window before and after), NoteGuardedTickDone (the
           first check of a host tick defers a priority operation that wakes an idle execution thread).
         * no predictions in function passes of split dispatches (DiagMaterializeKind()==1).
         RESULT predict6: title CLEAN (16 sites, 17,700 loads / 2 s answered, 25 wrong, 21 re-runs, no stall);
         gameplay reached, 0x0f28 (3 sites) and 0xa194 (4+ sites) predicted, 12-14k loads / 2 s answered,
         ~10 wrong / 2 s all re-run. BUT (1) waiting did NOT fall: 424-449 ms/s on the GPU (was ~265): one
         0xa194 load per walk still waited (847x / 2 s: the 5th prediction of a walk, limit was 4) and 0x0f28's
         47 waits after mismatches cost 8.6 ms each (a wait on the "current" tick = flush + whole GPU backlog):
         THE WAIT MOVES AGAIN - as long as any wait is left per frame it absorbs the lag. (2) GPU HANG ->
         device lost ~100 s into gameplay (during the first on->off switch of the A B B A rounds, new shaders
         compiling = content change; last window: 13 predicted, 13 wrong, 13 re-runs; a 12.7 s wait; 105
         buffers stuck). Log bench_log_predict6_game_fatal.txt. Cause not known: late re-run with stale
         registers/SRT, or dependents of a cancelled dispatch reading uninitialized memory (0x7827 was
         waiting with "0 -> 0x8b" differences in that window).
       - predict7: MaxLoadPredictions 16 (push constants 248 B: address[16], assumed[16], first tag, guard),
         breadcrumbs mark guarded (b bit 63) and re-run (bit 62) dispatches; run with KYTY_BREADCRUMBS=1
         (VK_AMD_buffer_marker: prints the dispatch that started and did not finish at a device loss).
         run_predict2.ps1 -Name x -Limit -Crumbs.
       - RESULT predict7 (title, KYTY_BREADCRUMBS=1): DEVICE LOST at the title's scene change, and the
         breadcrumbs NAME THE HUNG DISPATCH: "#67517 dispatch-indirect 0x8c003955a9a218ba ... (0,0,0)" = a PLAIN
         (not guarded, not re-run) indirect dispatch with its counts on the GPU. Just before: 0xcb9ae72eee6f8215
         (the "count" shader) mispredicted 11x in a row (GPU had 0xac9 at 0x11871ed400, 1 assumed) -> its
         dispatches did nothing -> 0x8c00 took counts nobody had written -> hang.
         !!! VERDICT ON W1 (cancel on mismatch, with or without late re-run): NOT USABLE. A cancelled dispatch
         leaves memory unwritten that LATER GPU work depends on, and that work executes on the GPU long before
         the CPU can react; garbage counts / loops hang this GPU. Making it safe = cancelling and re-running
         every later compute dispatch too (rollback), a hiccup per mismatch, not worth building. DO NOT
         RETRY cancel-based speculation. (The check + report + wake + re-run code is kept as a patch:
         kyty_tools\patches\guarded_prediction_w1_rerun_2026-12-23_DEPENDENT_DISPATCH_HANGS.diff, shader
         gpu_dispatch_guard.comp.rerun.2026-12-23.)
       - CORRECTION: the predict4 hang was blamed on the run-time buffers ("read by address"). That run also
         had W1 active at the same scene change, so it was most likely this same W1 failure. By-address reads
         go through the BDA page table and a page without a buffer reads as zero (LoadBdaDword): they cannot
         fault. Their real limit: memory that is not resident / not current reads zero or old data.
       - ALSO LEARNED: with ~14k loads / 2 s predicted the waiting time still did not fall (see predict6):
         every wait has to go, a few left absorb the whole backlog.
       - NEXT = W2 (EXACT, nothing is ever cancelled): the SHADER takes the descriptor values from GPU memory
         itself (ResourceKind::IndirectBuffer path, PrepareIndirectBuffer / LoadBdaDword), the CPU binds a
         CPU-known SUPERSET of the memory only to make it resident/current and to track writes. Needed:
         (1) stores through the BDA path for written buffers (0xa194 buffer 3), (2) a superset rule per buffer
         (anchor = address of the loads that form the V#; bounds learned from synchronized walks: the object
         block after the header S), (3) a GPU-side report (no cancel) if an access leaves the superset.
         First: measure the relation (load address, V# base, size) for 0xa194 / 0x0f28 / 0xcb9a / 0xd18a / 0xf733.
       - MEASURED 12-23 (commit after e1c555d9, [diag] KYTY_DIAG_WINDOW, run_window.ps1 / window_sum.py, whole
         boot incl. scene changes): written buffers with a GPU-made V#: 0xa194 pc 644 (3.09 M bindings),
         0xcb9a pc 356, 0xd18a pc 1400, 0xf733 pc 92, 0x7827 pc 320: EVERY PAGE WAS ALREADY IN A CACHE BUFFER
         before the binding (0 missing of 16.4 M pages) => a store by address (BDA page table) is never dropped.
         Marked GPU-written before the binding: a194 50%, cb9a 100%, d18a 3%, f733 0.2%, 7827 49% => the
         CPU-side mark is NOT redundant (without it a CPU write to such a page would upload over the GPU's data).
         a194's stores: StoreBufferU32x3 / x4, indexed, displacement 0..48 (bench_log_stores.txt).
         Replay (sync_whatif.py): walker waits 10% left = +16.6%, 5% = +19%, 2% = +21%, 0 = +23%; and no waits
         at all = +42%.
       - DESIGN "BY-ADDRESS WINDOW" (replaces W1; exact on the GPU, nothing cancelled):
         * the buffer STAYS a plan resource (the CPU binds/marks the range its walker computes), but every
           access of it in the shader goes through the IndirectBuffer path with the V# words the shader has
           (flat table) -> if the CPU's V# is old, the GPU still reads/writes the right memory.
         * STAGE 1 (exact, still waits): Tracker "window handles" (written allowed: SupportsIndirectBufferStore),
           handle NOT patched (the emitter needs its 4 words), MemoryInfo kind IndirectBuffer + window flag,
           BufferResource.by_address (live, track_writes off), emitter StoreIndirectBuffer (BDA store with the
           bounds checks of the load path), request for written buffers behind C:/Dev/kyty_rtbufw_on.
         * STAGE 2 (no wait): a load whose uses are flat + descriptor of by-address buffers only: flat slots
           become GPU fills (SrtWalkerDeferToGpu's list), the CPU takes the last verified value (W1's
           g_verified predictor, first sight of an address still waits). No check needed for GPU correctness.
         * STAGE 3 (keeps the CPU's value fresh): check-only GPU step (W1's guard without counts) or a
           readback ring -> on a difference the address is synchronized at its next load.
         * NOT covered: loads used as conditions (0x087a, 0x4aea, 0x74a3) and pointers: they keep waiting
           (~1-2 per frame).
       - STAGE 1 BUILT (uncommitted, patch script scratchpad\dw\window1.py + Serialize.h field lists; switch
         files kyty_rtbuf_on + kyty_rtbufw_on): window2 title + gameplay CLEAN, picture correct; all six written
         buffers "read and written by address (and stay bound)". NOTE the shader store is keyed by the exe's
         write time (BuildStamp): a new build always retranslates, so new fields in MemoryInfo / BufferResource
         are fine but must be listed in ir/Serialize.h (KYTY_IO_FIELDS).
         Slow in that run (8.2 fps, GPU 88 ms/frame, a194 waits 0.9 ms each) - breadcrumbs were on, and every
         by-address dispatch gets a GPU fill = copy + 2 full barriers (BufferCache::CopyGpuDwords). NOT YET
         SEPARATED (the 3-way comparison was lost: the user clicked into the emulator, the boot sat in the
         menu; I misread the log as gameplay - "split passes > 0" is NOT a gameplay indicator, look at the
         screenshot).
       - STAGE 2 BUILT (SrtWalker.cpp: WindowSiteFlat, g_window_verified, file kyty_window_nowait_on) AND
         FAILED AT THE TITLE: device lost at the scene change, breadcrumb again "#.. dispatch-indirect
         0x8c003955a9a218ba". CAUSE (from the sync-mode stats): the HOST's range matters after all. With an old
         V# the host binds (uploads pending CPU pages for, and marks) too small a range; the shader writes the
         rest by address; a later binding of that memory then UPLOADS THE CPU's PENDING PAGE OVER THE GPU's
         DATA -> 0x8c00 reads garbage counts. And 0xcb9a's count changes EVERY frame in gameplay (23 of 26
         differ; constant 1 at the title until the scene change), 0x7827's guest value is always 0, 0xf733
         differs half the time: "last synchronized value" is useless for them. Only 0xa194 / 0xd18a / 0x0f28
         are stable (0 differ), and stability at the title did not protect 0xcb9a.
         => a no-wait load is only safe if the host needs NO range for that buffer: i.e. its memory is always
         inside a range that ANOTHER program bound as written shortly before (that binding uploads and marks).
         Being measured (KYTY_DIAG_WINDOW extended: covered by an earlier written binding? CPU changes pending?).
       - MEASURED (window4, sync mode, whole boot): range inside an earlier WRITTEN binding of another program:
         a194 99.95% (by 0xe91b367da1c4d456), cb9a 100% (by 0xa1a595bc953e5551), f733 89%, 7827 71%, d18a 0.04%;
         CPU changes pending in the range before the binding: a194 9 of 1.7 M, all others 0. => the "upload
         clobbers the unbound tail" explanation of the stage-2 title hang is NOT confirmed for cb9a; the hang's
         cause is open (suspects d18a, f733; test one shader at a time with KYTY_WINDOW_NOWAIT_ONLY=<hash>).
       - USER 12-23 ~16:35: "pause for now, i will tell you when to continue". Stopped run window5
         (run_window3.ps1 -Name window5 -Only a19405f3da6f63be) after: title CLEAN with the filter (but it
         printed ~21k no-wait loads / 2 s at the title - check that the filter really limits to a194), and the
         "off" gameplay boot (12.63 fps, 10.25 us/op). Boots r / rw / nowait NOT run. TO RESUME: rerun
         run_window3.ps1 -Name window6 -Only a19405f3da6f63be (4 gameplay boots), then the title shaders one
         by one. Tree: stage 1 + stage 2 + filter + extended diag UNCOMMITTED on 7ab1a0cf; installed exe = that
         tree (all new paths off without their switch files).
       - RESUMED 12-23 ~19:00, RUN window6 (run_window3.ps1 -Name window6 -Only a19405f3da6f63be; logs
         bench_log_window6_{title,off,r,rw,nowait}_full.txt). THE FILTER WORKS (the 21k at the title are a194's
         own loads in the title's 3D scene; only 3 of ~76k still waited). Per op, last 12 windows:
           off    12.78 fps  9.99 us = cpu 6.98 + wait 3.01, gpu 7.48; 0x0f28 1168 waits 397 ms / 2 s
           r      10.88 fps 11.64 us = cpu 8.04 + wait 3.61, gpu 7.91; 0xa194 1506 waits 592 ms (0x0f28: 1)
           rw     11.03 fps 11.51 us = cpu 7.87 + wait 3.64, gpu 7.88; 0xa194 1533 waits 572 ms (stage 1 exact)
           nowait  FATAL after ~40 s of gameplay: "BufferCache: invalid buffer discovery request" 0x447897db41d2
                  size 0x1269300 (EMULATOR EXIT, NOT a GPU hang), stack = RenderExecutor::FindBuffers <
                  DispatchIndirectPass < RunSplitPasses (a split pass bound a V# of garbage); before it a194
                  did not wait for 12-15k loads / 2 s AND THE WAIT MOVED TO 0xfb3c (1108-1267 waits, 590-710 ms).
         CAUTION ON THE r/rw vs off NUMBERS: the boots were NOT in the same scene state (draw calls 61k vs 93k
         per 2 s, image heap 21k vs 53k elements) -> "by address is 14% slower" is NOT established; compare
         inside one boot. One real cost seen: GPU fills 59 -> ~9400 CopyGpuDwords / 2 s (copy + 2 full
         barriers each) and compute batches 4601 -> 10076 for fewer dispatches.
         WHAT IT MEANS (mine): (1) the walker waits are ONE ROUNDTRIP PER BATCH of the per-object chain
         (d500 -> fb3c -> 0f28 -> a194, ~40 batches a frame, 0.35-0.5 ms each); taking one shader out only
         moves the roundtrip to the next -> the WHOLE chain must stop waiting before anything is gained.
         (2) STAGE 2 AS BUILT IS UNSOUND, not just unlucky: with no wait nothing ever downloads the header
         again, so "verified == stale guest value" stays true for ever while the GPU's value drifts (a194's
         record counts DO change: 2-5 of ~1500 loads per 2 s differ, 0x21 -> 0x24 etc.). The host then binds
         and marks an OLD range, the shader writes the TRUE range by address, the excess is untracked ->
         a CPU-side reader (another walk) gets stale/garbage memory -> the EXIT above (and likely the title
         hang: cb9a's count 1 -> 0xac9). DO NOT enable no-wait for more shaders on this basis.
         (3) Checked the notes: "mark only the bytes really written" was already DEAD (12-23 13:40, fb3c's
         buffer 1 stores with variable index). Do not redo.
         NEXT IDEA (not built): the host must not need the range. Pieces that exist: the write-tracking bitmap
         is GLOBAL by guest page (m_write_track, 1 bit per 4 KB over 2^40; shader gets its address in
         shader_data[layout.write_track_dword]) and lazy protection scans it at completion signals
         (m_lazy_pending / RecordLazyScan / ProtectWrittenFromBits) = GPU-driven tracking for GUEST reads.
         A by-address store can set its page's bit itself. Open: (a) the walker's own pending test is
         m_gpu_modified_ranges (CPU-side ranges, HasGpuDirtyBytes) -> needs a CPU-known SUPERSET of the true
         range that is tight (per object), else unrelated walks start waiting; (b) which superset: the
         covering written binding of another program (e91b for a194, a1a5 for cb9a) or a per-base hull of the
         sizes seen. MEASUREMENT PREPARED, NOT RUN: descriptors.cpp diag extended ("[diag] window cover 2s":
         covering binding's size min/avg/max, offset of the range in it; per base address: first sights and
         "larger than ever seen at that base"; 0xfb3c pc 184 added to the watched list) - EDITED IN THE TREE,
         NOT BUILT (installed exe = exe\window6.exe = the tree before this edit). Run it in sync mode:
         kyty_tools\run_window.ps1 -Name window7 (build + one gameplay boot, diag only). Also ready, not
         run: kyty_tools\run_window_each.ps1 (title, one no-wait shader per boot) - of little use now that
         (2) explains the failures.
       - USER 12-23 ~20:15: "Pause again before the next run". Nothing running, no switch files, GPU clock
         2850. Tree: stage 1 + stage 2 + filter + diag (with the unbuilt cover/hull edit) UNCOMMITTED on 7ab1a0cf.
       - USER "continue" (same evening). MEASURED window7 (sync mode, bench_log_window7_full.txt):
         a194 pc 644, fb3c pc 184, 7827 pc 320: the covering written binding is THE GAME'S WHOLE HEAP
         (2,868,903,936 bytes, by e91b / 087f / 166b, tracked by the bitmap) -> useless as a host range (every
         walk in the heap would turn pending). cb9a: covered by a1a5's block, 6-86 KB, same base (a true
         bound). f733: a 22.8 MB block of 0x4149 (89%). d18a: none. Per base address "larger than ever seen
         there": a194/fb3c ~6 per 2 s (7-19 KB each), first sights 0-358 per 2 s.
       - STAGE 3 BUILT (patch script dw\window2.py; exes window8/window9): (1) by-address stores set the
         write-tracking bit of their page (RecordAddressWrite; RecordTrackedPage factored out; the layout gets
         write_track_dword for a by_address written buffer), (2) every no-wait load has its DWORD READ BACK
         WITHOUT WAITING (CopyGpuDwords index UINT32_MAX -> ring of 32768 DWORDs in a download buffer,
         BufferCache::TakeDwordReadbacks, Memory::TakeGpuDwordReadbacks, polled every 2 ms from the walker;
         g_window_verified now {value, time}, older than 400 ms waits) - WORKS: 400-540 values / 2 s come
         back, (3) host range = the covering binding of another program if <= 256 MB (ring of 1024 written
         bindings), else the largest size seen at the base.
         RESULTS: window8 title (1+2+hull): DEVICE LOST at the scene change, same crumb (#.. dispatch-indirect
         0x8c003955a9a218ba). window9 title (+ covering range): THE SAME. Per shader (run_window_each.ps1):
         only 0x7827: clean BUT its loads never qualify (91 waited, 0 not: a new address every time) -> says
         nothing; all others without 0x7827: PASSED the scene change, then fps 1.1 and DEVICE LOST at another
         dependent dispatch (dispatch-indirect 0xb1cb4fcacd3ab998, one of the programs around f733's buffer).
         The PC survived all of these (9 device losses today, no freeze).
       - VERDICT 12-23 ~21:30 (mine; mechanism read in the code, not proven by an experiment): A HOST RANGE THAT
         IS NOT A TRUE UPPER BOUND IS POISON FOR THE BUFFER CACHE, not just for CPU readers one frame long.
         The cache takes "not marked GPU-written" to mean "guest memory is the truth": a small read binding
         of such bytes is copied straight from guest memory into the stream buffer (ObtainBuffer's first
         branch; the indirect-dispatch arguments go through it, renderCompute.cpp ~1753), and a buffer that
         is synchronized uploads the CPU-modified pages over it. So one by-address store outside the host's
         range -> a later dispatch-indirect takes stale arguments -> GPU hang. Values one frame old, the
         largest size seen, a covering range found with the OLD range: none of them is a bound.
         => "NO WAIT" FOR A WRITTEN BUFFER IS ONLY SOUND WITH A BOUND THE CPU KNOWS AT RECORD TIME, AND THE
         SHADER MUST BE HELD TO IT. For the per-object chain (90% of the walker waits) the only such bound is
         the whole heap. DO NOT RETRY stale / late / learned ranges without a clamp in the shader.
         WHAT IS LEFT TO TRY (not built; the user's call): "clamp + report": the host binds a generous range
         anchored at the load's own address (the header S is CPU-known; arrays lie in the 64-440 KB after
         it; measure min/max distance first), passes it to the shader (the per-buffer base slot
         shader_data[track + 2 + 2 * index] and MemorySizeDword are free for by-address buffers), the store
         drops what falls outside and reports it. Then nothing untracked can be written; a dropped store is
         the W1 risk (missing data) but only when the bound is exceeded. Cost side still open: ~9400 GPU
         fill copies / 2 s with two barriers each, 2x compute batches; marking 1-2 MB per object dispatch.
         ALSO CHECKED: spin instead of blocking in the GPU wait = already there (MasterSemaphore::Wait in
         20 us slices; notes "the wake-up path is NOT a lever") - do not redo.
       - DISTANCE MEASURED 12-23 ~21:50 (run_window_dist.ps1, exe window10, stage 1 exact + KYTY_DIAG_WINDOW +
         breadcrumbs; "[diag] window distance 2s"; SrtWalkerDiagWindowLoad = address of the walk's last load
         that forms a by-address V#): where the written buffer lies from that load's address, ever:
         a194 pc 644 [264, 604616) and NEVER before it (the load is in the header S, the records follow within
         ~590 KB); f733 [64640, 1098484); d18a [24784, 13123792); 7827 [-88, 2368808); cb9a 88 MB away (its
         count lives elsewhere; it has a1a5's block instead). fb3c did not turn by-address in this run.
         => for the chain a CPU-known bound EXISTS: [load address, + ~2 MB). The boot itself hit the 1200 s
         limit (6-7 fps with dips to 0 after "continue", no bench screenshot, fatal 0; fresh shader store +
         breadcrumbs; same look as the 12-23 13:10 anomaly) - the numbers are from a long stretch, not a
         settled scene.
       - COST OF BY-ADDRESS MODE, SAME BOOT, SAME SCENE (12-23 ~22:20; user: "Yes, run the cost measurement
         first"; run_rtpause.ps1 / ab_after_rtpause.ps1 / rtpause_sum.py, exe rtpause1, log
         bench_log_rtpause_ab_full.txt; NEW run-time switch C:/Dev/kyty_rtbuf_pause = RuntimeBufferKey and
         RuntimeBufferPcs answer "nothing requested" -> the plain programs run; stage 1 exact, all loads wait;
         A B B A x3, 12 s each, fatal 0): per operation
           plain       10.21 us = cpu 7.23 + wait 2.98, gpu 7.32, 12.36 fps (0x0f28 waits)
           by address  11.56 us = cpu 7.52 + wait 4.04, gpu 7.99, 11.07 fps (0xa194 waits)
         => by-address mode costs +13% thread time per op while the waits are still there: cpu +4%, GPU +9%,
         and the same number of waits (1227 vs 1259 / 2 s) each a third longer. GPU fill copies 48 -> 3842
         per 2 s, compute batches 4034 -> 5680. Every pair of the six agrees in sign.
         READING (mine): once the chain's waits are gone the frame is GPU-limited (GPU ~59 ms vs thread CPU
         ~56 ms per frame by address), so the +9% GPU stays in the result: of the replay's +19..23% roughly
         +10% would be left (range 5-15%) unless the fill copies and their barriers are replaced (the shader
         reading the header dword by address itself). Not dead, but marginal for a build that still needs:
         bound + drop + report in the shader, the bound as the host range, fb3c and d500 converted, and
         title/gameplay device-loss testing.
       - USER 12-23 ~22:30 (I had recommended parking it for the thread split): "No, keep eliminating the waits.
         Measure when it's done". => BUILDING "BOUND AND DROP" (patch script dw\window3.py, on top of the
         tree above): SrtWalker: per (shader, descriptor source) the walker learns where the written
         by-address buffer lies from the address of the walk's last load feeding that source (anchors
         noted for every window load; descriptors.cpp reports the synchronized range through
         SrtWalkerNoteWindowRange; 16 observations = learned); then such a load does not wait: bound =
         [anchor - (2x below + 64 KB if it ever lay below), anchor + 2x above + 256 KB), whole pages, at most
         32 MB, clipped to mapped memory (TryClampRangeSize); the value returned is the last one seen (first
         sight of an address still waits). ResourceSnapshot::window_bounds carries (source, begin, size) to
         PrepareBindings: the source becomes the bound (BufferSource::bound), bound as a TRACKED written
         binding; the shader gets it in shader_data[track + 2 + 2 * index] (first byte in the low 40 bits,
         pages above; 0 = none) and StoreIndirectBuffer drops a store outside it and sets a flag bit in the
         last 1024 bits of the write-tracking bitmap (page 2^28 - 1 - (hash & 1023)); BufferCache::
         TakeWindowDrops / Memory::TakeGpuWindowDrops, polled every 100 ms by the walker -> that shader is
         sent back to waiting ("[window] shader ... stored outside the bound"). The stage 3 cover / largest
         range block is removed; the read-back code stays but is unused. Diag line "[diag] by-address
         windows 2s" reworded. Test: run_window8.ps1 (title with breadcrumbs first, then gameplay).
         BOUND AND DROP, TEST LOG (run_window8.ps1, title with breadcrumbs then gameplay; exes window11..16):
         window11: title DEVICE LOST in the 3D scene (dependent dispatch-indirect 0x1a04...): the only shader
           not waiting was 0xd18a (a once-per-frame one), its bound learned in the first scene (~400 KB) did
           not hold in the next (13 MB off) -> its stores were DROPPED -> dependent work hung = the W1 lesson
           again. FIX: a bound is only trusted once the buffer was seen following its anchor at 128 DIFFERENT
           addresses (per-object shaders: a194 4226 bases, fb3c 3884; d18a / f733 16, cb9a 1 -> they keep
           waiting), margin 2x + 1 MB, and "[window] shader ... its loads stop waiting" is logged.
         window12 / 13: the scene change and a long stretch are clean; a194 learns and stops waiting, the wait
           moves to fb3c, fb3c turns by-address (and in 13 also stops waiting: "the buffer lay in [-88,
           740776)"), a few seconds later DEVICE LOST in a dispatch-indirect of fb3c; window13 printed
           "buffer 0x4443d4934127 (sentinel size): base not mapped (program fb3c)" = a V# OF GARBAGE in fb3c's
           walk. Two own bugs found and fixed on the way: (a) RecordAddressWrite ran under untracked exact
           bindings too -> stale bitmap bits (now not called at all), (b) the bound was bound as a TRACKED
           binding: with lazy protection its pages only count as GPU-written after the next bitmap scan, and
           the walker's inline check is the TRACKER'S PAGE BIT -> the next shader's loads took the plain path
           to stale guest memory. The bound is now an ordinary untracked written binding.
         window14: title, two shaders not waiting for ~20 s at 5 FPS (!: with 2.3 MB marked per dispatch
           every other header load in the region is pending: fb3c 5962 waits = 1307 ms / 2 s), then garbage
           V# again (0xa812555aa580 size 0x2decf02b6000, fb3c) and device lost.
         window15: title clean (nothing learned in its 40 s), GAMEPLAY: a194 not waiting for ~12 s (9.8 fps
           with breadcrumbs, thread 18.1 us/op = cpu 9.3 + wait 8.8, fb3c 627 waits = 599 ms / 2 s), then
           device lost in fb3c's dispatch-indirect (fb3c by address, still waiting).
         FOUND 12-23 ~23:30, A REAL CACHE BUG THE BOUNDS TRIGGER (pre-existing, latent): ranges over 1 MB go to
           g_large_marks (256 entries); an evicted mark kept its tick (g_large_evicted_tick) but LOST ITS WRITE
           SEQUENCE, so NewestWriteSeq missed it and a background readback recorded before that write could
           publish over it and call the range clean -> stale guest memory -> garbage V#. Thousands of
           distinct 2.5 MB bounds overflow the list all the time. FIX in the tree: g_large_evicted_seq (max
           of the dropped marks' seq, applies anywhere, as the tick does) + the list holds 2048. window16 =
           the test of that (running).
         window16 (with the seq fix): title clean (nothing learned in 40 s); gameplay (still loading, 1-2.5
           fps): a194 then fb3c stop waiting, SECONDS later "buffer 0x914ca1bb700 size 0xf3f60000: base not
           mapped (fb3c)" + device lost. THE DUMP: it is fb3c's resource 2, pc 1212, by_address 0, written 1
           (the buffer that cannot go by address), 0 bounds in that walk, V# words ca1bb700 00040914 3cfd8000
           00016204; the walk's 4 slow loads (0x128bd22748 / 4c / 80 / 58) returned 0, 0, 0, 0x3e5c0000 and
           NONE of them is a V# word -> the V# words came from PLAIN inline loads: the tracker called the
           header's page clean while guest memory did not hold what the GPU (0xd500) wrote there. So with wide
           bounds in play some path clears the page's GPU-written state without the bytes having reached
           guest memory (not found: candidates = the label-time readback of the <= 4 MB written ranges
           (m_unstamped_readback) publishing a whole bound, SettleDownloaded, lazy pages restored as
           "unprotected clean" after a bound's download). The seq fix did not cure it (it stays: it is a real
           latent bug).
         VERDICT 12-23 ~23:50 (mine): BOUND AND DROP DOES NOT CONVERGE. (1) Correctness: every fix exposes the
           next place where the cache's bookkeeping assumes written ranges are small and exact. (2) Speed, the
           decisive one: in the only steady stretch (window14 title, two shaders not waiting, ~20 s) the game
           ran at 5 fps against ~15: megabytes are synchronized and marked per dispatch and every other
           header load in those megabytes turns pending (fb3c 5962 waits = 1307 ms / 2 s). Wide ranges are
           the opposite of what this cache is fast at. DO NOT RETRY a host range wider than the buffer.
           What would be needed instead is a region the cache does not track on the CPU at all (GPU-owned:
           no page marks, CPU reads of it always synchronized, shaders address it directly) = a redesign of
           the cache for the particle heap, not a patch.
         DIAG ADDED: SrtWalkerDiagDumpWalk (the slow loads of the walk, with NOWAIT marks) printed with the
           V# words when a buffer base is not mapped; patch of the tree:
           patches\by_address_windows_bound_and_drop_2026-12-23_HANGS_NEXT_SHADER.diff (before the seq fix).
         OPEN EVEN IF IT TURNS CLEAN: the cost. Wide bounds make other loads pending (fb3c's V# of its
           buffer pc 1212, which cannot go by address: "atomic, indirect or written"), GPU fill copies,
           2.5 MB marked per dispatch. The chain is only wait-free when EVERY header load of every chain
           shader is a window load.
       - USER 12-24 ~00:00 (I had offered: back to the committed state + thread split, or the redesign): "Start on
         the cache redesign for the particle heap". => NEW WORK ITEM: "GPU-OWNED REGION" (below).
         TREE PUT IN ORDER FIRST: git checkout of everything, then re-applied ONLY what is sound: stage 1
         (dw\window1.py + the Serialize.h fields: by-address reads AND writes, exact, the host still waits and
         binds the V#'s own range; files kyty_rtbuf_on + kyty_rtbufw_on), the pause switch
         C:/Dev/kyty_rtbuf_pause (ResourceTracking.cpp), and the cache fix g_large_evicted_seq (list size
         left at 256). Smoke test = run_rtpause.ps1 -Name base1, then TWO LOCAL COMMITS (fix; stage 1 +
         pause). Everything else (stage 2/3, bound and drop, RecordAddressWrite, read-back ring,
         TakeWindowDrops, the walk dump) lives ONLY in
         patches\by_address_windows_bound_and_drop_2026-12-23_HANGS_NEXT_SHADER.diff - lift pieces from there.
         DESIGN SKETCH "GPU-OWNED REGION" (mine, 12-24; to be checked against a survey of the cache's rules
         that an Explore agent is making - page states, lazy protection, every "who holds the truth"
         decision, the walker's inline check, fault paths, bitmap clearing, DMA support):
         WHY THE PATCHES FAILED: the cache's rule is "guest memory is the truth unless the range is marked
         GPU-written", and marks need ranges the CPU knows when it records. A store to a GPU-chosen address
         breaks that, and widening the marks costs megabytes per dispatch.
         THE IDEA: for a region G (the particle heap; first the whole heap binding of 0xe91b, 2.87 GB, later
         maybe narrower) turn the rule round:
           R1 for BINDINGS the GPU buffer is the truth in G: no upload from guest memory, no stream-buffer
              copy of guest bytes, unless the page is known CPU-written (write fault -> CPU-modified ->
              uploaded before the next GPU use, as SynchronizeBda does for by-address readers today). Then a
              by-address store the host knows nothing about cannot poison a later binding.
           R2 by-address stores into G record their page in the write-tracking bitmap (RecordAddressWrite
              exists in the patch); no host range for cache marking.
           R3 GUEST reads of G: as lazy protection does today for tracked bindings - at completion signals
              the bitmap is scanned and written pages become protected/downloaded; the by-address writers'
              reach must be in m_lazy_pending for that scan.
           R4 the WALKER's reads of G (the emulator's own): a list of bounds in flight (range + tick, CPU-side
              only, no cache marking): a load inside one whose value the CPU really needs waits for that tick
              and then asks the bitmap; window loads (value only for the shader) never wait. Cheap: no
              megabytes synchronized, no page protection changes.
           R5 the shader is held to its bound (drop + flag, in the patch) so R4's list is a true bound.
         OPEN QUESTIONS FOR THE SURVEY: are CPU writes to lazy "unprotected clean" pages trapped at all? what
         does a new / merged buffer get as content? which paths clear a page's GPU-written state (the
         window16 failure: a header page counted clean while guest memory was stale)? how are bitmap bits
         cleared? ALSO NEEDED for a wait-free chain: every header load of every chain shader must be a window
         load - fb3c's buffer pc 1212 (RW, atomic or indirect) cannot go by address yet (emitter: atomics by
         address), and the GPU fill copies (2 barriers each) should become reads in the shader.
         SURVEY RESULT 12-24 ~00:30 (Explore agent, read from the code; BC = renderer/cache/bufferCache.cpp, RM =
         host_gpu/regionManager.h, MT = host_gpu/memoryTracker.h/.cpp; line numbers of the tree at 7ab1a0cf+):
         * PAGE STATES (RM:255-258, 4 KB pages, regions of 4 MB): cpu_dirty (new regions start ALL cpu_dirty;
           = RW, "guest memory is the truth"), clean (uploaded; READ-ONLY, a write traps), gpu_dirty (NoAccess;
           keeps the write watcher), gpu_dirty + m_unprotected (READ-ONLY: reads go through, writes trap), hot.
           m_unprotected is STICKY (only ProtectWritten clears it, on a gpu_dirty page). Setting cpu_dirty on
           a gpu_dirty page EXITs (RM:104).
         * A CPU WRITE IS ALWAYS TRAPPED (also in lazy mode): clean page -> cpu_dirty, NO download;
           gpu_dirty page -> ReadMemory(is_write) downloads the window first, then cpu_dirty + QueueBdaSync.
           What lazy mode leaves untrapped is the CPU READ of a page the GPU wrote, until the scan.
         * "WHO HOLDS THE TRUTH" IS THE cpu_dirty BIT: SynchronizeBuffer uploads cpu_dirty pages only (whole 4 KB
           pages); the small-read shortcut of ObtainBuffer copies guest bytes only if the page is cpu_dirty
           and not gpu_dirty; a new / merged buffer gets its content ONLY from GPU copies of the old buffers
           (never-seen pages are cpu_dirty and get uploaded at the next sync); SynchronizeBda uploads the
           cpu_dirty pages of queued ranges before every uses_dma program.
           => A BY-ADDRESS STORE THE HOST DOES NOT KNOW IS LOST EXACTLY WHEN ITS PAGE IS OR BECOMES cpu_dirty:
           (i) cpu_dirty and not uploaded before the dispatch (SynchronizeBda covers queued pages of mapped
           buffers), (ii) THE GUEST WRITES THE PAGE AFTERWARDS: clean -> cpu_dirty without a download, and the
           next sync uploads the whole stale page over the store (headers: CPU and GPU fields share pages),
           (iii) CPU reads (walker plain load, guest code) see stale bytes. My earlier "any unmarked write is
           poison" was too coarse: a clean page keeps the GPU's data.
         * THE WALKER'S INLINE CHECK = the tracker's gpu_dirty bit of the page (g_dirty_regions[addr >> 22],
           bt on RegionManager::m_gpu_dirty; SrtWalker.cpp:1118-1149). A TRACKED binding DOES set gpu_dirty on
           every page at bind (ForEachUploadRange(is_written)); only the access watcher is left out for
           unprotected pages. => MY EXPLANATION (b) OF WINDOW13 ("tracked = the page bit comes later") WAS
           WRONG; the cause of the garbage V# under tracked AND untracked bounds is still not known.
           Slow load: TryReadCleanBufferBacking (no m_gpu_modified_ranges bytes, not hot) -> known fills ->
           SrtGpuCopyCandidate/defer -> yield -> TryReadBufferBacking -> ReadMemory.
         * DOWNLOADS: ReadMemory tests the tracker bit, window 512 KB; DownloadBufferMemory walks gpu_dirty
           pages and the exact m_gpu_modified_ranges bytes in them; with tracked ranges it waits for
           NewestLargeMark (if below the current tick, else the bits are NOT trusted and all is copied) and
           skips pages whose bit is clear; it subtracts the range sets AT RECORD TIME and writes whole 32-page
           bitmap words back with updateBuffer. Bits are cleared only there, in DownloadTrackedNow and the
           collect shader; scans never clear.
         * LABEL-TIME READBACK: untracked written bindings <= 4 MB -> m_unstamped_readback -> StampWrites
           (++m_write_seq into g_page_seq per page, or the large mark over 1 MB) -> RecordReadback (ranges
           <= 4 MB, in m_gpu_modified_ranges, not tracked; batch.seq) -> PublishReadback at the label's
           completion: skipped if NewestWriteSeq(range) > batch.seq, else TryWriteBacking + subtract +
           unmark per 16 KB block once nothing GPU-modified is left in it.
         * LAZY SCANS run ONLY in ExecuteReleaseMem (graphicsRun.cpp ~2508-2580): written pages become NoAccess.
         * DMA: page table per 16 KB cache page; a read of an unbacked page returns 0 and sets a fault bit
           (buffers made at the next garbage collection); a store to an unbacked page is dropped silently;
           nothing marks pages for by-address stores.
         * FRAGILE SPOTS it listed: sticky m_unprotected + a later untracked writer = readable stale page
           until the label readback (never fixed if > 4 MB); RecordLazyScan drops ranges that do not fit
           (comment promises a scan that does not exist); the bind memo and the stream shortcut skip
           WaitOtherDownload; SynchronizeBda drains unmapped queue entries without processing them;
           m_gpu_modified_ranges is cleared at record time, so every query depends on WaitOtherDownload.
         DESIGN CONSEQUENCES (mine): the existing TRACKED binding is already the "GPU-owned" model (pages
         gpu_dirty at bind, bits say what was really written, scans protect for guest reads). The bound as a
         tracked binding with recorded bits was the right shape; what killed it was (1) an unknown stale-page
         bug and (2) the walker: every load inside a bound is pending and waits, and bounds of neighbouring
         objects overlap. So the work is: (A) find the stale-page bug with the dump tools on a tracked
         bound, (B) make EVERY header load of the chain a window load (fb3c pc 1212: atomics / indirect by
         address in the emitter) so overlap does not matter, (C) bounds per anchor instead of per shader,
         (D) the by-address overhead (fills as shader reads).
       - CLEAN BASE COMMITTED 12-24 ~00:50 (local): 280930d2 "Buffer cache: an evicted large mark keeps its write
         sequence", 0a261f9b "Run-time buffers (opt-in): written buffers by address too, run-time pause".
         Smoke test base1 (run_rtpause.ps1): fatal 0; by address 11.52 us/op (cpu 8.01 + wait 3.51, gpu 7.66)
         vs plain 10.35 (7.53 + 2.82, gpu 7.09) = +11%. LOCAL COMMITS AHEAD OF THE FORK (fd42ec33): 2cf14215,
         a1fa32d0, 5716111d, 44e9f4e9, e1c555d9, 7ab1a0cf, 280930d2, 0a261f9b. Installed exe = HEAD (exe\base1.exe).
         THE EXPERIMENTAL TREE OF 12-23 (bound and drop, window16 state) = LOCAL BRANCH
         exp-bound-and-drop-2026-12-23 (8f12d207, a throw-away commit on 7ab1a0cf; never push it):
         "git diff HEAD exp-bound-and-drop-2026-12-23 | git apply" brings it onto the clean base.
         (Slip: "git add src/graphics/shader/recompiler" also staged the two untracked ExecLiveness files that
         are NOT mine; taken out again with a soft reset, the files are untouched on disk. Add files by name.)
         NEXT = job A: tracked bound + recorded bits again on the clean base, with the walk dump, to find why a
         header page counts clean while guest memory is stale.
       - JOB A, 12-24 ~01:20: the experimental delta applied on the clean base (UNCOMMITTED again) + trace code:
         DiagNoteUnmark (which of the 7 unmark sites last took the mark off a page), BufferCache::DiagStalePage
         (state, last unmark, guest memory vs GPU buffer of the page), called with the walk's first slow load
         when a buffer base is not mapped. RUN window17 (title, a194 not waiting; device lost in fb3c again):
           buffer 0xd39e53e40342: fb3c resource 3 pc 1212, V# words 53e40342 4374d39e 3f800000 00016204 (floats)
           page 0x1294648000: gpu-modified 0, dirty bytes 0, tracked 0, bitmap bit 0, page tick 64130, newest
           large mark 64128, current tick 64139; last unmarked by path 6 (ReadMemory) at tick 64139 (268 times)
           1024 OF 1024 DWORDS DIFFER: guest memory = floats (old particle data), GPU buffer = header-like
           integers (0x4, 0x50, 0x10, 0xf, counts and offsets).
         => HARD FACT: the object's header page is whole and current in the GPU buffer, guest memory never got
         it, and the cache counts the page clean. Some path dropped the page's marks without copying it.
         (PublishReadback and the write sequences look right on paper: a newer stamped write makes it skip.)
         NEXT RUN window18: an event ring (2^18 entries: W written binding, S ranges subtracted by a download
         with the place, F page not copied because its bit is clear, R / P / K label readback recorded /
         published / skipped, U unmark with path) printed for the stale page.
         window18 (event ring): for the stale page the ring shows bindings (W0 = 2.2-2.4 MB bounds, W1 = the heap
           0x1210000000+0xab000000 tracked, 11-13 times per frame), downloads S3 and unmarks U6 of the 512 KB
           window in the right order, a full download ONE TICK before the failure - and still every dword
           differs. window19 (+ 'C' = bytes really copied, + the GPU page read TWICE): the copy of the page WAS
           recorded (C 0x12951f8000+0x8000 t90621), and THE TWO BACK-TO-BACK GPU READS DIFFER IN 1009 OF 1024
           DWORDS while guest memory did not change (buffer = the heap buffer 0x1210000000 size 0x10dc00000,
           not sparse, not shared).
         => CORRECTION 12-24 ~02:00: THE "STALE PAGE" AND THE GARBAGE V# ARE POST-MORTEM. When they are seen the
         GPU is already hung in an EARLIER dispatch of fb3c; waits return, downloads copy junk from the staging
         buffer into guest memory, and the next walk reads that junk ("base not mapped"; the window6 EXIT
         was the same). The first failure is the HANG of a dispatch-indirect of 0xfb3c (thread-dimension
         indirect: the shader reads its counts by device address) seconds after 0xa194 runs with a bound.
         Do not chase the cache bookkeeping on this evidence again; catch the first bad dispatch instead.
         TOOL THAT EXISTS: env KYTY_DIAG_DUMP_HASH=<hash> (renderCompute.cpp ~1658): every indirect dispatch
         of that program has its args read back from the GPU (copy + wait), absurd ones are logged with the
         page state and the recent bindings near the args (DiagBindingsNear) and SKIPPED. window20 = that
         with fb3c (running).
         ALSO SEEN in that code: SelectDispatchLane - a dispatch without images / split / linked pass goes to
         the compute-only queue ("lane"); check whether lanes are on in these runs and what by-address
         writers mean for their ordering (has_address_writes -> OverlapNoteAnywhere(true) is NOT set for the
         window stores as far as I know).
         window20 (KYTY_DIAG_DUMP_HASH=fb3c, title): 53,440 indirect dispatches of fb3c had SANE args read back
           before they were recorded; the two "ABSURD" lines came at the tick of the loss (post-mortem junk
           again). => fb3c hangs INSIDE the shader on the data it reads, not on its size.
         window21 (bounds learned PER LOAD SITE, intersection when two loads feed one source; drop flags
           printed at the device loss: DiagWindowDropsAtLoss): gameplay, a194 load +4788 and fb3c loads
           +1582 / +1471 not waiting (other a194 sites stay unlearned / too wide: a194 still waits 1432x),
           device lost in fb3c again, FLAGS AT THE LOSS: NONE => no store was dropped. So neither a wrong
           bound nor a dropped store explains the hang.
         WHAT IS LEFT: fb3c's by-address program itself (it only ever exists once a194 stops waiting, so it
           was never run on its own in gameplay; clean only at the title under stage 2, with pcs 80 / 184 /
           464 - pc 308 came later). TEST force1 (running): new [diag] env KYTY_RTBUF_FORCE=<hash>:<pc>,<pc>
           (requests at start, SrtWalkerEnableRuntimeBuffers) + run_force.ps1: gameplay, by-address on, NO
           no-wait, fb3c forced with 80,184,464,308, breadcrumbs. If that hangs, it is an emitter / by-address
           bug of that program, independent of bounds; then try subsets of the pcs.
         force1 RESULT: fb3c's by-address program ON ITS OWN (all four buffers, every load waiting) = CLEAN in
           gameplay (fatal 0; 13.27 us/op). The hang needs a shader that does NOT wait.
         wenv1 (KYTY_WINDOW_NOCLAMP=1: host slot 0, shader not held to the bound): STILL hangs in fb3c -> not
           the clamp. wenv2 (KYTY_WINDOW_NOBIND=1: the bound is not bound, the V# of the last value is, as
           stage 2): hangs too, this time in a dispatch-indirect of 0xa194 itself (a194 loads +4788 and +5643
           not waiting) -> not the megabyte binding either (though this variant has stage 2's own hole).
         => WHAT EVERY FAILING VARIANT SHARES (stage 2, stage 3, bound and drop): the skipped wait itself =
           the walk going on with an OLDER value + the GPU fill copies giving the shader the real one.
           Suspects: (1) the older value reaches something the load classification does not see (uses
           allowed: flat, desc4, desc8), (2) the fills deliver a wrong dword in some case (flat table upload
           shared between dispatches? copy source not current?).
         TEST PREPARED AND STARTED, THEN STOPPED BY THE PAUSE (no result): KYTY_WINDOW_SHADOW=1 = bound, fills
           and clamp all on, but the no-wait load ALSO reads the GPU's value (waits), logs "[window] shadow:
           ... the walk would have gone on with 0x.., the GPU has 0x.." and returns the GPU's value. Clean
           with shadow => suspect (1); still hanging => suspect (2) or the binding. Run it with
           kyty_tools\run_window_env.ps1 -Name wenv3 -Env 'KYTY_WINDOW_SHADOW=1' (build + one gameplay boot,
           breadcrumbs). Other switches in the tree: KYTY_WINDOW_NOTEX=1 (texture cache not told about the
           bound), KYTY_RTBUF_FORCE, KYTY_WINDOW_NOWAIT_ONLY, KYTY_DIAG_DUMP_HASH.
       - RESUMED 12-24 (user: "GPU is free again, continue"). SHADOW RESULTS (run_window_env.ps1, gameplay):
           wenv3 SHADOW=1 (walk waits and goes on with the GPU's value; bound, fills, clamp on): CLEAN up to the
             900 s limit (3.4 fps, diagnostic). The value differs at 1-20 of 4000-6500 loads per 2 s, all at
             a194 load +4788, count-like values (0x170 vs 0x60 ...): an index the V# base is DERIVED from
             (buffer lies 264..249096 bytes after the load's address).
             NOTE: SHADOW=1 does not exercise the fills (the walk wrote the real value to the flat slot itself).
           wenv4 SHADOW=2 (same wait + download, but the walk goes on with the OLDER value): DEVICE LOST in a
             dispatch-indirect of fb3c after ~86 s, drop flags none.
           => THE OLDER VALUE IS THE CAUSE, not the missing wait / download / cache bookkeeping.
           SHADOW=3 (walk has the real value, flat slots uploaded with the old one: only the fills deliver) and
           SHADOW=4 (walk has the old value, flat slots uploaded with the real one: fills not needed) split
           fills vs the walk's other outputs (SrtWalkerShadowPoke after WalkSrt). wenv5 = 3, wenv6 = 4.
           wenv5 (3): CLEAN 900 s. wenv6 (4): DEVICE LOST in fb3c after ~80 s.
           => ROOT CAUSE FOUND (reading ClassifyLoads because of these two): "if (site.uses == UseFlat) site.flat
           = identity[..]" - a load whose value ALSO forms a descriptor (uses 3 = Flat|Desc4, exactly the window
           sites) had an EMPTY flat list. So "for (flat: window->flat) t_gpu_fills..." issued NO fill, the shader
           read the walker's OLDER value from its flat slot and formed its V# (base = header + f(index)) from it:
           a194 wrote its output at the stale place, fb3c then hung on what it read. (The pokes of SHADOW=3/4
           were empty for the same reason, so 3 == 1 and 4 == 2: consistent.)
           THIS BUG WAS IN EVERY NO-WAIT VARIANT SINCE STAGE 2 (12-23): stage 2, stage 3, bound and drop, wenv1/2.
           THE HANGS OF THOSE RUNS SAY NOTHING ABOUT THE DESIGNS. Verdicts to re-judge with the fix: "bound and
           drop hangs the next shader", "stage 3 fails". (Stage 2's argument - a stale host range loses writes
           for the cache - still holds on paper; the 5 fps of megabyte bounds at the title is a separate, real
           cost question.)
           FIX: site.flat = identity for every site with the UseFlat bit (SrtWalkerDeferToGpu keeps its own
           "uses == UseFlat" test). + [window] log when a no-wait load fills no flat slot. Test = wenv7 (plain
           no-wait gameplay, no shadow).
           wenv7 + wenv8 (fix, plain no-wait, gameplay): BOTH CLEAN (fatal 0, no dropped stores, no "fills NO
           flat slot" line). JOB A IS DONE: the hang was the missing fills.
           But slow while part of the chain still waits: 4 fps, 33-41 us/op (megabyte bounds are marked whole,
           so every remaining wait downloads far more).
           NEW [diag] "still waiting: shader .. load +N source S: Nx, reason R" (per 2 s; reasons in the code:
           1 no extent, 2 < 128 anchors, 3 too wide, 5 not mapped, 6 a sibling load of the source not learned,
           12 a buffer of the source is not by address, 20 first sight, 21 sent back). wenv8:
             a194 +5643 source 1: ~3300 per 2 s, reason 1 (no extent at all)
             fb3c +1869 source 2: ~1600 per 2 s, reason 12 (buffer pc 1212 RW not by address = job B)
             cb9a +3097, f733 +788, d18a +1337: 6-14 per 2 s, reason 2 (1-14 anchors: per-frame pointers)
           wenv9 (rule: a load only stops waiting when every other SEEN load of its source in the walker is
             learned): a194 +4788 now blocked by reason 6 for good, its sibling has NO extent -> the sibling
             never learns (suspect: a194 is a linked/split pass = several walkers for one hash; extent and
             "seen" keys are (hash, source, code offset) and collide across walkers; or the sibling's pass
             has the buffer by address but not written, so SrtWalkerNoteWindowRange is never called for it).
             wenv9 otherwise = everything waiting: 9.25 fps, 13.5 us/op (cpu 9.2 + wait 4.3), gpu 8.6.
           wenv10 = + one-time dump per walker (loads with sources, plan buffers) to settle that.
           wenv10 RESULT ([window] walker dump): a194's final walker has TWO loads for source 1 (buffer pc 644
             W): +4782 and +5637, both in the same object header. The second only ever reads GPU-written
             memory in walks where the first did NOT wait (the first one's wait downloads the header), and
             then the host binds the bound, not the V#: nothing to learn an extent from. (Not a key
             collision.) fb3c: buffer pc 1212 RW is ATOMIC (source 5, loads +2221/+2420/+2619 in the first
             walker); 7827 has an atomic RW buffer too (pc 1780).
           FIX (wenv11): the sibling rule is gone; a source that already has a bound in this walk needs no
             second one (the load reuses it). RESULT: CLEAN, a194 wait-free (11 waits in the window instead
             of ~4600); 13570 loads per 2 s do not wait. Left in the chain: fb3c +1869 source 2, reason 12
             (the atomic buffer), 2600 per 2 s and now 0.4 ms each (megabyte marks -> megabyte downloads):
             5.9 fps, 22 us/op (cpu 10.9 + wait 11.2), gpu 14.2. NOT a measurement of the idea yet.
           JOB B (wenv12, running): atomics by address. MemoryInfo::SupportsIndirectBufferAtomic (32-bit
             atomics on raw DWORDs), PlanRuntimeBuffers accepts them, Program.cpp check, EmitAtomicAccess has
             an IndirectBuffer branch (IndirectAtomicTarget + WindowClamp = the store's bound clamp as a
             helper; pointer = BDA page table), NoteDescriptorWait asks for atomic buffers too.
             Patch scripts: scratchpad dw\why1.py, why2.py, sib1.py, sib2.py, atomic1.py.
           wenv12 RESULT (job B): CLEAN, AND THE CHAIN IS WAIT-FREE: a194 30 waits, fb3c 10 waits in the window
             (were ~4600 / ~2600); 36583 loads per 2 s do not wait, 72 wait. Compute-queue CPU on the execution
             thread 455 -> 167 ms/s, compute waits 1209 -> 101 per 2 s.
             BUT SLOWER OVERALL: 7.4 fps vs 9.5 (wenv10, same mode, everything waiting); 17.1 us/op (cpu 10.5 +
             wait 6.6) vs 12.9 (8.7 + 4.2); gpu 13.2 us/op vs 8.6. GPU busy per guest queue: graphics 467 ms/s
             (was 280), compute 275 (305): ~40 ms more GPU work per frame; the few waits left are 3-9 ms each
             (the GPU is behind). NOT the label readback (1.2 GB per 2 s copied in BOTH runs). Suspect: the
             fill copies (80k dwords per 2 s, was 15-19k; each batch = 2 full barriers + copies in front of
             its dispatch) or the megabyte bindings.
           TOOLS: run_nowait_ab.ps1 (build + one gameplay boot, no-wait switch toggled A B B A x3: absent =
             the chain waits; -Env 'KYTY_DIAG_GPU_TIMERS=1' for GPU time by program and recorder) +
             ab_after_window.ps1 + nowait_sum.py; DiagGpuScope "walker dword fills" in CopyGpuDwords.
             nwab1 = that with GPU timers (running).
           nwab1 (timers on; they slow the run to 4.5 fps, use for relations only): thread per op 32.0 -> 26.4
             (-18%), fps equal. GPU time by recorder (ms/s, waits -> no waits): buffer downloads 142 -> 84,
             walker dword fills 2.5 -> 12, readback copies 12 -> 11, thread-count conversion 2.7 -> 9;
             other compute 134 -> 141 (fb3c ALONE ~55% of it in both), draws 94 -> 102, material passes 22.
             => THE FILL COPIES ARE NOT THE GPU COST (12 ms/s). Buffer downloads cost ~0.17 ms of GPU time
             EACH in both modes (~800 per 2 s) - a lever of its own.
           nwab2 = THE MEASUREMENT (same boot, no timers, gameplay, A B B A x3, fatal 0):
             the chain waits : 9.54 fps, 12.75 us/op (cpu 8.58 + wait 4.18), gpu 9.20 us/op
             no waits        : 9.68 fps, 11.45 us/op (cpu 8.89 + wait 2.55), gpu 9.66 us/op
             = thread -10%, wait -39%, cpu +4%, gpu +5%, FPS +1.5%.
             Execution thread: busy 901 -> 742 ms/s, waiting on the GPU 290 -> 88, IDLE 113 -> 251 ms/s;
             command processor thread 815 -> 659 ms/s; srt walks on the execution thread 726 -> 117 ms per
             2 s; GPU "busy" 653 -> 743 ms/s. Walker waits left (per 2 s): fb3c 138 (126 ms), a194 75
             (103 ms), cb9a 20 (102 ms = 5 ms each); game-thread faults: 2551 per 2 s, 442 ms waiting for
             the GPU thread + 179 ms handling.
             => VERDICT: the waits of the chain ARE GONE AND IT IS SOUND, but the frame is no longer bound
             by the execution thread: it is idle a quarter of the time and the fps do not move. What limits
             now is the GPU's work per frame (~74 ms at 10 fps) plus the guest. And by-address itself costs
             GPU (+9% vs plain, measured 12-23), so against the plain default this is about even on the
             thread and ~+14% on the GPU: NOT a default yet. The replay's "+23% without walker waits"
             assumed the thread was the limit; it is not any more.
           nwab3 (timers + "[diag] download copies 2s"): downloads per 2 s: waits 777 commands / 4389 regions /
             112 MB; no waits 233 / 356 / 67 MB. CORRECTION: the recorder time "buffer downloads" (145 / 83
             ms/s) IS NOT GPU WORK: DiagGpuScope spans the download's submit and wait, its end stamp lands in
             the NEXT command buffer, so it counts the GPU idling until the CPU submits again (the ping-pong
             latency). Do not chase "0.17 ms per download" / merging copy regions on that number.
             Real timed GPU work in both states (timers on, ~5 fps): other compute 141-150 ms/s, of which
             0xfb3c ~60% (the known lone-wave dispatch, 26 us each, see "DO NOT re-derive" below), draws
             93-97, material passes 27-31, readback copies 13, fills 14 (no-wait) / 4.
             => what limits now is the old wall: thousands of tiny one-wave dispatches run one at a time.
           DEFAULT-PATH CHECK (run_plain_pair.ps1: this build nwab3 vs base1 = 0a261f9b, pipeline switches
             only, one gameplay boot each, both fatal 0): new 12.75 us/op (cpu 9.45 + wait 3.30), gpu 8.11,
             9.80 fps; base 12.56 (9.12 + 3.44), gpu 8.16, 9.93 fps = within boot noise.
             NOTE: today's scene gives plain ~12.6 us/op / ~9.9 fps (yesterday's rtpause boot: 10.2 / 12.4):
             compare within a day / a boot only. Against today's plain the no-wait chain is thread -9..10%,
             gpu +19%, fps -2% (cross-boot).
           COMMITTED LOCALLY 12-24 ~05:50: 3b7f8239 "Run-time buffers (opt-in): loads that form a V# of a
             by-address buffer need not wait" (18 files, opt-in files kyty_rtbuf_on + kyty_rtbufw_on +
             kyty_window_nowait_on, diag code included and labelled). LOCAL HEAD = 3b7f8239, fork still at
             fd42ec33 (nine local commits ahead). Machine: nothing running, no switch files, clock 2850.
           WHAT WOULD TURN THIS INTO FPS (not started, for the user to pick):
             (1) GPU: the chain's dispatches are one wave each and run one at a time. In no-wait mode the
                 host no longer needs anything from the GPU between them, so what serializes them is ours:
                 a fill copy with two full barriers in front of nearly every dispatch (batches 4410 ->
                 9567 per 2 s, all "closed by other work"), the thread-count conversion helper dispatch
                 with its barrier (321 CPU-read -> 21306 converted on the GPU per 2 s), and range-conflict
                 barriers from megabyte bounds that overlap between neighbouring objects. Job D (the
                 shader reads its flat dwords by address: no copy, no barrier) + thread counts read in the
                 shader would let the dispatches of one group run side by side WITHOUT reordering anything
                 (reordering stays forbidden). The guest's own sync packets stay.
             (2) by-address overhead itself (+9% GPU, page-table lookup per access).
             (3) megabyte bounds: tracked binding + the shader records its pages (RecordAddressWrite), to
                 keep downloads and readbacks small. Matters less while nothing waits.
             (4) the thread split by guest queue (parked) - the execution thread now has 25% idle, so it
                 gains less than before.
             Tree saved as patches\window_nowait_chain_waitfree_2026-12-24_CLEAN.diff (uncommitted; holds the
             diag code too). Scratch: dw\waits_by_state.py, dw\threads_by_state.py (per-state report lines).
           *** USER 12-24 ~06:00: "Yes, continue" (to: build the shader-side reads so a group's dispatches can
             overlap) => CURRENT WORK = "CHAIN DISPATCHES SIDE BY SIDE" (lever 1), switch file kyty_chainpar_on.
           DISPATCH SEQUENCE TRACE (seq1, clean; [diag] file C:/Dev/kyty_dispatch_seq_on -> C:/Dev/
             kyty_dispatch_seq<n>.txt, 60000 events; DiagSeqOn/DiagSeq in shaderResourceBarrier.cpp; tools
             run_seq.ps1 + seq_after.ps1; traces kyty_tools\seq_seq1_0.txt (no waits) / _1.txt (waits)):
             THE GUEST ORDER IS: d500 x N (ALL objects, batched, distinct W ranges) | CS_PARTIAL_FLUSH | fb3c x N |
             0f28 x N | CS_PARTIAL_FLUSH | a194 x 2N (two per object, args at header +0x20/+0x60 = in d500's
             written range) ... = "all writers, sync, all readers". THE 12-20 NOTE "writer, reader, writer,
             reader" WAS WRONG (inferred from conflict counts, never traced). So each run could execute side by
             side; what fences every dispatch of a run is OURS:
               fb3c: T (count helper + 2 barriers) + F (fill copy of 8 flat dwords + 2 barriers) + not batched
                     (counts on the GPU); when batched (waits state): "reads anywhere (dma), the batch wrote"
                     conflict on EVERY one (3698 of 7050 conflicts in the waits trace);
               0f28: F (4 dwords) closes the batch each time ("closed by opcode 16"); also dma -> conflict;
               a194: T + F (7 dwords) + "linked" (function code) = never batched. 5304 of 22k dispatches.
             fb3c's counts (args at header +0x80) lie in fb3c's OWN written header range (previous frame's
             value); a194's in d500's. In the no-wait state ~20k of ~21k thread-count dispatches per 2 s go
             through the GPU helper (the walker's wait used to download the header and make them CPU-readable).
             The shader ALREADY masks its threads by global id against the counts and can read them by address
             (EmitGetDispatchThreadExtent) - only the GROUP counts need the helper.
           BUILT (uncommitted, opt-in file C:/Dev/kyty_chainpar_on = ChainParallel(), [diag] KYTY_CHAINPAR=<mask>):
             1  flat DWORDs by address: RequestFlatByAddress(hash) (after 64 dispatches with fills; kept with
                the run-time buffer requests as pc UINT32_MAX -> RuntimeBufferKey -> another program);
                ShaderInfo::flat_by_address (+ uses_dma), Bindings::flat_fill_dword/_slots (2 dwords per
                ReadConst slot in shader data), EmitReadConst reads by address (LoadBdaDword) when the slot's
                address is nonzero; descriptors.cpp RebindBuffers fills the table instead of CopyGpuDwords;
                CacheDmaBases finds the buffers before PrepareBda; Serialize.h field lists extended.
             2  counts ahead: SpscQueue::PeekAt, GpuPeekOperation / GpuOperationSequence (graphicsRun.cpp,
                execution thread of a pipelined GPU), RecordThreadDimsConversion converts the counts of the
                dispatches that follow with only dispatches between (GPU-dirty, registered, not hot) between
                the same two barriers; m_counts_ahead by operation sequence; such dispatches join batches.
             4  same-program runs: ComputeBatchDispatch(.., program): consecutive dispatches of one program
                since the last barrier do not conflict (ComputeBatch::run_program/run_fresh/untracked).
             8  linked programs join batches.
             Nothing is reordered. Scripts: run_chainpar.ps1 (-Title first), chainpar_after.ps1.
           RUNS (12-24 ~10:15-11:35; every run fatal 0, no device loss, PC never froze):
             cpar1 (title) + cpar2/cpar3b (gameplay): parts 2+4+8 engaged, part 1 NOT (my bug: PlanRuntimeBuffers
               set m_program.info.flat_by_address, but the pass ends with m_program.info = std::move(m_info) ->
               set m_info.flat_by_address). With fills still copied the batches stayed closed 24-35k x per 2 s.
             cpar3: BLACK SCREEN, 0 fps (user saw it) BEFORE the switch was on: NOT a GPU hang (ticks submitted =
               done, guest queues empty), ONE GAME THREAD spinning in game code (rip 0x903f0147d..4c9), all else
               asleep. The same build booted fine right after (cpar3b) -> one-off guest stall, not this change;
               log kept: bench_log_cpar3_STALL_full.txt. Tools for the next one (no debugger installed):
               kyty_tools\thread_sample.ps1 (rip + stack words in modules), thread_regs.ps1 (registers + code
               bytes) - run them BEFORE the script's time limit kills the process.
             cpar4 (title, part 1 active for 0xa1a5/0xcd5a): clean, picture right.
             cpar5 (gameplay, all parts): clean; trace seq_cpar5_0.txt: F = 0, T 233, t (ahead) 11505, X 63,
               C 3398 (was ~11000); batches 5-6k per 2 s, ~80% of dispatches join a run without a check.
             cpab1 = THE MEASUREMENT (run_chainpar_ab.ps1 + ab_after_chainpar.ps1: same boot, no-wait on
               throughout, chainpar file A B B A x3, fatal 0, errors 0, pictures on/off both right:
               _diag_screens\chainpar_on_113003.png / chainpar_off_113321.png):
                 cycles 1+2 (cycle 3 is polluted: two 7 s driver compiles of split program 0x1a04, cs #548/#549,
                 landed in its "present" segments):
                 off: 9.16 fps, thread 10.95 us/op (wait 2.07), gpu 10.79 us/op
                 on : 11.57 fps, thread 10.49 us/op (wait 1.61), gpu  6.99 us/op
                 = FPS +26%, GPU per operation -35%, thread -4%. All six segments each: on 13.25/10.92/10.32/
                 11.80(/7.83/11.08) vs off 9.72/9.75/8.72/8.45/8.60/8.58; means over all three cycles 8.97 ->
                 10.87 fps (+21%), gpu 11.11 -> 7.07 us/op.
                 GPU busy by guest queue: compute 330 -> 106 ms/s (-68%), graphics 404 -> 447.
               WITH THE SWITCH ON THE EXECUTION THREAD IS THE LIMIT AGAIN: busy 860-970 ms/s (off: 600-780).
               Also on: sync downloads up (download commands 284 -> 644 per 2 s, 69 -> 192 MB), a194 walker
               waits ~65-130 per 2 s at 3-4 ms each (300-430 ms per 2 s; "written by: other copy").
             COMMITTED LOCALLY 12-24 ~11:55: 90598784 "Compute batches (opt-in): the dispatches of one program's
               run execute side by side" (16 files; patch copy patches\chain_side_by_side_2026-12-24.diff).
               LOCAL HEAD = 90598784 (ten local commits on fork fd42ec33). Default-path check (run_plain_pair
               -New cpab1 -Base nwab3, switch off): 12.67 vs 12.29 fps, 9.76 vs 10.33 us/op, both clean.
               (Plain was 9.8 fps this morning in "the same" scene: see GAMEPLAY SCENE VARIANTS - cross-boot
               fps means nothing, only same-boot switches.)
             THE LOAD STALL (12-24, THREE boots: cpar3, ab3a, ab3b = 3 of ~10 gameplay boots with the by-address
               switches; one unexplained "never reached gameplay" on 12-23 was probably the same): the game stops
               submitting while loading (cpar3: at the menu's first compute programs; ab3a/ab3b: loading into
               gameplay), GPU idle, queues empty, no error; ONE game thread spins. Captured by the new watchdog
               (kyty_tools\stall_watch.ps1, started by rec_boot.ps1: 8 heartbeats with equal ticks and empty
               queues -> thread_sample.ps1 + thread_regs.ps1 -> kyty_tools\stall_<tag>.txt, then stops the
               emulator; log -> bench_log_<tag>_STALL_full.txt). SAME LOOP every time: rip 0x903f0147b..4c9 =
               "while (obj->vfunc[7]() < target) { pause x50; ... }", obj = rbx 0x1200006850 (vtable
               0x90926a038), target r13 = 0x21570060007b = (ctx << 32) | (N << 20) | 0x7b: the game polls a
               64-bit sync counter (a label) for a value that never arrives.
               HYPOTHESIS (from reading ExecuteReleaseMem, NOT yet confirmed): labels to one address can swap.
               A label is queued (DeferLabelOperation, lands when its work completed); a LATER label to the
               same address takes the immediate path when its bytes have become "GPU-modified" since (a shader
               binding over the page: by-address windows / megabyte bounds make that likelier) -> written at
               once -> then the queued OLDER label lands on top. Same lesson as 12-21 ("label writes to one
               address swap -> game waits forever").
               GUARD BUILT (uncommitted, default path!): QueuedLabelOvertaken (immediate write voids queued
               labels to the address: g_label_overtaken[vaddr] = serial floor) + QueuedLabelLands (a queued
               label below the floor is not written; its interrupt still fires); "[label] 0x..: value .. is
               written at once while value .. is still queued" (first 24) + "[diag] labels so far: N written
               at once ..., M queued labels did not land" with the heartbeat. IF THESE LINES NEVER APPEAR THE
               HYPOTHESIS IS WRONG - then use the watchdog's dump to find what vfunc[7] reads (extend
               thread_regs: object bytes at rbx, vtable, code at [vtable+0x38]).
               RESULT: ab3c (with the guard) STALLED AGAIN, 0 "[label]" lines, counter never fired -> THE LABEL
               SWAP IS NOT THE CAUSE. (Guard kept anyway: it closes a real ordering hole.) ab3d and cpabp1
               booted fine. STALL COUNT 12-24: cpar3, ab3a, ab3b, ab3c = 4 of 12 gameplay boots WITH
               kyty_rtbuf_on + kyty_rtbufw_on + kyty_window_nowait_on; 0 of 3 plain boots (and none ever seen
               in plain mode). CAUSE STILL UNKNOWN; next evidence is in place: the heartbeat dumps the last 160
               label events ("[label] the last label events") when the game stops submitting, and
               thread_regs.ps1 dumps the polled object (rbx), its vtable and the code of vtable+0x38.
               COMMITTED 12-24 ~13:10: fffa8d6b "Labels: a queued label does not land on top of a later one;
               label history for stalls". LOCAL HEAD = fffa8d6b (ELEVEN local commits on fork fd42ec33).
             THREE-STATE TEST (run_ab3.ps1 + ab3_after.ps1: plain | plain + chainpar parts 2/4/8 | full stack, one
               boot, kyty_rtbuf_pause + kyty_chainpar_on toggled, P F B B F P x2) = ab3d, errors 0:
                 plain (default programs, fences)        : 11.28 fps (11.80 without its first segment, which
                                                           paid the switch-over), gpu 7.99 us/op, thread 12.45
                 full  (by-address + no waits + chainpar): 13.90 fps, gpu 5.70, thread 9.46
                 batch (default programs + chainpar 2/4/8): 15.06 fps, gpu 5.44, thread 9.05
               => *** THE BATCH RULES ON THE DEFAULT PROGRAMS BEAT THE FULL BY-ADDRESS STACK. The by-address /
               no-wait machinery (rtbuf, rtbufw, window_nowait) is NOT needed for this gain and is where the
               load stalls are. ***
             cpabp1 = DEFAULT PROGRAMS + ALL PARTS (run_chainpar_ab.ps1 -Plain + ab_after_chainpar_plain.ps1:
               pipeline switches only, chainpar file A B B A x3, errors 0, picture right
               (_diag_screens\chainpar_plain_on_130154.png)): clean segments off 12.08 / 13.42 / 11.98 fps,
               on 16.72 / 14.67 / 14.00 / 15.13 = +22..23% FPS; gpu per op 7.74 -> 5.33 (-31%); thread per op
               10.15 -> 8.85 (-13%; wait 2.8 -> 1.45). (Three segments are scene events, not the switch:
               fps 8.75 / 1.10 / 7.95 with cpu 20-26 us/op, ops/frame up to 20660 = the respawn reload.)
               Only 0xa1a5 / 0xcd5a asked for flat-by-address there (the chain's fills come with no-wait).
             CHAINPAR FROM THE START OF A BOOT, DEFAULT PROGRAMS (run_chainpar_boot.ps1, run_soak.ps1):
               cpboot1: STALLED EARLY (host ticks 26025, before the title; the game stopped submitting about 10 s
                 after its first loading phase began; NOT captured: watchdog and label dump needed 50000 ticks
                 then - both now 10000). cpboot2: fine, 14.38 fps, gpu 5.57 us/op.
               SOAK (13:35-14:25, six boots alternating): on 15.84 / 13.89 fps (+ one boot whose 20 s window
                 fell into 8-10 s driver compiles of split program 0x1a04: first boot after a build, caches
                 empty), off 11.79 / 11.19 / 11.79. ALL SIX reached gameplay, no stall, no device loss.
               => from-the-start tally 12-24: chainpar on 4 of 5 boots fine (1 early stall), plain off 6 of 6.
                 Too few to say the switch is involved; the four other stalls had it OFF. CAUSE OF THE LOAD
                 STALLS STILL UNKNOWN.
             COMMITTED bc38809c ([diag] label history threshold). LOCAL HEAD = bc38809c (TWELVE local commits on
               fork fd42ec33). Installed exe = HEAD (exe\soak.exe). Machine clean, GPU clock 2850.
             *** USER 12-24 ~14:35: "Go on with fixing the stall. Than do the comparison again".
             *** THE LOAD STALL - CAUSE FOUND (12-24 ~16:00), from two captured stalls (run_stallhunt.ps1 -Mode
               address: hunt4, huntb3; stall_<tag>.txt + "[label]" history in bench_log_<tag>_STALL_full.txt):
               - the game spins in "while (obj->vfunc[7]() < target)" with vfunc[7] = "mov rax,[rdi+0x40]; ret",
                 obj = 0x1200006850 -> it polls the 64-bit END-OF-PIPE LABEL at 0x1200006890 (a per-frame
                 sync counter: (frame << 32) | (6 << 20) | step; it waits for step 0x7b);
               - the labels with 0x7b, 0x7c, 0x7d and the frame's last one DID land - and AFTER them 89 OLDER
                 labels (issued earlier, queued serials lower) landed, leaving step 0x76 (or 0x25) in memory:
                 QUEUED LABELS LANDED OUT OF ORDER.
               - WHY (code): label landings reach the execution thread as "urgent commands" (GuestGpu::
                 SendCommand from the scheduler's priority thread). RunUrgentCommands takes a batch and runs it
                 in order; a command of it that waits for the GPU (a game fault's download: ExecuteWhile) ran
                 the commands that ARRIVED LATER (and operations) BEFORE the rest of its own batch. Batch =
                 [fault F, labels A1..A89]; F waits, executes operations, their labels B1..B35 arrive and
                 land; F ends; A1..A89 land last -> the label goes backwards -> the game waits for ever.
                 Needs a game fault that waits + labels queued behind it in the same batch = timing, hence
                 intermittent, likelier the busier the fault path (by-address switches: 5 of ~19 boots).
                 NOT caused by chainpar or by-address code; it is in the staged pipeline (kyty_pipeline_on,
                 since 12-22/23) - plain pipeline boots can hit it too (the 12-23 "never reached gameplay").
               FIX (uncommitted at the time of writing): ExecuteWhile first runs the rest of the caller's batch
                 (m_urgent_now / m_urgent_next, in order), then later arrivals, then operations;
                 "[diag] commands so far: N ran inside a waiting command of their batch".
               RULED OUT ON THE WAY: (1) a label written at once overtaken by a queued older one (guard
                 fffa8d6b, never fired); (2) GPU bytes copied back over the label (readback publish / download):
                 probe built (BufferCache::NoteLabelAddress + WriteBackingKeepingLabels, counters "labels kept
                 where a copy of GPU bytes held other data") - REMOVE IT IF ITS COUNTERS STAY 0 in the soak.
               SOAK OF THE FIX (15:45-17:01, run_stallhunt.ps1 -Boots 8 -Name fixa -Mode address = the switch
                 set that stalled ~1 boot in 3): 8 OF 8 REACHED GAMEPLAY, no stall, no device loss, 0 "OUT OF
                 ORDER" lines; "commands so far" = 185k..246k per boot (the path is hit all the time: it was the
                 timing of WHICH labels sat behind the fault that decided). Readback-probe counters stayed 0 in
                 all eight -> PROBE REMOVED (kept as patches\label_readback_probe_2026-12-24.diff). The 60
                 "holds 0x0 ... something else wrote it" lines per boot = the game clearing its own labels
                 (check now ignores 0). Scratch patch p10.py.
               COMMITTED d0ee9973 (local; patches\urgent_command_order_fix_2026-12-24.diff). LOCAL HEAD =
                 d0ee9973 (THIRTEEN local commits on fork fd42ec33). Installed exe = HEAD (exe\fixcb2.exe).
               COMPARISON AGAIN on the fixed build (run_fix_compare.ps1 -Name fixc, 17:02-17:42, all four boots
                 reached gameplay, errors 0, no stall, pictures right):
                 fixc3 (three states, one boot, 4 segments each): plain 11.86 fps, gpu 7.89 us/op, thread 10.48
                   (wait 3.08); full by-address stack 13.05, 5.86, 10.10 (first segment 14.98, the later three
                   12.0-12.7); batch = default programs + chainpar 14.37, 5.60, 9.04 (wait 1.79) => batch
                   +21% fps, GPU -29%, thread -14% vs plain, and again ahead of the full stack (as ab3d).
                 fixcp (default programs, chainpar A B B A x3): three segments are scene events (cpu 15-20
                   us/op: 5.97 / 7.33 / 8.63 fps); clean off 12.00 / 11.50 (+ 10.33 / 10.68 with cpu a bit up),
                   clean on 13.28 / 16.83 / 14.67 / 14.15 / 13.32 = 14.45 => +23..30% fps; gpu/op ~8.0 -> ~5.2
                   (-35%); compute-queue GPU busy 234 -> 93 ms/s; barriers in batches 10920 -> 84 per 2 s.
                 fixcb1 / fixcb2 (chainpar on from the start): 14.75 / 13.86 fps, gpu 5.38 / 5.89 us/op, thread
                   8.91 / 9.23. (fixcb2's end screenshot is black at fps 15, frames advancing = taken in the
                   death/respawn fade of the scene, my reading; fixcb1 and the A/B pictures are right.)
                 STALL TALLY AFTER THE FIX: 12 gameplay boots, 0 stalls (before: 7 in ~27).
               *** USER 12-24 ~17:50: "Yes Push and make the better combination the Default.. how should we
                 proceed?" -> PUSHED: fork = d0ee9973 (fd42ec33..d0ee9973, branch wolverine-amd-fixes).
                 DEFAULT-ON (patch p11.py): recording thread + pipeline + resolve thread + chainpar are ON
                 without any file. OPT-OUT: files C:/Dev/kyty_recordthread_off, kyty_pipeline_off,
                 kyty_resolve_off (start-up; or env KYTY_RECORD_THREAD=0 / KYTY_PIPELINE=0 / KYTY_RESOLVE=0),
                 kyty_chainpar_off (polled; or KYTY_CHAINPAR=0). Chainpar only runs with the pipeline
                 (GpuPipelined(): the measured combination). The old *_on files are ignored now (scripts that
                 still create them are harmless; rec_boot.ps1 -Off = the default = everything on).
                 Thread split (kyty_threadsplit_on) still turns the pipeline off; kyty_asyncqueue_on the
                 recording thread. By-address stack (kyty_rtbuf_on / rtbufw_on / window_nowait_on) stays
                 opt-in. NOTE: default-on applies to EVERY game; only Wolverine was tested.
                 CHECK: run_default_check.ps1 -Name dflt (+ ab_after_default.ps1: opt-out file A B B A,
                 absent = default = on, present = off).
                 RESULT (dflt, 17:49-18:18, exit 0, no stall, no leftovers): opt-out title = 0 [record] /
                 [pipeline] lines, 14649 conflict barriers, 0 joined; default title = lines present, 46994 of
                 54760 dispatches joined a run. (Title fps 17.25 vs 12.46 = DIFFERENT VARIANTS, 70 vs ~160
                 distinct targets: not comparable, as noted 12-23.) Gameplay A B B A with the OPT-OUT file
                 (clean segments): default 15.42 / 13.15 / 13.83 = 14.1 fps, gpu 5.4 us/op; chainpar_off 11.33 /
                 11.67 / 13.00 / 11.67 / 11.23 = 11.8, gpu 7.9 (three segments = scene events, cpu 13-24
                 us/op; one 7.70 fps with 46k ops/s). Second gameplay boot 14.11 fps, gpu 5.40, thread 9.27.
                 COMMITTED fadc5d25 (local, NOT pushed: fork = d0ee9973). Installed exe = fadc5d25.
               *** USER 12-24 ~18:10: "Start with the profiled boot, then the chain dispatches. Make 30 FPS
                 the new goal" => GOAL = 30 FPS (was 60). From ~14.4 fps (69 ms/frame: execution thread ~65 ms
                 = 52 cpu + 13 waiting; GPU ~40 ms) that is 33 ms/frame: thread x2, GPU x1.2.
                 ORDER: (1) profiled boot on the new default (run_profile_default.ps1 -Name dprof; focus
                 profiles of ExecutionThread / DispatchIndirectPass / DispatchDirectPass / GetComputeProgram /
                 ExecutePreparedDraw), (2) make a RUN of chain dispatches cheap on the CPU (one program repeated
                 per object: do the per-program work once per run), (3) thread split by guest queue = the
                 structural lever, still parked.
               PROFILE OF THE NEW DEFAULT (12-24 ~19:00-19:45; dprof = polluted by driver compiles, dprof2 = clean,
                 fps 14, profile_dprof2_game_*.txt, wall-clock samples of the execution thread):
                 compute dispatches 34% (DispatchIndirectPass 21 + DispatchDirectPass 13), draws 24.5% (prepare
                 state 12, execute 12), commands from other threads 14.5%, idle 3.6%. ACROSS THEM: the walker's
                 slow load -> download -> wait = 18.6% of the thread (blocked in the driver wait 13.9% self), and
                 it sits in GetComputeProgram (12.8 of DispatchIndirectPass's 22.4; PrepareBda 3.6, RebindBuffers
                 2.1, StampWrites 1.1, CommitBindings 0.7, everything else < 1): THE PER-DISPATCH BOOKKEEPING IS
                 SMALL, THE WAIT IS THE ITEM. Log: "walker waits by reader": 0x0f28 600-1000 waits = 300-340 ms
                 per 2 s (15-17% of the thread), every other reader < 25 ms. Other self costs: memcpy-like
                 (_NLG_Return2 label) 10%, NtProtectVirtualMemory 7%, NtCreateEvent 2.2%.
                 Per state of fixc3 (seg_lines.py): plain 0x0f28 440-480 ms/2 s; batch 250-340; full stack 20-110
                 in good segments but 270 (a194) + 190 (fb3c) in others, and +1.1 us/op CPU.
               WHY 0x0f28 WAITS PER OBJECT: its load S+0x50 is pending after fb3c's run; each walk downloads its own
                 512 KB window (ReadMemory -> DownloadBufferMemory) = one GPU round trip per object (median
                 0.1-0.35 ms), ~28 per frame. The fb3c run is complete before the 0x0f28 run begins (trace).
               BUILT 12-24 ~19:40 (patch p12.py, UNCOMMITTED): BufferCache::SyncByReadback - a walker load of
                 GPU-written untracked bytes uses the LABEL READBACK PATH: RecordReadback() takes every untracked
                 range written so far (or the batch a label already recorded is found by seq + coverage), ONE
                 Wait(tick), then PublishReadback of all batches up to it IN ORDER (the staging ring's tail).
                 Exact (same bytes as a download, earlier and together). Falls back to the download when the
                 bytes are tracked / unstamped / in no batch / still GPU-written. ReadbackBatch::tick added.
                 Off: file C:/Dev/kyty_readbacksync_off (polled) or KYTY_READBACK_SYNC=0. Diag line
                 "[diag] readback sync 2s". Scripts run_rbsync.ps1 (-Build, -Title), ab_after_rbsync.ps1.
                 NEXT IF IT WORKS: record + submit the batch right after the WRITER's run ends (proactive), so the
                 reader's wait covers only real GPU lag; the same for game read faults.
               RESULT SyncByReadback (rbs1 title clean; rbs2 gameplay A B B A, errors 0): ONLY +1-2% (on 14.2-14.9
                 fps, wait 1.50 us/op; off 14.0, 1.82): 30-40 loads / 2 s took the batch, 1100-2000 / 2 s were
                 "tracked" -> S+0x50 LIES IN A TRACKED RANGE (a megabyte bound with the written-page bitmap), which
                 the label readback leaves out on purpose. NOT COMMITTED; saved as
                 patches\readback_sync_walker_2026-12-24_SMALL_GAIN.diff and taken out of the tree.
                 Also seen: "write track: writer wait 1 ms (2627 of 2673 already done)" = THE GPU IS NOT BEHIND at
                 these waits: the cost is the round trip of the copy itself (side copy: submit + fence wait,
                 0.1-0.5 ms each), not GPU lag. And the label readback copies 1.6-2.9 GB per 2 s (55 MB a frame)
                 -> its publish = most of the 14.5% "commands from other threads" (LEVER FOR LATER: read back only
                 what the game reads).
               SECOND DESIGN, BUILT 12-24 ~20:30 (patch p13.py, UNCOMMITTED): CPU-READABLE GAME BUFFERS + DIRECT
                 READ. The device has only two heaps (14.9 GB RAM share, 23.2 GB VRAM) = resizable BAR: all video
                 memory is host-visible (the write-track bitmap already lives in such memory). Buffer ctor
                 host_readable -> explicit memory types DEVICE_LOCAL|HOST_VISIBLE on a device-local heap >= 4 GB,
                 VMA MAPPED; falls back to plain device-local when the allocation fails. BufferCache::ReadDirect
                 (hook in ReadMemory for walker reads <= 256 B): wait for the newest tick that wrote the bytes'
                 pages (page ticks + large marks; mostly done already), tracked bytes: the page's bit in the
                 write-track bitmap decides (clear = guest memory is right, no copy), read the bytes from the
                 mapping, TryWriteBacking, subtract the bytes from m_gpu_modified_ranges / m_tracked_ranges,
                 unmark the tracker page when nothing GPU-written is left in it. Exactness = the same bytes and
                 the same bit rule as DownloadBufferMemory, for fewer bytes.
                 OPT-IN: start-up file C:/Dev/kyty_mappedbuffers_on (or KYTY_MAPPED_BUFFERS=1); pause at run time:
                 C:/Dev/kyty_directread_pause. Diag "[diag] direct reads 2s", "[mapped] ...". Scripts
                 run_direct.ps1 (-Build, -Title), ab_after_direct.ps1.
               RESULT mapped buffers (dir1 title: clean, picture right, all buffers mapped, VRAM heap only; dir2
                 "gameplay": THE CONTINUE KEY PRESS WAS MISSED - the boot sat in the Continue menu, its A/B is the
                 menu and says nothing about 0x0f28). BUT dir2 showed: "[mapped] buffer of 0x12e6cc000 ... 0x18437c000
                 bytes not created CPU-readable: ErrorOutOfDeviceMemory" = THE 5-6.5 GB HEAP BUFFERS (where the
                 chain's objects live) CANNOT BE HOST-VISIBLE on this driver (vulkaninfo: maxMemoryAllocationSize
                 2 GB; type 2 = DEVICE_LOCAL|HOST_VISIBLE|COHERENT on the 24 GB heap; plain device-local takes
                 6.5 GB anyway). => MAPPED GAME BUFFERS RULED OUT for the chain. Not committed; saved as
                 patches\mapped_buffers_direct_read_2026-12-24_BIG_BUFFERS_NOT_MAPPABLE.diff, out of the tree.
                 Also learned there: at the title 50k loads / 2 s hit tracked-but-unwritten pages -> settle such a
                 page whole (kept in the third design).
               THIRD DESIGN, BUILT 12-24 ~21:10 (patch p15.py, UNCOMMITTED): HOT READS = BufferCache::ReadHot. The
                 dword addresses walker loads waited for are remembered (m_hot_reads, slot each in a 128 KB mirror
                 Download buffer, forgotten together after 60 s or 16384). A load without a fresh copy records ONE
                 batch: copyBuffer of every remembered dword that is GPU-written and has no copy newer than its
                 page's write sequence (NewestWriteSeq; pages with unstamped writes skipped), one Wait(tick); later
                 loads of the run find their copy fresh and its tick done -> read from the mirror. Tracked page:
                 the write-track bit decides (clear = guest memory stands, the page's tracked ranges are settled
                 whole). Then TryWriteBacking + subtract the dword from m_gpu_modified_ranges / m_tracked_ranges.
                 Works on any device (no mapping of game buffers). OPT-IN: polled file C:/Dev/kyty_hotreads_on (or
                 KYTY_HOT_READS=1). Diag "[diag] hot reads 2s". Scripts run_hot.ps1 (-Build, -Title),
                 ab_after_hot.ps1, run_hot_both.ps1 (title, then gameplay only if the title had no fatal line).
               TEST SCRIPT CAVEAT (again): a gameplay boot whose Continue key press is missed sits in the menu at
                 ~21 fps, ops/frame ~4900, "14 distinct targets" - CHECK ops/frame ~7200 AND the screenshot before
                 reading an A/B.
               RESULT hot reads (hot1t title clean; hot1g gameplay A B B A, a real gameplay boot, ops/frame ~7400,
                 errors 0): FAR SLOWER ON - 13.7 fps off vs 0.2-6.5 on (thread 20-63 us/op; 700-2000 batches AND
                 waits per 2 s; addresses remembered grew to 14k; fb3c 1077 waits 2.5 s per 2 s). It recovered at
                 once with the file gone (no hang, no device loss). WHY (mine, from the diag): (1) the window
                 download has a SIDE EFFECT the chain lives on - it settles 512 KB at once, so the walker's other
                 loads of the object are clean; with dword-granular settling every one of them is a slow load of
                 its own; (2) freshness by page sequence + LARGE MARKS: a megabyte tracked bound of the next
                 dispatch makes every copy inside it stale -> a batch and a wait PER DISPATCH. The old path
                 answers those from the bitmap ("all clean" windows, no round trip).
                 NOT COMMITTED; saved as patches\hot_reads_mirror_2026-12-24_SLOWER_wait_per_dispatch.diff.
               => RULED OUT 12-24 FOR THE 0x0f28 WAIT: (a) label-readback batch for the walker (tracked ranges are
                 outside it: +1-2%), (b) CPU-readable game buffers (the 5-6.5 GB heap buffers cannot be
                 host-visible), (c) dword mirror "hot reads" (loses the window's bulk settle: far slower),
                 (d) wide 32 MB windows (earlier: opt-in, suspected device losses), (e) guessing the value (W1).
                 WHAT IS LEFT, exact: BATCH THE WINDOW DOWNLOADS THEMSELVES - remember the 512 KB windows walker
                 loads waited on; when one is downloaded, record the copies of every remembered window that is
                 GPU-written in the same command buffer (DownloadBufferMemory in a "deferred" mode: no side copy,
                 no wait, its publish closure kept), ONE wait, then all publishes + unmark/RestoreLazy per window;
                 m_fast_fault_blocked++ meanwhile. Same bytes, same bit rule, same settle granularity as today,
                 one round trip per run instead of per object. Touches the hairiest function of the cache
                 (bits update, nest/hand-over paths must stay off for the deferred windows). Expected <= +10%.
                 NOT STARTED - asked the user.
               TREE = fadc5d25 (clean); installed exe rebuilt from it (build task after the hot-reads run).
               *** USER 12-24 ~22:00: "Go to the label readback next".
               LABEL READBACK (docs/readback-redesign.md, phases 1+2 = honest labels + background readback of
                 EVERY untracked written range <= 4 MB at every label; 12-16). Earlier verdicts: "restricting it
                 was tried (phase 3 / 3b: slower)" = that was the TRACKED ranges (collector), at the title, with
                 the old single thread; the user's idea of 12-16 "copy only what the CPU reads (learn regions
                 from faults)" was never built for the UNTRACKED label readback. Costs today: publish memcpy
                 ~7% of the execution thread (RunUrgentCommands -> BufferCache), 54k tracker pages released per
                 second (protect/unprotect: NtProtectVirtualMemory 7% self), GPU copies ~0.8 GB/s.
               BUILT 12-24 ~22:20 (patch p16.py, UNCOMMITTED): LAZY READBACK. RecordReadback keeps only the parts of
                 its ranges that lie in 64 KB chunks a CPU access met GPU-written (BufferCache::NoteReadbackWanted,
                 called in ReadMemory when the region is GPU-modified: game read faults, game write faults,
                 emulator reads incl. the walker). A chunk stays wanted 30 s, doubling each time it is met again
                 after it lapsed (max 16 min). Left-out ranges stay GPU-written + protected: an access faults and
                 downloads its 512 KB window as before the redesign -> exact either way. OPT-IN: polled file
                 C:/Dev/kyty_lazyreadback_on (or KYTY_LAZY_READBACK=1); safe to toggle at run time. Diag
                 "[diag] lazy readback 2s". Scripts run_lazy.ps1, ab_after_lazy.ps1, run_lazy_both.ps1.
                 WATCH: more faults / bigger window downloads may eat the gain (the walker's window download
                 copies everything GPU-written in its 512 KB).
               RESULT lazy readback v1 (lazy1t title clean; lazy1g gameplay A B B A, errors 0): readback 2000-2500
                 MB -> 156-172 MB per 2 s (-92%), pages released 110-143k -> 16k, page protection changes 270k ->
                 170k; GAME FAULTS UNCHANGED (write faults 161-222 vs 170-188 per 2 s) = the game reads almost
                 none of it. BUT 0x0f28's waits 381-457 -> 1131-1207 per 2 s: its 512 KB window download now
                 brought the neighbours' untracked ranges (126 KB each time) that the label readback used to
                 clean in the background. Net: cpu/op 6.90 -> 6.15 (-11%), wait 2.01 -> 2.51, fps 14.49 -> 15.10
                 (+4%).
               v2 (patches p17.py + fix; UNCOMMITTED): THE WINDOW DOWNLOAD LEAVES THEM TOO. ReadMemory sets
                 t_lazy_download {active, the access's 4 KB pages}; DownloadBufferMemory takes it for itself (nothing
                 nested sees it) and, chunk by chunk, leaves untracked GPU-written pieces that are in no wanted
                 chunk and off the access's pages: not copied, not subtracted; the rest of the run is settled as
                 always; ReadMemory then calls SettleDownloaded (pages between the remaining ranges only) instead
                 of unmarking the whole window. The access's own pages are always brought whole (no page is
                 unprotected with GPU-written bytes on it).
                 RESULT v2 (lazy2t title clean; lazy2g gameplay A B B A, errors 0), clean segments: off 13.98 /
                 12.88 / 14.92 / 13.30 = 13.8 fps, thread 9.29 us/op (cpu 7.30 + wait 1.99); on 14.50 / 14.63 /
                 15.00 / 15.13 / 14.83 = 14.8 fps, thread 8.73 (cpu 6.15 + wait 2.59), gpu 5.2 vs 5.6
                 => +7% FPS, CPU PER OP -16%. 0x0f28's download COUNT is back (343 vs 311-471 per 2 s) but each
                 wait is longer (1.3 ms vs 0.7-1.0): the thread is faster, so the GPU is further behind at the
                 sync point ("the wait moves"; GPU 5.2 us/op vs thread cpu 6.15 = nearly GPU-bound at the sync).
                 Game faults unchanged. Screenshot at +30 s is taken with the switch OFF; end screenshot = death
                 fade (red health bar, black) as in earlier runs. Boot with KYTY_LAZY_READBACK=1 from the start
                 running (lazy3).
               OTHER FORK RE-CHECK 12-24 (user asked): Z0mbieee547/KytyPS5-zm-perf - no push since 12-21 (v9), GPL-2.0.
                 Its Tried_Tested.md (not read on 12-22): global ReBAR buffers = "worse perf, do not re-try";
                 read window 4 KiB instead of +-4 MiB = -5.1% (waits moved to the game's threads); eager readback
                 only of 64 KiB "hot" windows the CPU keeps reading (HotRead / EagerReadback / IssueEagerReadbacks
                 in its bufferCache) = the same idea as lazy readback; "perf_async_caller_dl" (ReadMemory ->
                 async download, copy tick deferred off the GPU thread) +3.6..6% = candidate to compare with our
                 5716111d; batched eager readbacks flat; deferring the prefetch at slice boundaries -2%.
               *** USER 12-24 ~23:10: "Make it the default once the boot is clean". lazy3 (KYTY_LAZY_READBACK=1 from
                 the start): errors 0, no stall, readback 150-280 MB per 2 s, game faults as always; its slow
                 segments = 10 s split-pass compiles (scene events). Default-on A/B with the OFF file (lazyd1g,
                 clean segments): on 13.3 fps, cpu 7.41 us/op; off 12.7, cpu 8.37 => +5%, cpu -11.5%.
               PICTURE SCARE + RESULT: screenshots of lazy-on boots showed LOGAN WITH BARE LEGS (skin-coloured legs
                 with the leg straps; trousers not drawn or drawn as skin). USER 12-24: "No he does not [lose
                 them]. But we have a rendering issue from the start we never fixed. Maybe the cause is the
                 same". SERIES (run_shots_series.ps1 / run_lazyshots.ps1 / ab_after_lazyshots.ps1, 7 screenshots
                 10 s apart per boot, contact sheets by make_sheet.ps1 in _diag_screens\series_<tag>\):
                 BASELINE boots (lazy never on) show the bare legs too (base1 tiles 3+7, base3 tile 3; base2 no
                 lit frame), lazy-on boots the same way (baseon1 tiles 1,2,5), lzs1 none => AN OLDER RENDERING
                 FAULT, INTERMITTENT WITHIN A BOOT, NOT lazy readback. (Seen only when he is lit and walking;
                 the crouched silhouette frames are too dark to tell.)
               COMMITTED 2e509c05 (local): lazy readback = DEFAULT (off: C:/Dev/kyty_lazyreadback_off, polled, or
                 KYTY_LAZY_READBACK=0; [diag] C:/Dev/kyty_lazywindows_off = window part off). Patch copy
                 patches\lazy_readback_2026-12-24.diff. LOCAL HEAD = 2e509c05, fork = d0ee9973 (two commits not
                 pushed: fadc5d25 default pipeline+chainpar, 2e509c05). Installed exe = HEAD (exe\lazyd2.exe).
               BARE LEGS - CANDIDATE: the NO-WAIT CENSUS (default with the pipeline since 12-23, inexact, "to be
                 revisited"): a material function that newly appears is NOT shaded in that dispatch. Every
                 gameplay log checked (baseline too) has 1-4 "censuses with a function that was not recorded" in
                 ~25-30% of the 2 s windows. Cannot explain the DARK SKIN of 12-17 (older than the shortcut).
                 TEST RUNNING: run_census_shots.ps1 -Name cw -Boots 3 = boots with C:/Dev/kyty_splitnowait_off
                 from the start (census waited for), same screenshot series.
               RESULT census test (cw1-cw3, census WAITED for = exact, "split census memory / prediction" lines in
                 the logs confirm the mode): BARE LEGS IN ALL THREE BOOTS, in most frames where Logan is lit
                 (sheets _diag_screens\series_cw<n>\sheet_cw<n>.png) => THE NO-WAIT CENSUS IS NOT THE CAUSE.
                 Pattern over all series (11 boots): whenever he is lit and seen from behind, the trousers are
                 missing (bare buttocks / legs, the leg strap and the yellow harness are drawn); the frames that
                 looked "clothed" are dark silhouettes or dim. So probably ALWAYS missing = a garment that is
                 never drawn or drawn as the body under it; older than every change of 12-23/24.
                 NOT YET LOOKED AT (candidates, mine): the mesh-shader draws' cull of primitives with NaN/Inf
                 vertices (12-13, KYTY_MESH_CULL_INVALID_POSITION, counters with KYTY_DIAG_MESH_COUNT=1 - a SAFE
                 measurement; switching the cull off is NOT safe: huge triangles, GPU hang risk); a material
                 function / call-table target that is never recorded; the dark skin of 12-17 (arms / face in the
                 cabin + bar title scenes, parked) may be the same family. Asked the user whether to go after
                 the picture or on with fps.
               *** USER 12-24 late: "Go after the wrongly drawn arms first. Maybe it fixes the other issue as well."
               ARMS (dark skin, title scenes; notes of 12-14 / 12-17 further down: ruled out then = fingerprint
                 skipping, fpindex buckets, call table truncation, left-out material functions, heap format
                 refusals, selector fallback, wave64 LDS race). CLOSE LOOK 12-24 (_diag_screens\skin\
                 cabin_crop.png, balcony_crop.png; crop.ps1): shoulders are lit skin, forearms + outer upper arms
                 carry a near-black blotchy layer with fuzzy edges = where his arm hair is.
                 TITLE SCENE VARIANTS (random per boot; "N distinct targets" of the call table): 70 = cabin
                 interior WITH Logan, ~150-180 = balcony WITH Logan, 34 = cabin from outside (NO Logan, user
                 pointed it out), 14 = another one. run_sweep.ps1 reboots until >= 60.
                 RULED OUT 12-24: (1) ALPHA-TO-MASK (only the enable bit of DB_ALPHA_TO_MASK is decoded, dither
                 offsets ignored - true, but the game never uses it: 0 of ~29k draw states at the title, the
                 register is never written; diag removed, patches\a2m_diag_2026-12-24_NOT_USED_BY_GAME.diff).
                 (2) LOCATING BY SKIPPING MATERIAL FUNCTIONS DOES NOT WORK: KYTY_DIAG_SKIP_TARGET=1 + file
                 C:/Dev/kyty_skiptarget.txt (function address, ffffffffffffffff = all; pipelineCache.cpp) - with
                 EVERY function's passes not run (16k passes, fps 22 -> 28) the picture stays (sw1: 111
                 functions swept on the balcony, nothing changes; swall: all skipped, cabin unchanged) => what
                 the split passes write persists / is not what a missing pass blanks. Do not sweep them again.
                 RUNNING: sweep at DRAW level - KYTY_DIAG_SKIP_PS=1 + C:/Dev/kyty_skipps.txt (pixel shader hash;
                 renderDraw.cpp PrepareDrawRenderState returns false = draw dropped), one screenshot per pixel
                 shader (run_sweep.ps1 -After sweepps_after.ps1, sheets by make_sheet2.ps1). Idea: the dark
                 layer = forward-drawn hair cards / a decal layer; the pixel shader whose removal clears the arms
                 is the one to read (blend state, alpha, textures).
               RESULT DRAW-LEVEL SWEEP (swps1, balcony scene, 302 pixel shaders, _diag_screens\skin\swps1\
                 arms_0..5.png, zoom_215_219.png; the method WORKS - a dropped draw is gone at once):
                 * ps 0xb14fff1641466c02 (targets 0x1f, no blend) = THE ARM SKIN: dropped -> the arm is gone, only
                   sparse dots (the arm hair cards) remain => the hair is drawn right, THE ARM'S OWN G-BUFFER
                   DRAW is what comes out dark.
                 * ps 0x8f63240f0008a0c4 = head skin (dropped -> head gone, hair cards remain).
                 * ps 0xa69bed130df259d6 = the tank top: dropped -> the bare back under it is lit, normal skin
                   (so the torso skin shades right; arms and - per the user - face do not).
                 * ps 0x0af167fa44b82a3c = THE TROUSERS: dropped -> bare buttocks, exactly the gameplay fault =>
                   the body IS modelled under the clothes, and in gameplay the trousers' draw is missing or
                   killed (find it there with the same sweep).
                 All four write five targets (G-buffer), no blend. NEXT: read the arm shader against the torso
                 one - its textures / constants / kill - (KYTY_DIAG_DUMP_HASH dumps only at translation time:
                 modules from the shader store are not dumped; needs a forced retranslation or a dump at load);
                 then the gameplay sweep for the trousers.
                 UNCOMMITTED DIAG in the tree + installed exe: KYTY_DIAG_SKIP_TARGET (pipelineCache.cpp),
                 KYTY_DIAG_SKIP_PS (renderDraw.cpp); tools run_sweep.ps1, sweep_after.ps1, sweepps_after.ps1,
                 skipall_after.ps1, make_sheet2.ps1, crop.ps1.
               *** USER 12-24: "Go on with reading the arm shader".
               ARM SHADER, READ SO FAR (dump tools added, UNCOMMITTED: DiagDumpProgramSpirv at shader-store load
                 = KYTY_DIAG_DUMP_HASH now also dumps cached modules to install\_diag\PS_<hash>_<id>.spvasm;
                 "[psdump]" lines in renderDraw.cpp = images / buffers / samplers / user data / flat dwords +
                 DB_SHADER_CONTROL raw + depth / stencil state of the draws of those pixel shaders;
                 run_sweep.ps1 -After psdump_after.ps1 -Env KYTY_DIAG_DUMP_HASH=...):
                 * z218.png (shirt dropped): the back is lit normal skin; arms, neck, head are dark with lighter
                   blotches, and the dark ends in a sharp line where the shirt's armhole is = EXPOSED skin is
                   wrong, skin under clothing is right.
                 * arm 0xb14f.. and head 0x8f63.. = same shape (6 images, 17 buffers, 10 samplers, 1206 flat
                   dwords; code 0x11d26b0500 / 0x11d2047500); shirt 7 / 13 / 10 / 946; trousers 7 / 13 / 8 / 804.
                   Each has ONE all-zero image + one all-zero sampler (arm: image 0, shirt / trousers: image 2)
                   = an unused slot in the shirt too, not the fault. Direct images are tiny tables (32x32x128,
                   1x1s, 16x16); the material textures come through the image heap.
                 * translated modules: 18.7k-24.9k lines, ~50 samples, 1 kill, EarlyFragmentTests, 5 outputs -
                   same structure for all three.
                 * STATE IS IDENTICAL for all four: DB_SHADER_CONTROL 0x810 (z order 1, alpha-to-mask disable),
                   NO stencil, no z / stencil-value export. (The emulator does not decode the stencil-value
                   export bits 1 / 2 of DB_SHADER_CONTROL - true, but these draws do not use them.) => RULED
                   OUT: stencil tagging of skin, stencil export.
                 => the difference is in what the arm shader WRITES to the five targets, or in a later pass that
                   treats those pixels (skin lighting / subsurface) - my guess, unverified.
                 RUNNING: sweep of pixel shaders AND plain compute programs (KYTY_DIAG_SKIP_PS also arms
                 DiagSkipCompute in renderCompute.cpp, file C:/Dev/kyty_skipcs.txt; split and linked programs are
                 never skipped) in the CABIN scene (sweep_cfg.txt "60 100" = 70 material functions, Logan sits
                 still), sweepall_after.ps1; region_stats.ps1 = mean colour of a region per screenshot, sorted
                 by distance from the median -> the passes that change the arm.
               SWEEP RESULTS 12-24 night:
                 * swall2 (cabin, 136 pixel shaders + 60 plain compute programs): NO compute pass whose removal
                   makes the arms right; only cs 0x473056549fcafdb1 (all black = the lighting) and
                   0x6ce87a3580def680 (all dark) change the picture. The cabin title is NOT static (Logan gets up
                   and walks): region_stats.ps1 is confounded there - sheets by eye. (PowerShell trap: $x and $X
                   are ONE variable.)
                 * swback (balcony, shirt 0xa69bed130df259d6 dropped throughout, sweep_cfg.txt "140 200 <hash>
                   ps"; back_0..3.png): (1) dropping 0xb14fff1641466c02 removes torso AND arms = ONE skin shader
                   for both; (2) THE BACK IS LIT NORMAL SKIN FOR ~45 s AFTER THE SHIRT IS GONE (tiles 0-21), THEN
                   TURNS DARK + BLOTCHY AT ONCE AND STAYS (tile 22 on). => not the shader's code and not its
                   static inputs: something that ARRIVES LATER for skin that is in view. The earlier "covered
                   skin is right" was this delay.
                 HYPOTHESIS (mine, being tested): the more detailed mip levels of the skin textures, streamed in
                   once a surface is seen, hold wrong (dark) data in the emulator; the blotches = regions still on
                   a coarser level (a per-region residency / minimum-LOD map; the tiny 16x16 and 32x32x128 images
                   every material binds would fit). TEST: KYTY_DIAG_MIN_MIP=<n> (descriptors.cpp TextureViewInfo:
                   sampled views never use their n most detailed levels), boot mip3 = n 3 at the title,
                   shots_after.ps1 (screenshots at 0 / 15 / 30 / 45 s). If the arms are lit: find why streamed
                   levels are wrong (the texture cache's re-upload after the game fills a level: CPU write,
                   GPU copy - CopyToImage / InvalidateMemoryFromGPU exist -, or a tiling / residency detail).
               MIN-MIP TEST SO FAR (12-25 ~00:10): mip3 (all sampled views clamped) = large black blocks, useless
                 (the renderer's own mipped buffers were hit) -> the switch now only touches block-compressed
                 formats (BC1..BC7). mip3b: works (textures visibly coarser, nothing black) but the boot was the
                 BAR title scene (Logan in hat + long sleeves: arms not visible). SCENE COUNTS: bar = 150-163
                 material functions, OVERLAPS the balcony (147-179) -> only the CABIN INTERIOR (70) can be picked
                 by count (shots_cfg.txt "60 80"). mip3c (cabin, n = 3) was STARTED AND STOPPED: no result yet.
               *** USER 12-25 ~00:15: "Pause for now. I will tell you when to continue". PAUSED. Stopped my task;
                 no emulator, no switch files, GPU clock 2850.
                 TREE AT THE PAUSE: HEAD 2e509c05 + UNCOMMITTED DIAG ONLY (all opt-in by env): KYTY_DIAG_SKIP_TARGET
                 (pipelineCache.cpp), KYTY_DIAG_SKIP_PS + [psdump] (renderDraw.cpp), DiagSkipCompute
                 (renderCompute.cpp), DiagDumpHashWanted / DiagDumpProgramSpirv incl. the shader-store load
                 (pipelineCache.cpp, pipelineSerialization.cpp), DepthShaderControl::raw (hardwareContext.h,
                 pm4Handlers.cpp), KYTY_DIAG_MIN_MIP (descriptors.cpp). Installed exe = that tree.
                 TO RESUME: run_sweep.ps1 -Name mip3c -NoBuild -After shots_after.ps1 -Env 'KYTY_DIAG_MIN_MIP=3'
                 -Scale 0.7 (reboots until the cabin); arms lit = the streamed detailed levels hold wrong data ->
                 look at how the texture cache takes a level the game fills later; arms still dark = dump what
                 changes in the skin draw's inputs (image heap entries, buffers) at the moment the uncovered back
                 flips (swback: ~45 s after the shirt is dropped). Then the gameplay sweep for the trousers
                 (0x0af167fa44b82a3c at the title; its hash in gameplay may differ).
               *** RESUMED 12-25 ~03:45 (user: "GPU is free again, continue"). RESULTS, IN ORDER:
                 - mip3c (cabin, KYTY_DIAG_MIN_MIP=3): arms STILL dark + blotchy, and the white shirt turned dark
                   -> coarse levels do not heal it; the switch disturbs other textures, not conclusive by itself.
                 - TEXTURE LOG (KYTY_DIAG_TEXLOG=1, textureCache.cpp "[texlog]": insert / free / upload / copies /
                   CPU + GPU writes / view levels, with time): the game DOES stream levels (views with min lod
                   3.0 -> 2.0 -> 0); each step frees + re-inserts + re-uploads the image. Layout: tail first,
                   level 0 at the END of the texture's memory. No GPU copy into a texture at the title.
                   Oddity (not followed): an 8192x2048 BC6 image at 0x802a9fe0000 is inserted, uploaded and freed
                   1 s later, every ~10 s.
                 - TEXTURE AUDIT (KYTY_DIAG_TEXAUDIT=1, "[texaudit]": every 5 s the guest bytes of ~290 BC images
                   (0.6 GB) are hashed against the bytes they were uploaded from; =2 marks a stale one dirty):
                   0 MISSED WRITES over 4 min at the title. => STALE TEXTURE CONTENT IS RULED OUT (do not redo).
                 - "THE BACK FLIPS AFTER 45 s" WAS NOT A TIMED ARRIVAL: in the bar scene with the shirt dropped
                   (flip_after.ps1, 28 shots over 115 s) the CHEST stays lit skin the whole time while ARMS +
                   SHOULDERS + a band across the upper chest are black, with a sharp straight edge. In swback the
                   arms were dark from tile 0 as well; only the back changed at tile 22. Dropping the tile-22
                   shader (0xdd2bf78b2fec3dfc, a plain 4-target G-buffer draw) for 3 s in the bar scene changes
                   nothing (flip2_after.ps1) -> not a persistent bake. Why the balcony back turned dark at tile
                   22 is unexplained (maybe the dropped shirt still shadows / occludes it).
                 - psdump of the skin shader: its direct images are 4x4 placeholders + a 32x32x128 table; the
                   real material textures come through the IMAGE HEAP (so psdump cannot show them).
                 - NEXT (running 12-25 ~04:40): same shader, good draw (chest) vs bad draw (arms): [psdraw] lists
                   each distinct index count of a wanted pixel shader and writes its full inputs to
                   _diag/psdraw_<hash>_<index count>.txt; C:/Dev/kyty_skipdraw.txt "<hash> <index count>" drops
                   one mesh part (drawsweep_after.ps1, run ds1). Then diff the two input dumps.
                   RESULT: skin draws are mesh draws (index count 0; part id = hash of the vertex stage's large
                   buffers); Logan's whole body = ONE part (9667622), so no good/bad draw pair. Dead end.
                 - KYTY_HEAP_LAZY=0 (no lazy heap elements): arms still dark -> lazy elements RULED OUT.
               *** ROOT CAUSE FOUND + FIXED 12-25 ~04:50 (uncommitted at this line; see below for the commit):
                 THE SKIN'S TEXTURES COME THROUGH THE IMAGE HEAP, AND A HEAP TEXTURE WHOSE MEMORY IS ONLY PARTLY
                 MAPPED WAS HELD NULL (= reads black). descriptors.cpp ResolveTexture: "if (resource.heap &&
                 !IsMapped(address, whole size)) return null" (upstream 38c884e8 "keep image heap descriptors of
                 unmapped textures null"). Wolverine streams textures: levels stored smallest first, the MEMORY of
                 the detailed levels is mapped only when they arrive, MIN_LOD in the descriptor hides the rest
                 (e.g. 4096x4096, 10 levels, min lod 4.0 = memory mapped for levels 4..9 only). Every texture not
                 fully streamed in was therefore null: ~3300 selected heap elements without an image at the title
                 ("[heapnull]" census), -> 352 with the fix (348 = held render-target extents, as before).
                 FIX: the mapped levels have the layout of the same texture without its first levels (checked
                 level by level against the full layout); that smaller image is resolved, the view's base level /
                 count / min lod are rebased. Only 1 layer, no storage, no metadata, levels == physical levels.
                 Default ON; KYTY_HEAP_PARTIAL=0 = old behaviour; KYTY_DIAG_HEAP_PARTIAL=1 = "[heappartial]" list +
                 "[heapnull]" census (imageHeap.cpp Rebind). Also textureCache.cpp FindImage: the "one extent per
                 address for heap lookups" hold no longer applies to block-compressed textures (a streamed texture
                 gains levels at one address).
                 PICTURE: title bar scene, Logan's face / hands / arms are lit skin (before: black);
                 _diag_screens\skin\fix_compare\before_after.png. Sent to the user.
                 NOT COVERED (left null as before): partly mapped ARRAY textures (layers > 1; one seen: 4096x4096 x4),
                 textures with nothing usable mapped, and the "buried" rule (heap words of images freed by an unmap
                 stay null until the descriptor changes; 0 buried words at the title - check in gameplay).
                 Tools kept (opt-in env): KYTY_DIAG_TEXLOG, KYTY_DIAG_TEXAUDIT (textureCache.cpp), [psdraw] +
                 C:/Dev/kyty_skipdraw.txt (renderDraw.cpp), scripts flip_after.ps1, flip2_after.ps1,
                 drawsweep_after.ps1, run_fixp.ps1 (gameplay boot + 7 screenshots + census lines).
                 KYTY_DIAG_MIN_MIP removed (obsolete).
               *** COMMITTED 12-25 ~06:10 (LOCAL ONLY, push needs the user's OK): 6a8a56fa "[diag] Draw-level and
                 texture tools ..." and 8fd7493b "Image heap: sample the mapped levels of a partly mapped (streamed)
                 texture". HEAD = 8fd7493b; fork still at d0ee9973 (4 local commits ahead: fadc5d25, 2e509c05,
                 6a8a56fa, 8fd7493b). Patch copy: patches\heap_partial_mapped_textures_2026-12-25_FIX.diff.
                 *** PUSHED 2026-12-25 (user: "Yes, push"): fork/wolverine-amd-fixes = local HEAD = 8fd7493b.
                 Nothing local-only any more. Further pushes need a new OK.
                 GAMEPLAY CHECK: BOTH FAULTS GONE - Logan wears his full suit (trousers) in every screenshot of
                 the fix boots (series_fixp1, series_fixrplain); with KYTY_HEAP_PARTIAL=0 the bare leg is back.
                 _diag_screens\skin\fix_compare\gameplay_before_after.png. 0 device losses, 0 fatal in 7 boots.
                 SPEED: steady state unchanged (fix on: 12.3 / 12.4 / 14.6 fps, cpu 6.9-7.6 us per op; fix off
                 13.6). Texture cache 1950 images / 3.3 GB (before 1032 / 3.0 GB), no memory pressure.
                 FALSE ALARM, do not chase again: three boots looked slow (4-8 fps). They were NOT the fix and NOT
                 the diagnostics: in those boots Logan died and the level restarted ("TRASK OUTPOST - Back in
                 Action" card), and the measuring window fell into that.
                 NEW PERFORMANCE LEAD (older than the fix, seen in base1 / base3 / pprof logs too): in such
                 stretches the "[diag] image heap 2s" line shows tables=2 with table bytes ~427 MB (a view of
                 13.3 M probes), 0.6-0.8 M change probes and 20-25 M reread words PER SECOND, and fps halves
                 (8 instead of 14-16 in the same boot). = one shader's image table sized to a huge key domain
                 whose words keep changing. Not looked into yet; candidate for the 30 fps goal.
                 PRIOR WORK ON THIS TABLE (12-17, see "ImageHeap::Acquire ~31%" further down, do not redo):
                 it is table 0x10196c5400, 406 MB, step 32, count 13,329,056, sampled, not written, dimension 5,
                 specific to the sprint area; 25f3df6e stopped the "one span after 4096 ranges" re-probe, but
                 that fix was NEVER measured with the table present. Ideas noted then, not built: trim the table
                 to the range holding valid T#s; compare whole 8-dword entries (probe once per changed entry);
                 skip entries whose slot stays null. NOT YET KNOWN: whether the table or the heavier area is
                 what halves fps -> first a profiled stretch inside that phase.
                 *** USER 2026-12-25 (after the push): "Start with 2 then 3. Park 1" = the big-table phase is
                 PARKED (do not start it unasked). Order now: (2) batch the walker's 512 KB window downloads
                 (the 0x0f28 wait, design at "WHAT IS LEFT, exact" below), then (3) the CPU work per frame
                 (compute dispatches 34%, draws 24.5%; thread split by guest queue stays parked until asked).
                 *** WALKER WINDOW BATCH, BUILT + COMMITTED 12-25 ~10:50 (ab5455d5, LOCAL, OPT-IN: polled file
                 C:/Dev/kyty_windowbatch_on or KYTY_WINDOW_BATCH=1; default-on = the user's call; patch copy
                 patches\walker_window_batch_2026-12-25.diff; scripts run_wbatch.ps1 / run_wbatch_both.ps1 /
                 ab_after_wbatch.ps1).
                 FACTS FOUND FIRST (log fixrplain, per 2 s at ~14.6 fps): side copies are OPT-IN (kyty_sidecopy_on),
                 so EVERY sync download records its copy in the current command buffer and flushes: "flushed:
                 writer submitted" 1000-1377 (500-700 ms) = [walker:flat+desc4|submitted|0xfb3c 880-1300x
                 480-600 ms, ~70 KB each] = ~40 per frame at 0.45 ms, all AFTER fb3c's run finished; only ~1 per
                 frame has its writer in the current command buffer. 0x0f28 waits = 25-30% of wall time.
                 DESIGN (bufferCache.cpp BeginWalkerBatch / FinishWalkerBatch, t_defer_publish): a walker read's
                 own download leaves its publish closure in a list instead of waiting; if it had bytes to copy,
                 every remembered window (g_walker_windows: windows a walk's own download copied from; forgotten
                 60-123 s after the last such download) that is GPU-written now and has no large mark in the
                 current command buffer goes through DownloadBufferMemory in the same deferred mode (lazy state
                 without access pages); ONE Wait(tick) + WaitPriorityOperations, all publishes, SettleDownloaded
                 per joined window (the walk's own window is settled by ReadMemory as before).
                 m_fast_fault_blocked++ meanwhile; PublishReadback does not unmark pages of a pending window
                 (WalkerBatchHolds); windows of a batch share no write-track bitmap word.
                 RESULT (wb1t title clean; wb1g gameplay A B B A x3, errors 0, fatal 0, picture right with it on:
                 _diag_screens\wbatch_ab_on_103708.png; one "present" segment left out: the known 0x1a04 module
                 compiles + a 2.8 s GPU buffer, a scene event):
                   off: 12.88 fps, thread 9.94 us/op (cpu 6.81 + wait 3.13), gpu 5.98; exec thread busy 963-973
                        ms/s (waiting on the GPU 250-366, idle 12-37), command processor 880-925 ms/s
                   on : 13.52 fps, thread 8.49 us/op (cpu 7.07 + wait 1.42), gpu 6.13; exec thread busy 770-840
                        ms/s (waiting 50-130, IDLE 137-278), command processor 572-744 ms/s
                   = wait -55%, thread -15%, cpu/op +4%, FPS ONLY +5% (noisy: segments 12.0-14.8 either way).
                 With it on: 70-190 batches per 2 s (3-4 per frame, not 2), ~56 windows join each, 8-25 of them
                 with bytes; download bytes 2-3x (190-300 MB vs 55-100 MB per 2 s: windows fetched again after
                 being rewritten); "write track: writer wait" sometimes 127-505 ms per 2 s (a joined window's
                 writer not finished: real GPU lag). 0x0f28 drops out of "walker waits by reader" (top is then
                 0x4aea 28-32 waits ~80-90 ms). Possible trims, NOT done: fewer clean windows looked at, copy
                 less.
                 => THE EXECUTION THREAD IS NO LONGER THE LIMIT WITH THE BATCH ON (18-28% idle, GPU 60-70% busy,
                 command processor ~70%): nothing in the emulator's pipeline is saturated. Morning profile
                 (pprof2): the busiest OTHER thread is a GAME thread (tid 13352: 92% CPU, 85% of its samples
                 in guest code, 14.7% in fault handling). NEXT (running: run_guestrip.ps1 = boot with
                 KYTY_WINDOW_BATCH=1 from the start + RIP histograms of the six busiest threads,
                 guestrip_after.ps1 / sampler\rip.exe): is that thread working or spinning on a sync label
                 (the loop of the load stall, rip 0x903f0147b..4c9)?
                 *** USER 12-25 ~11:05: "Pause for now". The grip1 boot was STOPPED before it produced anything
                 (no guestrip_*.txt): the from-boot check of the batch and the RIP histograms are NOT DONE.
                 State at the pause: nothing of mine running, no switch files, GPU clock 2850; tree = HEAD =
                 ab5455d5 (clean), installed exe = that tree; fork = 8fd7493b (ONE local commit not pushed:
                 ab5455d5). TO RESUME (only when the user says so): kyty_tools\run_guestrip.ps1 -Name grip1,
                 read guestrip_threads.txt + guestrip_<tid>.txt (guest code = addresses 0x9........), then
                 decide step 3 from it; ask the user about default-on for the batch.
                 *** USER 12-25 ~13:40: "GPU is free again, continue". DONE SINCE (12-25 afternoon):
                 (a) BATCH ON FROM THE START: clean three times (grip1, grip2, bprof: fatal 0, no device loss).
                 (b) RIP HISTOGRAMS (grip2; guestrip_after.ps1 FIXED: the emulator process is kyty_emulator in
                 _Build\windows\install, NOT under kyty_tools\exe; symbols: sampler\sym.exe <exe> <dir> <offsets
                 from 0x140000000>): the game's busiest thread (92% CPU) SPINS in the sync-label loop
                 0x903f0147b..4d5 (the load-stall loop) and is also the thread that takes the faults and submits;
                 command processor + resolve thread spend ~half their time in SpscQueue::WaitForSpace (queue to
                 the execution thread full), the recording thread idles 60%.
                 (c) PROFILE with the batch on (bprof, only the first focus file is a normal moment, fps 14):
                 execution thread = compute dispatches 42.6%, draws 19.5%, idle 12%, commands from other
                 threads 5.8%; FinishWalkerBatch ALONE 12.7% (of it ~3.7 points GPU wait, the rest CPU in
                 DownloadBufferMemory of ~105 joined windows x 3-4 batches per frame, 75% of them with nothing
                 to copy) -> trim idea: remember windows PER READER PROGRAM so a batch only takes its reader's.
                 (d) [diag] KYTY_DIAG_IDLE=1 ("[diag] exec idle 2s", graphicsRun.cpp ExecutionThread; tools
                 idle_lines.py, seg_idle.py, phase_lines.py): ONE GAP OF ~15 MS PER FRAME (25-29 gaps over 5 ms
                 per 2 s = one per frame, 190-215 ms/s): ~8 ms until a label/interrupt reaches the guest, then
                 ~7 ms until the guest's next submission; command processor / resolve / wake-ups ~0.3 ms.
                 => HYPOTHESIS: THE VIRTUAL VBLANK (videoOut.cpp PresentThread, 60 Hz, a flip completes at the
                 next tick; IsFlipDueLocked) QUANTIZES THE FRAME: frame = whole vblanks (4 = 15 fps, 5 = 12 fps,
                 3 = 20 fps, 2 = 30 fps); busy+guest is ~66 ms = right at the 4-vblank edge, so frames flip
                 between 15 and 12 fps. That is why saved thread time turned into idle (12-24 nwab2, 12-25
                 batch A/B) and why fps is a step function. Test built: [diag] file C:/Dev/kyty_vblank_x4
                 (vblank four times as often, polled) + run_vblank_ab.ps1 / ab_after_vblank.ps1 (same boot
                 A B B A). => vb1 RESULT: HYPOTHESIS WRONG, RULED OUT (do not redo): with the vblank at 240 Hz the
                 gap is the same (signal 6.5-8.7 ms, guest 5.3-5.8 ms per frame); switch removed again (patch
                 p32.py in the scratchpad only).
                 (e) THE GAP'S FIRST HALF = GPU TAIL (fe1: sync trace with "I" lines = idle gaps, run_frameend.ps1
                 / ab_after_trace.ps1 / frame_end.py / frame_big.py; DiagTraceIdleGap in commandScheduler.cpp):
                 ONE GRAPHICS COMMAND BUFFER PER FRAME COSTS THE GPU 15-25 MS (328 buffers over 8 ms in 26 s =
                 33% of all GPU time; recorded in ~5 ms while the GPU was IDLE; begins at once on submit). The
                 execution thread goes on ~12 ms, runs dry, and the frame's last label waits for that buffer
                 (label lands 0.1-0.2 ms after the GPU is done). Then the guest takes ~6 ms to its next
                 submission. So per frame: execution thread busy ~58 ms + GPU tail ~8 ms + guest ~6 ms.
                 (f) WHAT IS IN THAT BUFFER (run_timers.ps1 tm1/tm2 = GPU timers via file kyty_gpu_timers_on,
                 new line "[diag] split pass 1..N times"): THE SPLIT DISPATCHES' PASSES. No-wait census records
                 ~16 passes per dispatch x ~3.7 dispatches per frame in ~5 ms of CPU ("1757 passes recorded in
                 151 ms" per 2 s) into one buffer. UNUSED PASSES ARE NEARLY FREE (583 under 0.02 ms = 1 ms in
                 all) -> "gate unused passes on the GPU / zero-count indirect dispatch" is NOT worth building
                 (do not re-propose); USED passes cost 0.2-1.3 ms each (88 at 0.2-0.5, 291 at 0.5-1, 234 over
                 1 ms per 2 s; 1.4-11 used per dispatch depending on the scene) = real work, split passes
                 1..N 172-276 ms/s with timers, draws 85-140 ms/s spread over ~240 pixel shaders (no single
                 big one), 0xfb3c 100 ms/s.
                 => LEVER BUILT 12-25 ~15:10 (UNCOMMITTED, OPT-IN file C:/Dev/kyty_splitflush_on or
                 KYTY_SPLIT_FLUSH=1; patch p35.py): RunSplitPasses submits after pass 0 + census and then every
                 4 recorded passes, so the GPU starts while the rest is recorded (only command buffer
                 boundaries change). Test: run_switch_both.ps1 -Name sf1 -Switch C:\Dev\kyty_splitflush_on
                 (generic A/B scripts run_switch_ab.ps1 / ab_after_switch.ps1 / run_switch_both.ps1).
                 => RESULT: RULED OUT, REMOVED (patch kept: patches\split_flush_early_RULED_OUT_2026-12-25.diff).
                 sf1 A/B: fps equal (14.50 off / 14.65 on in the clean segments; the boot was noisy). fe2
                 (run_frameend.ps1 -Switch: trace off, then on, same boot): the tail does shrink (9 buffers
                 over 8 ms instead of 311; 65 gaps over 4 ms instead of 304) BUT reader 0x0f28 (compute queue)
                 then waits ~5 ms about three times a frame ("GPU on work queued in front" 190-203 ms/s): its
                 small download copy stands behind the material passes on the ONE host queue; fps 10-11 with
                 it on vs 13-15 off. THIS IS ALSO WHAT THE PERIODIC "BAD PHASE" IS (GPU wait ~300 ms/s for
                 ~10 s every ~36 s without the switch): whether the compute chain's read-backs come before or
                 after the frame's split dispatches are submitted drifts. Do not re-propose "submit the
                 passes earlier"; what would help is the read-back not standing behind the passes (= second
                 host queue, parked with a known hole) or cheaper passes (translation quality: parked).
                 SO THE FRAME IS: execution thread busy ~58 ms (of it ~46 before the split dispatches are
                 submitted = the part that counts) + GPU tail of the material passes ~8-14 ms + guest ~3-7 ms.
                 (g) BATCH TRIM BUILT 12-25 ~15:40 (UNCOMMITTED; patch p36.py): g_walker_windows is now per
                 READER PROGRAM (SrtWalkerReader() = t_walk_plan->shader_hash); a batch takes only its own
                 reader's windows. [diag] file C:/Dev/kyty_windowbatch_shared = the old shared memory.
                 Test: run_switch_ab.ps1 -Name pr1 -Switch C:\Dev\kyty_windowbatch_shared (absent = new).
                 => RESULT pr1 (A B B A x3, errors 0): NO GAIN, REVERTED (patch kept: patches\
                 walker_batch_per_reader_NO_GAIN_2026-12-25.diff). Windows joined -70% (1.6-3.8k vs 5.5-10k per
                 2 s) but CPU per operation the same (good-phase segments 6.75-6.79 vs 6.88-6.95 us), round
                 trips DOUBLE (150-200 vs 85-105 per 2 s: with the shared memory other readers' batches fetch
                 0x0f28's windows ahead), thread per op 7.5 both. The clean windows a batch looks at are
                 cheap; FinishWalkerBatch's 12.7% is the real downloads (copy + publish + page protection),
                 which the walks did themselves before. Do not re-propose trimming the batch's window set.
                 *** STATE 12-25 ~15:50: LOCAL HEAD = aca890de "[diag] Idle gaps of the execution thread,
                 split-pass GPU times" (on top of ab5455d5); fork = 8fd7493b = TWO local commits not pushed.
                 Installed exe = HEAD. Machine clean (no emulator, no switch files, clock 2850).
                 TODAY'S BALANCE: the batch is clean from boot (4 boots) -> default-on is the user's call;
                 three ideas ruled out by measurement (vblank quantization, early submit of split passes,
                 per-reader batch windows), one dropped before building (GPU-gating unused passes: they cost
                 < 0.02 ms). FRAME ANATOMY (good phase, ~14.5 fps = 69 ms): execution thread busy ~56-58 ms,
                 then ~8 ms GPU tail (the split dispatches' used passes, one 15-25 ms buffer), then ~5 ms
                 guest; bad phase (~12 fps): 0x0f28's read-backs wait behind those passes, busy ~80 ms.
                 FOR 30 FPS (33 ms) BOTH SIDES MUST ABOUT HALVE: CPU ~56 ms and GPU ~45 ms per frame.
                 CANDIDATES LEFT (none started; user's pick): (1) GPU cost of the used material passes
                 (0.2-1.3 ms each, ~20 per frame; translation quality: VGPR 256 = lowest occupancy, earlier
                 select->if attempt lost the device); (2) the read-back standing behind the passes (second
                 host queue: parked, has a known hole; or by-address readers = the opt-in rtbuf stack, +9-19%
                 GPU); (3) CPU per frame before the split dispatches (compute dispatches 42.6% of the thread,
                 draws 19.5%; thread split by guest queue parked by the user); (4) game faults: the game's
                 submit thread spends ~15% in fault handling (10% blocked on the execution thread), bounded by
                 the ~5 ms guest part of the gap.
                 *** USER 12-25 ~15:55: "Yes and number 1 then the thread split if it promises to pay off" =
                 (a) MAKE THE BATCH THE DEFAULT (done in the tree: on unless file C:/Dev/kyty_windowbatch_off or
                 KYTY_WINDOW_BATCH=0; the old _on file is ignored), (b) GPU cost of the used shading passes,
                 (c) THEN THE THREAD SPLIT BY GUEST QUEUE IS UN-PARKED - but only if a sizing says it pays.
                 (b) IDEA BUILT 12-25 ~16:00 (UNCOMMITTED, OPT-IN file C:/Dev/kyty_splitpar_on / KYTY_SPLIT_PAR=1;
                 patch p37.py; renderCompute.cpp t_split_par + image.cpp Image::Transit): SPLIT PASSES SIDE BY
                 SIDE. Why: no used pass takes under 0.2 ms however little it shades (a latency floor), and the
                 passes 1..N of a dispatch were serialized by (1) ShaderWriteHazardBarrier before + Shader
                 AccessBarrier after EVERY pass and (2) the "written image gets a barrier before every further
                 use" rule on the 8 output images at every pass's bind. They are one guest dispatch: a lane
                 lives in exactly one pass (lane kill), scratch is function-local, LDS is a Workgroup variable
                 (4.6 KB, not the shared storage buffer), no atomics/GDS -> passes write different pixels.
                 With the switch: first recorded pass keeps the barrier in front, later ones none (repeat-only
                 image barriers skipped), ONE ShaderAccessBarrier after the run. Not a reordering. Formally a
                 write-after-write on the same images without a barrier (texels differ) - as within one
                 dispatch. NOT the forbidden "replay by level". Test: run_title_then_trace.ps1 -Name sp1
                 -Switch C:\Dev\kyty_splitpar_on (title 60 s with it on, then gameplay trace off/on).
                 => RESULTS (all boots fatal 0, no device loss):
                 sp1 title (switch on from the start): clean, picture right (_diag_screens\
                 sp1t_title_bench_160532.png, balcony scene), 75-78 runs / ~3000 passes per 2 s.
                 sp1g trace off -> on (same boot): command buffers over 8 ms 306 -> 3 in 26 s, GPU busy 56% ->
                 42%, GPU still working after the thread ran dry 10.7 -> 0.1 ms, gaps over 4 ms 239 -> 19;
                 no "bad phase" in the on period.
                 sp2 A B B A x3 (errors 0): fps 13.13 -> 15.15 mean (+15%; clean segments 14.0/13.5/14.0 ->
                 15.7/16.7/15.8), GPU per op 6.69 -> 3.99 us (-40%), wait per op 1.26 -> 0.49, cpu per op
                 same; execution thread busy 94-97% with it on = THE THREAD IS THE LIMIT AGAIN.
                 PICTURE IN GAMEPLAY NOT CONFIRMED YET: the "on" screenshot at the end of sp2 (frame 8886) is
                 BLACK with only the UI prompt - most likely the known death of the idle player after frame
                 7000-8000 (sf1's end shot was black too, without this switch), but unproven -> run_shots.ps1
                 (ab_after_shots.ps1: off, on, on, off early in gameplay; shots_*.png).
                 THREAD SPLIT SIZING (from sp2, switch on): thread CPU 784-843 ms/s = graphics ~500, compute
                 250-296, outside ~42; waits only ~6% -> a turn-taking split gains ~nothing now; a truly
                 concurrent one (both threads inside the caches) has a ceiling of ~+40-65% fps and is the
                 big variant (two operation streams, two execution roles, per-cache locks; the old split is
                 exclusive with the pipeline). Not started; to be put to the user with a replay sizing.
                 *** USER 12-25 ~16:35: "Pause again after the current run" (= after run_shots sh1).
                 sh1 (picture check, fatal 0): shots_off1 (frame 5657) / shots_on1 (5748) / shots_off2 (5918)
                 all right; shots_on2 (5842) is an in-game explosion hitting Logan (health bar red), scene and
                 Logan intact behind it -> GAMEPLAY PICTURE WITH THE SWITCH ON IS RIGHT (one clean frame; a
                 longer look while moving is still owed before default-on). sh1 also ran WITHOUT
                 KYTY_WINDOW_BATCH set = the batch's new default path, clean.
                 *** PAUSED 12-25 ~16:45 (resume only when the user says so). STATE: LOCAL HEAD = d2703fd0
                 "Split dispatches (opt-in): the passes of one dispatch side by side" on top of 5ae1bca4
                 "walker window batch is on by default", aca890de [diag], ab5455d5; fork = 8fd7493b = FOUR
                 local commits not pushed (push needs a new OK). Installed exe = HEAD. Machine clean: no
                 emulator, no switch files, clock 2850.
                 OPEN FOR THE USER: (1) default-on for side-by-side passes (kyty_splitpar_on; +15% fps,
                 GPU per op -40%; I would first do a longer picture check while moving/fighting and a title
                 scene with Logan close up); (2) pushing the four commits; (3) the thread split: with the
                 switch on the thread is 94-97% busy and its CPU is graphics ~500 / compute ~250-300 ms/s:
                 only the truly concurrent variant pays (ceiling ~+40-65%), turn-taking gains ~nothing.
                 WHEN RESUMED: replay sizing of the concurrent split (replay_two_threads.py on a fresh trace
                 with kyty_splitpar_on), the longer picture check, then ask about default-on.
                 ALSO SEEN: every ~36 s a ~10 s phase where reader 0x0f28 waits ~5 ms four times per
                 frame (GPU wait 300 ms/s, idle ~30) with the batch on - GPU lag behind the reader, not looked
                 into yet.
                 OTHER LOOSE ENDS: the 8192x2048 BC6 image inserted + freed every ~10 s at the title; partly
                 mapped array textures still null; each min-lod step creates and uploads a whole new image
                 (could copy the levels it already has).
                 *** USER 12-25 ~18:20: "GPU is free again, continue. Make it the default then continue" =
                 SIDE-BY-SIDE SPLIT PASSES ARE THE DEFAULT (COMMITTED 0bd81eec, local): off = file
                 C:/Dev/kyty_splitpar_off or KYTY_SPLIT_PAR=0; the old kyty_splitpar_on file is ignored.
                 Check run_newdefault.ps1 -Name spd (title / shots / A-B against the off file; all fatal 0):
                 spdt title: clean, Logan close up (bar scene), picture right (spdt_title_bench_183127.png),
                 64 runs / ~2070 passes per 2 s, 15.5-16 fps. spds shots: both default frames right
                 (shots_off1_183839 / shots_off2_183859 = DEFAULT in that script's naming). spdg A/B
                 ("absent" = default ON, "present" = off file): GPU per op 3.8 us on vs 5.3 off; THE FPS OF
                 THIS BOOT DO NOT COMPARE (a 12 s stall at the first segment, two disturbed off segments,
                 scene events: ops/frame 6800-8450 by segment; undisturbed on 13.3-15.9, off 13.8-18.4).
                 The +15% of sp2 is NOT reproduced by spdg and not refuted; pre-A/B gameplay of spdg (ON)
                 ran 16-20.5 fps where sp2's (OFF) ran 12-16.5 (cross-boot). A second A/B is owed.
                 NOTE: rec_boot -Game waits long in gameplay before measuring (frame ~5600); the game's
                 timeline there has scripted events (drop to 1-5 fps, a 4-10 fps phase of ~50 s, 1-2 s
                 dips every ~12-36 s) -> seg_timeline.py <log> <marks> shows the fps line by line against
                 the A/B marks; use it before trusting an A/B mean.
                 THREAD-SPLIT SIZING, STARTED 12-25 ~19:00: "[diag] gpu thread by guest queue 2s" is
                 measured in Process() = on the COMMAND PROCESSOR thread under the pipeline (it spins on
                 the full operations queue) -> the "graphics ~500 / compute 250-296 ms/s" above is a proxy,
                 NOT the execution thread's split. The old queue trace (S lines) is only written by
                 ThreadLoop (pipeline off). NEW TRACE POINTS (patch kyty_tools\patches\
                 queue_trace_pipeline_2026-12-25.py, file C:/Dev/kyty_trace_on -> kyty_trace_queues.txt):
                 units of the command processor's work (P per Process() call; a unit also begins behind
                 every guest wait R, noted label N, wait for execution E), X = a unit's operations on the
                 execution thread (busy, GPU wait), K = commands from other threads. Replay:
                 kyty_tools\replay_pipeline.py (one-thread check, two threads with the commands on either
                 thread, command processor free / one per queue / one for both). Capture: run_qtrace.ps1.
                 SECOND A/B OF THE DEFAULT (spd2, 12-25 ~19:05, errors 0, clean timeline): ON 15.25 16.67
                 15.25 13.25 14.82 16.58 = 15.30 fps; OFF (kyty_splitpar_off) 14.23 16.17 11.67 10.17 9.97
                 10.58 = 12.13 (the off segments run into the "bad phase": signal 5-10 ms/frame); GPU per
                 op 4.00 vs 6.32 us. => default-on confirmed (sp2 +15%, spd2 +26%).
                 => REPLAY RESULT (boot qt1, 29.2 s of gameplay at ~15.7 fps, trace_qt1.txt 195 MB;
                 one-thread check 29099 ms vs 29191 recorded = the model holds):
                 EXECUTION THREAD ms/s: GRAPHICS QUEUE 513 (GPU waits 1), COMPUTE QUEUE 340 (GPU waits 48),
                 commands from other threads 83 (2800/s), idle 63. Command processor thread: 522 + 344 ms/s
                 in submissions but 490 + 332 of it BLOCKED on the full operations queue = its own work is
                 only ~45 ms/s. Per frame (63.7 ms): graphics 32.7, compute 21.7, commands 5.3, idle 4.
                 TWO EXECUTION THREADS (upper bounds, no cache contention, no GPU-order cost): commands
                 free +58%; commands on the compute thread +54%; on the graphics thread +46%; one command
                 processor for both still +52%. What limits a unit: the thread itself (1.017M of 1.024M),
                 guest 4.3k, a label of the other queue 2.4k (13.4k waits passed on the other queue's
                 label = ~29 per frame, 43.2k on the own queue's). The queues alternate 643x per second on
                 the thread (~41 per frame); graphics runs of 5 ms and more = 44% of its time, compute 58%.
                 (The trace has no flips: no FlipPreparation submission under the pipeline; fps from the log.)
                 => A SPLIT COULD REACH ~23-24 fps AT BEST from 15.7; for 30 fps (33.3 ms) the graphics
                 queue alone (32.7 ms/frame) is still too much -> the split is necessary, not sufficient.
                 NEXT (started): per-queue profile of the execution thread (patch p40: frames
                 ExecuteGraphicsQueueOperation / ExecuteComputeQueueOperation; run_profile_default.ps1
                 -Name qprof -Focus ...) = what each queue's time is made of and what both would share.
                 => PROFILE BY QUEUE (boot qprof2, COMMITTED with the trace as 4fceb9db [diag]; the frames must
                 be EXTERNAL functions with DIFFERENT bodies - static ones lose their names, identical ones
                 are folded by the linker; tool prof_focus.py <file> <focus>): share of the execution thread:
                 GRAPHICS QUEUE 48%: draws 24.8 (DrawAuto via indirect 17.3, auto 6.3, indexed 1.2),
                 dispatches 21.3 (indirect = the split dispatches 14.3, direct 7.0); COMPUTE QUEUE ~25-34%:
                 dispatches indirect 13.0, direct 8.9, CopyBuffer 1.8; commands from other threads 11%
                 (label landings: PublishReadback / lazy scan, UnmapMemory, faults). Inside the work it is
                 the caches everywhere: GetComputeProgram (walk incl. waiting for GPU-written data),
                 PrepareBda/SynchronizeBda, RebindBuffers/ObtainBuffer, bindings.
                 LOCK ESTIMATE (replay_pipeline.py, fluid model; both threads work at once for 8.4 s of
                 19.0 s): if a share f of all work needs ONE lock both threads take: f<=50% +54%, 60% +41%,
                 70% +31%, 80% +22%, 90% +14%, 100% +7% (= the old "big lock +3.5%"). => the gain needs
                 PER-CACHE locks (no single lock over more than about half of the work) = the old stage C.
                 VERDICT (mine, 12-25 ~19:50): the split by queue PAYS ON PAPER: realistic +30-50% (15.7 ->
                 20-23 fps), the biggest CPU lever left; it is the multi-week build (two execution roles in
                 the pipeline, two recording streams, per-cache locks) with the GPU-order risk of 12-22.
                 It does not reach 30 fps alone: the graphics queue's own 32.7 ms/frame must shrink too.
                 *** THREAD SPLIT UNDER THE PIPELINE ("EXEC2") - STARTED 12-25 ~19:50 (user's order: "then the
                 thread split if it promises to pay off"). PLAN (mine): S1 skeleton = second execution thread,
                 strict order (0%); S2 real order between the lanes (label waits, E waits) with the renderer
                 lock released in islands (waits for the GPU, SRT walks: the resolve thread already walks
                 beside the execution thread) = ~+10-20%; S3 two recording streams + per-cache locks
                 (old stage 2b / C machinery: kyty_threadsplit_streams/_reserve/_overlap, per-recorder
                 executor state) = the +30-50%. The old split code (ThreadLoop roles, TurnLock) is NOT used
                 by exec2; its per-recorder state (g_gpu_recorder) is what S3 will key on.
                 S1 BUILT (patch p42.py, UNCOMMITTED until its boots are clean): START-UP file
                 C:/Dev/kyty_exec2_on (needs the resolve thread). GuestGpu::ExecutionLane(lane) x 2 instead
                 of ExecutionThread: the resolve thread pushes compute-queue operations to m_resolved1
                 (lane 1), the rest to m_resolved (lane 0); a lane executes its head operation only when
                 m_executed + 1 == its sequence (WaitForTurn: spin 2 ms, then sleep on m_exec_handover);
                 the executing lane holds m_exec_lock (spin lock) and runs the commands of other threads
                 between its operations (an idle lane takes them with try_lock); SendCommand interrupts
                 BOTH lane queues and bumps m_exec_handover (a sleeping lane must wake for commands: the
                 resolve thread can fault and wait on one - deadlock otherwise). PeekOperation and
                 ExecuteWhile stop at an operation of the other lane (sequence not consecutive).
                 SpscQueue::WaitPeek added. Diag "[diag] exec lane N 2s". Test: run_startup_switch.ps1
                 -Name ex1 -Switch C:\Dev\kyty_exec2_on -Lines 'exec lane 0 2s','exec lane 1 2s'.
                 thread_local audit for S1 (116 in src/graphics): all scratch / memos / per-call flags; none
                 found that carries the shared command buffer's state across operations (batch_accesses and
                 `ahead` in renderCompute.cpp are cleared per use). Both lanes run as role 0 / recorder 0.
                 => S1 DONE + COMMITTED 99e92e79 (local, 12-25 ~20:00): ex1 title (cabin scene variant, 39 fps:
                 TITLE SCENES DIFFER PER BOOT - bar with Logan ~16 fps, cabin ~40 - never compare title fps
                 across boots) fatal 0, picture right, lanes hold 430 + 450 ms/s, ~3000 turns/s; ex1 gameplay
                 fatal 0, 16.33 fps (default boots today 16.1-16.3) = neutral as expected, lane 0 holds
                 550-587 ms/s, lane 1 377-407, lane 1 waits for its turn ~225 ms/s, ~1500 turns/s; picture
                 right at frame 6471 (two_b_195743.png); two_a (frame 6263) is BLACK = the scripted blackout
                 after the jeep explosion kills the idle player (default boots show the same pure-black
                 frames there: spdg switch_ab_on_185023.png, 11 KB).
                 NEXT = S2: (A) per-operation order: an operation of one lane waits only for the other lane's
                 operation a guest sync names (wait_reg_mem passed on the other queue's pending label ->
                 PendingWriteValue knows the writer's sequence), strict otherwise where unsure; needs the
                 executed PREFIX for the command processor (m_executed is "all operations <= S executed":
                 per-lane done counters + what the resolve thread routed; ProgressCounter needs a publish
                 that never goes back). (B) islands without the renderer: waits for the GPU, SRT walks.
                 S2A BUILT 12-25 ~20:05 (patch p43.py = kyty_tools\patches\exec2_stage2a_2026-12-25.py;
                 UNCOMMITTED until its boots are clean). START: file kyty_exec2_on OR env KYTY_EXEC2=1 (the
                 env because run_switch_ab.ps1 deletes kyty_*_on files before the boot). RUN-TIME file
                 C:/Dev/kyty_exec2free_on = FREE ORDER (absent = strict as S1) -> same-boot A/B:
                 run_switch_ab.ps1 -Name ex2g -Switch C:\Dev\kyty_exec2free_on -Env KYTY_EXEC2=1 -Lines
                 'exec lane 0 2s','exec lane 1 2s','exec2 order 2s'.
                 HOW: GpuOperation.after = the operation of the OTHER lane that must have executed first
                 (EmitOperation: strict or a host command (EmitHostCommand -> barrier) = the last one
                 emitted in the other lane; free = m_sync_after[lane] = the newest write of the other lane
                 that a ReadDecision of this queue was decided on while it was pending:
                 PendingWriteValue(.., lane)). A lane runs its head when m_lane_done[other] >= after
                 (WaitForLane: spin 2 ms, sleep on m_exec_handover; every executed operation wakes
                 sleepers). Renderer = m_turn (the old TurnLock, fair; LockPatient spins the pipeline's
                 budget; TryLock for a free lane's command turns); a lane hands over after
                 KYTY_EXEC2_SLICE_US (300) when the other waits. m_executed = PREFIX via PublishPrefix
                 (per lane: head - 1, or with an empty queue "done == pushed ? routed : done"; read order
                 next, routed, pushed, done; resolve thread stores pushed BEFORE the push and routed AFTER;
                 ProgressCounter::PublishMax). PENDING WRITES: a write counts as pending until ITS lane
                 executed it (WriteExecuted), not until the prefix passes it - else a label that executed
                 behind an older operation of the other lane would still decide waits after the game reset
                 it. Diag "[diag] exec2 order 2s", lane lines with "ran ahead of an older one".
                 ex2 title (free from the start, forest-path scene): fatal 0, picture right, ~250k
                 operations per 2 s in free order, ~430 sync points per 2 s, ~26k operations per 2 s ran
                 ahead of an older one of the other lane; lanes hold 280 + 610 ms/s and wait ~280 ms/s for
                 the renderer in all (= what running side by side could recover at that scene).
                 => S2A DONE + COMMITTED 055146ad (local, 12-25 ~20:25). ex2g gameplay, same-boot A B B A x3
                 (absent = strict, present = free), errors 0, picture right in free order (frame 9278,
                 switch_ab_on_202023.png): undisturbed segments free 17.6 fps vs strict 17.8 = neutral (one
                 lock). In free order per 2 s: ~260k operations emitted free, ~300 sync points, lane 0
                 ~24k and lane 1 ~17k operations ahead of an older one of the other lane; lane 0 holds the
                 renderer ~600 ms/s and waits for it ~105, lane 1 holds ~355 and waits ~250 => running
                 side by side could give up to x(955/600) = +59% here. THE GAME'S OWN SYNCHRONISATION IS
                 ENOUGH TO ORDER THE TWO QUEUES - the split rests on that, and it holds.
                 (The first free segment of ex2g fell on the scripted death + level restart: 12 s at 2 fps,
                 34k operations per frame, black screenshot before it - the same event hit spdg's first
                 segment without exec2. Not the switch: three later switches to free were clean.)
                 NEXT (started ~20:25): WHERE each lane's time is, by shared part of the renderer = the
                 lock map for S2B/S3. Tool: kyty_tools\sampler\domains.cpp/.exe (innermost frame that
                 belongs to buffer cache / texture cache + image heap / SRT walk / pipeline cache /
                 recording + driver / GPU wait / waiting for the other lane, per guest-queue frame);
                 run_domains.ps1 -Name dom1 -Exec2 -Free (ab_after_domains.ps1) -> domains_<name>.txt.
                 => LOCK MAP (boot dom1, exec2 free, 25 s; domains_dom1.txt; the sampler suspends the 8
                 busiest threads so the lanes show 33-42% "idle" - only the shares WITHIN the operations
                 count). Share of each lane's operation time:
                 GRAPHICS LANE: SRT walk + materialization 45% (walker JIT code, specialization/layout
                 records, RefreshShaderSource), executor's own code 14%, buffer cache 13%, texture cache +
                 image heap 12%, pipeline cache lookups 10%, recording + driver 3%.
                 COMPUTE LANE: buffer cache 66% (NtProtectVirtualMemory alone 19%, DiagNoteGpuWrite 7.5% -
                 FUNCTIONAL despite its name: unstamped writes + page ticks; CopySparseMemory, CopyBuffer,
                 RangeSet::Add, StampWrites), walk 14%, executor 8%, pipeline 4%, recording 3%, texture 3%.
                 Commands of other threads ~4% of each lane's samples (buffer cache + GPU wait).
                 READING: no shared part is needed by both lanes for more than ~80% together (buffer cache
                 13 + 66) -> per-part locks leave room; ONE lock around everything but the walk would be
                 55% + 86% = 1.41 -> about +30% by the fluid model. So the walk + materialization of
                 dispatches (draws are resolved ahead already; "0 unknown or call-table programs" = split
                 and linked dispatches are NOT) is the first thing to get out of the renderer lock - either
                 as an island on the lane (needs per-lane program state: Program objects and
                 PipelineCache::PerRecorder are keyed by g_gpu_recorder, and the RESOLVE thread already is
                 recorder 1 -> a third slot) or by resolving dispatches ahead on the resolve thread (72%
                 idle), which also helps without the split. Exec-side compute materialization per 2 s
                 (log dom1): plain 235 ms (walker 219, of it ~190 in ~270 slow loads = waiting for
                 GPU-written data), split passes 118 (walk 86), other linked 23.
                 (PipelineCache::DiagFrameEnd at 1.4% in the sampler is a name the profiler put on
                 neighbouring static code - the function returns at once unless the repeat diag is on.)
                 A HANG SCARE THAT WAS NONE (dom1): the log showed only audio lines + "gpu heartbeat" for
                 ~15 s = the scripted death + restart phase under the sampler; the boot went on and ended
                 clean. dump.exe <pid> <dir> (kyty_tools\sampler) gives every thread's stack if in doubt.
                 WHAT THE WALK + MATERIALIZATION ON THE EXECUTION THREAD IS (log dom1, per 2 s, the timed
                 sections; ~200 ms/s in all = the sampler's 22-25%): DRAWS 217 ms (walk 49, buffers 29,
                 images 40, samplers 74, build 22, indirect descriptors 81 - the part the resolve thread's
                 premat does NOT cover: "(b) the uncovered 39%" of the old list); compute plain 235 ms but
                 ~190 of it are slow loads (= waiting for GPU-written data, buffer-cache/GPU domain), so
                 only ~30-45 ms are a clean walk -> RESOLVING PLAIN DISPATCHES AHEAD WOULD GAIN ~1.5%:
                 NOT WORTH IT, do not re-propose; split passes 118 ms (walk 86; 1600 of ~2200 walks per 2 s
                 already pre-walked on the pool, 597 left to the GPU thread); other linked 23 ms.
                 => the cheap lever in the walk domain is finishing the DRAW premat (samplers, images,
                 indirect descriptors on the resolve thread), not dispatches.
                 *** STATE 12-25 ~21:00: LOCAL HEAD = 055146ad, fork = 8fd7493b = EIGHT local commits not
                 pushed (ab5455d5, aca890de, 5ae1bca4, d2703fd0, 0bd81eec, 4fceb9db, 99e92e79, 055146ad;
                 push needs a new OK). Installed exe = HEAD. Machine clean. exec2 is OPT-IN (start-up
                 kyty_exec2_on / KYTY_EXEC2=1; free order = run-time kyty_exec2free_on) and gains nothing
                 yet (one renderer lock). NEXT STEPS, in my order of preference (put to the user):
                 (1) S3a: the renderer lock in parts - walk + materialization and the pipeline-cache
                 lookups outside it first (needs a recorder slot of its own for lane 1: the resolve thread
                 is recorder 1), then buffer cache / texture cache locks; (2) the rest of the draw premat
                 on the resolve thread (helps with and without the split); (3) the periodic 12 s restart
                 phase is the PARKED big-table phase - it disturbs every A/B that runs past ~60 s of
                 gameplay; take measurements in the first 60 s or after it.
                 *** USER 12-25 ~21:10: "Go on with splitting the renderer lock".
                 DESIGN FINDING BEFORE BUILDING (mine, ~22:00) - READ BEFORE ANY "ISLAND" IDEA: with ONE
                 command stream the renderer is held for whole OPERATIONS, and a draw is ~8 us. Releasing
                 it inside an operation ("island": walk + materialization, 45% of the graphics lane) only
                 lets the other lane run ONE operation per island, and while the other lane is inside a
                 long operation (58% of the compute lane's time is in runs of 5 ms and more) the first lane
                 still stops at its next commit. The fluid model's "+30% with one lock around everything
                 but the walk" assumed lock holds much shorter than the work pieces - they are not. Cycle
                 estimate where both lanes have work: max(island, other op) + commit instead of the sum =
                 up to a third faster in those phases only -> single digits overall, and every hand-over
                 between two draws breaks compute batches / render passes. Also found: the part of a
                 draw's materialization that is still on the execution thread is exactly the part that
                 needs shared state (image heap Acquire / SamplerGroup, indirect tables) - that is why
                 the resolve thread's premat stops there.
                 WHAT REAL SIDE-BY-SIDE NEEDS: each lane committing into a command stream of its own
                 (two recorders + reserved ticks + order by conflict = the old stages 2b-i..2b-ii-b,
                 which today exclude the recording thread and where role/recorder 1 is now the RESOLVE
                 thread's slot) AND caches that take a short lock per call instead of one lock per
                 operation (the never-started stage C). That is the multi-week piece.
                 EXPERIMENT E1 (patch p44.py, to measure the above instead of arguing it): run-time file
                 C:/Dev/kyty_exec2island_on. Lane 1 has a third slot of per-thread state
                 (g_exec2_lane1: CommandBuffer::m_bound[2], PipelineCache::Rec() [2], ImageHeap
                 m_current/m_active_by [2]; Programs stay shared, recorder key 0). masterSemaphore.h:
                 RendererIsland / RendererNeeded / RendererIslandLeave (GuestGpu::IslandBegin/End: context
                 locks released, m_turn unlocked; only while the other lane waits; a lane coming back is
                 let in after the holder's current operation: m_island_back). Island = PrepareDrawRender
                 State's GetGraphicsPrograms. Callouts that take the renderer: ImageHeap::Acquire /
                 SamplerGroup (and the materialization keeps it until the view's kinds are copied),
                 RenderContext::HandleFault, SrtWalkerSlowLoad; the program cache find takes
                 m_program_mutex shared; a miss or a call-table program leaves the island. If another
                 slot resized/refreshed an image heap table meanwhile (ImageHeap::OtherTouches) the lookup
                 is made again with the renderer. Diag "[diag] exec2 islands 2s".
                 => E1 RESULT: NO GAIN, TAKEN OUT OF THE TREE (patch kept: kyty_tools\patches\
                 exec2_islands_draw_lookup_NO_GAIN_2026-12-25.py; it ran clean - title ex3 and gameplay
                 ex3g, errors 0, so the slots + RendererIsland/RendererNeeded mechanism works if needed
                 again). Islands happened only 1,200-3,200 times per second and summed to 3-7 ms/s; the
                 lane then waited 18-55 ms/s to get the renderer back; fps 15.4 with vs 15.3 without in
                 the undisturbed segments. WHY: the compute lane hardly ever waits for the renderer while
                 the graphics lane executes DRAWS - it waits behind something else (being measured: diag
                 "[diag] exec lane N behind 2s", patch p45.py). Do not re-propose islands in draw
                 lookups. run_switch_ab.ps1 has -Also <files> now (switch files present for the whole
                 boot, e.g. -Also C:\Dev\kyty_exec2free_on).
                 (By the fps timeline of ex3g the island segments ran 15.5-16.5 against 16-19 without:
                 islands COST ~5-8%, the lane idles while it waits to get the renderer back.)
                 WAIT-BEHIND DIAG (p45.py, boot ex4g, NOT kept): sampling the other lane's operation kind
                 at the instant a lane starts waiting is BIASED - a lane asks for the renderer right after
                 it handed it over, when the other one is between operations - so "no operation" came out
                 biggest. What the numbers do support with E1: only 3-6% of draws saw a waiter while the
                 compute lane waits ~250 ms/s, so it waits behind the graphics lane's NON-draw work: its
                 split dispatches (~2.4 ms each, ~140 ms/s), direct dispatches (~70 ms/s), callbacks and
                 the commands of other threads. If measured again: sum each holder operation's duration
                 by kind while m_turn.HasWaiter().
                 *** STATE 12-25 ~21:50: tree clean at HEAD 055146ad (E1 and the diag taken out), installed
                 exe = HEAD (rebuilt 21:47). Machine clean. Eight local commits unpushed.
                 CONCLUSION PUT TO THE USER: under ONE command stream every island is single digits at
                 best (draw lookups: measured nil; the lookups inside the graphics lane's split dispatches:
                 maybe +5-10%, needs lane-private compute Programs = recorder key 1, and it is the most
                 intricate code). The +30-50% needs two command streams + per-call cache locks = weeks,
                 GPU-order risk. Alternatives outside the split: the rest of the draw premat on the
                 resolve thread (~+8-10%), page protection calls on the compute lane (NtProtectVirtual
                 Memory = ~6% of the execution time).
                 *** USER 12-25 ~22:00: "Start with the two-stream build. You overestimate always anyway"
                 (feedback saved: effort-estimates-run-high) => TWO-STREAM BUILD, PLAN (mine):
                 T1 = the old stream machinery under the pipeline, still ONE renderer lock (m_turn):
                   (a) resolve thread on a slot of its own: thread_local g_gpu_resolve_thread (role 0,
                       recorder 0; slot 2 of CommandBuffer::m_bound, PipelineCache::Rec(), ImageHeap
                       m_current/m_active_by; RenderContext::m_render_executor2) - role/recorder 1 are free;
                   (b) lane 1 = g_gpu_thread_role 1, g_gpu_recorder 1 when streams are on (executor1,
                       Rec()[1], Programs of recorder key 1, ImageHeap[1], m_command1);
                   (c) recording stage with two streams: m_stream1 + m_chunk_queue1 + RecordingThread(1)
                       on m_stream_pool; every RecordedSubmit has a seq (m_submit_seq) and the recording
                       threads give the queue the submissions in seq order (m_queued_seq); a reserved tick
                       without work is a signal_only record (does not end the buffer being replayed);
                       Submit()'s deferred branch takes the recorder's reserved tick + lane semaphore;
                   (d) switch: start-up KYTY_EXEC2_STREAMS=1 (streams) / 2 (+ reserved ticks), or file
                       C:/Dev/kyty_exec2streams_on (= 2). Lane loop: FlushOtherStream() on taking the
                       renderer, SettleRecorder() when the lane runs out of operations or after a
                       commands-only turn. Order by conflict = the old run-time file
                       C:/Dev/kyty_threadsplit_overlap.
                   Patch p46.py (UNCOMMITTED until clean). Test: run_streams_title.ps1 (default title,
                   then streams title), then gameplay.
                 T2 = side by side: per-call cache locks instead of m_turn per operation; a conflict
                   becomes a flush REQUEST the other lane serves at its next cache call or operation
                   boundary (a lane that waits serves requests itself - no deadlock); retired cache
                   objects are freed only after the other lane's operation in flight ended and that
                   buffer's tick is done (else GPU use-after-free). Guest-level order = the `after`
                   sequences (the other lane's buffer holding `after` is flushed before the dependent
                   operation is recorded).
                 => T1 DONE + COMMITTED 0786c93d (local, 12-25 ~22:30): default title clean (st1d); two
                 streams + reserved ticks: title clean at the first try, picture right (st1s, balcony
                 scene); gameplay st2g same-boot strict vs free: errors 0, picture right in free order
                 (switch_ab_on_222419.png, frame 8428), fps as with one stream (clean segments 15-18);
                 in free order ~350-430 submissions per second of "the other recorder's buffer" on taking
                 the renderer (first policy, no conflict ordering yet = kyty_threadsplit_overlap not set).
                 FEED FINDING (mine, ~22:20): in free order BOTH lanes are without a queued operation
                 ~30-40% of the time while the renderer is busy 95% - the ONE command processor thread
                 parses one submission at a time and is throttled by the consuming lane (operations queue
                 256, resolved queue 64 per lane, register snapshot ring 512 per processor), so it does
                 not get past a long graphics submission to the compute queue's work and the lanes take
                 turns HAVING work. This also explains E1's "the compute lane rarely waits during draws".
                 Any side-by-side execution needs the feed deeper first. T1.5 BUILT (patch p47.py,
                 UNCOMMITTED): start-up KYTY_PIPE_DEPTH (power of two, 256..65536; default 256 = as before)
                 = operations queue; resolved queues = a quarter; snapshot rings = max(512, depth)
                 (GpuPipelineDepth()). Lane diag gained "no operation queued N ms/s". Test dp1g =
                 run_switch_ab ... -Env KYTY_EXEC2=1,KYTY_EXEC2_STREAMS=2,KYTY_PIPE_DEPTH=8192.
                 T2 DESIGN (mine): with two streams every lane commits into its own buffer, so the lock
                 can become: [program lookup + materialization WITHOUT it, its callouts take it (as E1:
                 RendererNeeded)] then [everything else under ONE cache lock held per operation phase,
                 not per turn]. Since all recording and all cache changes happen under that lock, while
                 one lane holds it the other lane's buffer is quiescent and the existing conflict rules
                 (submit the other recorder's buffer, bump) stay valid. Lookups are 45% of the graphics
                 lane and 14% of the compute lane; needs the lookups of BOTH lanes' draws and dispatches
                 unlocked (lane 1's compute Programs are recorder key 1 already).
                 => T1.5 DONE + COMMITTED e6d47093 (KYTY_PIPE_DEPTH): dp1g (depth 8192, two streams), errors
                 0: in free order lane 0 holds ~580 ms/s and now WAITS for the renderer ~330 ms/s (was
                 ~105), lane 1 holds ~380 and waits ~360 (was ~260), "no operation queued" 70-150 ms/s =
                 both lanes have work at once. fps unchanged by itself (one lock).
                 T2 BUILT (patch p48.py, UNCOMMITTED): run-time file C:/Dev/kyty_exec2island_on, only with
                 two streams. The island is NARROW: Program::FindModule in PipelineCache::GetProgram's hit
                 path (call-table passes AND plain programs = draws and dispatches of both lanes), gated
                 on m_turn.HasWaiter(); callouts as in E1 (ImageHeap Acquire/SamplerGroup + the view copy,
                 HandleFault, SrtWalkerSlowLoad); ImageHeapTouchesByOthers() -> materialize again with the
                 renderer; IslandEnd calls FlushOtherStream (taking the renderer). GetComputeProgram as a
                 whole is NOT an island: it has unsynchronized static diag maps (last_user) and
                 m_program_cache finds. Needs order by conflict (kyty_threadsplit_overlap): with the first
                 policy every hand-over would submit a buffer.
                 TEST ORDER: (B) title + gameplay with kyty_threadsplit_overlap (conflict ordering under
                 the pipeline, untested since the old split), (C) islands.
                 (B) RESULT: ov1 title (cabin, 37 fps) clean; ov1g second run = A/B at the MENU bar scene
                 (the "Continue" press did not take -> never left the menu; steady 14-15 fps, good A/B
                 scene): overlap on 14.2 fps vs off 14.6, errors 0, picture right, ~1400 conflicts/2s
                 submit the other buffer; each lane holds the renderer ~480 ms/s and waits ~380 for it.
                 Conflict ordering in GAMEPLAY under exec2 still untested.
                 !! INTERMITTENT DEADLOCK (1 of 3 boots: exec2 + streams 2 + depth 8192 + free order,
                 overlap off, islands off): first ov1g run, ~6 s into loading the level both lanes stop
                 for good; heartbeat "q0=11 q1=4 q9=2; host ticks 27851 submitted, 27851 done" for ever
                 (bench_log_ov1g_game_timeout.txt). No stacks (the watcher only knew "all empty"
                 stalls). stall_watch.ps1 NOW also catches this (12 equal heartbeats, queues not empty)
                 -> deadlock_<Tag>.txt with all thread stacks. Suspects not checked: snapshot ring wait
                 (WaitForExecution on the PREFIX from the CP) x resolve thread's window batch
                 (KYTY_WINDOW_BATCH=1 is set by run_switch_ab) at depth 8192; never seen at depth 256.
                 SIZING from ov1g (bar scene): lane 0 = 32 ms renderer time per frame, lane 1 = 35 ->
                 a PERFECT split = ~28 fps there; islands alone (walk+materialization = 45% / 14% of
                 the lanes) leave ~48 ms locked per frame = ~21 fps ceiling; 30 needs the buffer cache
                 (66% of the compute lane) out of the shared lock too.
                 (C) ISLANDS, is1 title (cabin interior, 22-23 fps, fatal 0, picture right): 45k stretches
                 without the renderer per 2 s but only ~41 ms/s IN them (~1.8 us each) and ~200 ms/s
                 waiting to get the renderer back; ~1800 redos/2s; turns 14-19k/2s (ping-pong). Same
                 answer as E1: an island is shorter than the hand-over back (the returner waits for the
                 other lane's operation to end). Same-boot A/B (is1g) was STARTED and STOPPED by the
                 user's pause (23:32) -> no fps number yet. p48 is UNCOMMITTED in the tree (islands
                 off without the file); installed exe = e6d47093 + p48.
                 NEXT (after the pause): (1) is1g A/B once for the record; (2) diag: per lane, total time
                 at the two FindModule sites vs time in islands + why islands are refused (no waiter /
                 may_yield / split prewalk) - the lock map's "walk+materialization 45%" of the graphics
                 lane is NOT reachable by these islands, find where it is (split-pass walks are batched
                 by RunSplitPasses' pre-walk; draws use TakeResolvedWalk + premat); (3) the real cut =
                 per-call cache locks (buffer cache first) so a returner waits for a CALL, not an
                 operation; (4) catch the loading deadlock (watcher armed).
                 *** USER 12-25 23:32: "Pause again" -> run stopped, no emulator, switch files removed,
                 GPU clock 2850. WAIT for the user's go before any boot.
                 *** USER 12-26 ~02:10: "Gpu is free, continue".
                 is2g (p48 + diag p49 "exec2 sites 2s", gameplay A/B of kyty_exec2island_on, errors 0):
                 ISLANDS AS BUILT = A LOSS (clean pairs ~9.7 fps on vs 10-13 off; means 7.3 vs 11.0 with
                 scene events). RULED OUT: op-long renderer hold + give-up/retake around FindModule.
                 BUT THE SITES ARE BIG (islands OFF): Program::FindModule in the hit path = lane 0
                 60-65k calls/s, 200-230 ms/s (3.4 us each); lane 1 27-30k calls/s, 124-179 ms/s (~5 us)
                 = about a third of all renderer time. With islands on: 45k islands/2s, 1.3 stretches
                 each of ~1.8 us (52 ms/s unlocked in total), 300 ms/s waiting to get the renderer back,
                 2/3 of the attempts refused "nobody waited" (100k/2s), 4-6k redos/2s.
                 IDEA NOT YET TRIED (mine): a lane WAITS for the renderer 315-360 ms/s doing nothing ->
                 let the waiting lane materialize its own NEXT queued operations meanwhile (lane-local
                 resolve-ahead, premat as the resolve thread does for draws) instead of islands; needs
                 to know what is inside FindModule's 3.4-5 us first (profile lp1, run_laneprof.ps1:
                 focus ExecuteComputeQueueOperation / ExecuteGraphicsQueueOperation / FindModule).
                 !!! DEVICE LOSS 12-26 ~02:40, boot lp1 (exec2 + streams 2 + depth 8192 + FREE order +
                 kyty_threadsplit_overlap from the start, islands off; ~1 min into gameplay, fps 13-15
                 before): breadcrumbs "1 started and not finished: dispatch-indirect 0xa19405f3da6f63be"
                 (the per-object chain shader that "hangs inside on the data it reads", see the 12-23
                 window6/20/21 notes), vkQueueSubmit ErrorDeviceLost. Driver reset, PC did not freeze;
                 the reset put the GPU clock back to ~3010 -> set 2850 by hand (CHECK THE CLOCK AFTER
                 ANY LOSS). Log bench_log_lp1_full.txt. Count for free+overlap+streams in GAMEPLAY:
                 is2g clean, lp1 lost (ov1g = menu only); free + first policy: st2g, dp1g clean.
                 CAUSE NOT KNOWN. Suspects: (a) conflict rules have a known hole - by-address window
                 stores/loads do not report OverlapNoteAnywhere (12-23 note) -> a stream goes first
                 that should follow; (b) free order itself: shader-written -> shader-read dependencies
                 ACROSS queues are not tracked at emission (only pending guest writes + guest syncs),
                 "the game's own synchronisation suffices" was an observation, not a proof.
                 => RULE: no more gameplay boots with free order + conflict ordering until the cause is
                 found; profiling runs in the DEFAULT configuration (same code inside the operations).
                 Suspect (a) CHECKED IN CODE: by-address readers (uses_dma incl. flat_by_address and
                 IndirectBuffer) and writers (has_address_writes) DO report OverlapNoteAnywhere
                 (descriptors.cpp ~1310) -> that hole is not there. NOTE the model itself
                 (shaderResourceBarrier.cpp ~347): "No shader access conflicts with another shader
                 access" - shader-vs-shader between the queues is left to the game's own waits.
                 ISLAND PATCHES TAKEN OUT of the tree (git checkout -- src), kept as records:
                 patches\exec2_islands_two_streams_T2_NO_GAIN_2026-12-26.py (p48) +
                 exec2_islands_site_counters_diag_2026-12-26.py (p49).
                 PROFILE lp2 (DEFAULT path, gameplay, profile_lp2_game_Execute*QueueOperation.txt; the
                 third window fell into the death phase = useless): execution thread: graphics-queue ops
                 47%, compute-queue ops 19%, commands of other threads 14%, idle 9%. Inclusive:
                 RunSplitPasses 37% (ExecuteDispatchIndirect: 22-26% from the graphics queue, 10% from
                 the compute queue), WalkSrt 18.6% of which SrtWalkerSlowLoad 16.3% = ReadMemory ->
                 FinishWalkerBatch -> DownloadBufferMemory (MasterSemaphore::Wait 10.8%, the copy shows
                 as VCRUNTIME ~_NLG_Return2 11.4% self = memcpy), DrawAuto 21% (PrepareDrawRenderState
                 10.9% = GetGraphicsPrograms/FindModule<0> 11.3%; ExecutePreparedDraw 12.1%),
                 NtProtectVirtualMemory 5.3% self, vector<BufferLayoutRecord> 2.9% self. In the second
                 window GetComputePipeline waited 12.3% on a compile future (scene event).
                 => THE BIGGEST SINGLE ITEM IS STILL THE WALKER'S DOWNLOADS (wait for the GPU + copy),
                 not something a renderer-lock split removes; a GPU wait inside an operation is the one
                 LONG stretch (median ~270 us) in which the other lane could run (needs free order).
                 ORDER CHECKER BUILT (patch p50.py, UNCOMMITTED; env KYTY_DIAG_ORDER=1, line "[diag]
                 order check 2s"): per 4 KiB page and guest queue the newest op sequence that read /
                 wrote it; counts shader accesses that execute BEHIND a newer conflicting access of the
                 other queue. oc1 (title, free order, first policy): thousands per 2 s, but all examples
                 are GIANT bindings (0x1210000000+0xab000000 = 2.8 GB, 0x11e128c040+0xf800000 = 248 MB;
                 45% of all bound ranges are over 1 MiB) -> pages meaningless there; v2 skips bindings
                 over 1 MiB and names the program (boot oc2).
                 => COMMITTED 3d3e1122 ([diag] order check; local HEAD, ELEVEN commits unpushed; tree
                 clean). kyty_tools\order_summary.py <log> sums the lines.
                 oc2 (title, 25 fps scene) + oc3 (GAMEPLAY, free order + first policy, fatal 0; its
                 measuring window sat in a slow phase, 3.9 fps - not an fps number): NO exact read/write
                 inversion between the queues on bindings <= 1 MiB. Hits: (1) write-behind-write on ONE
                 256-byte block 0x11d083ae00 that programs of both queues write (0x2c5450c5f8892a2f on
                 both queues, 0x8f3f6439970d1c59, 0x6871a41d430c8e7) = looks like a common sink/dummy
                 output, 7598 in 380 s; (2) 214 "read behind write" + 148 "write behind read" = TWO
                 ADJACENT ranges sharing a 4 KiB page (0x11f0d1cc00+0xb0000 written by queue 1,
                 0x11f0dccd00+0x2000 read by queue 0, begins 0x100 after the other ends) = page-level
                 false positives as far as the listed examples go (only 4 examples per line are kept).
                 NOT COVERED: bindings over 1 MiB (42% of all), by-address accesses, the walker's CPU
                 reads. So: free order shows no shader-level order violation where it can be checked;
                 the lp1 loss more likely sits in conflict ORDERING of the streams or in what is not
                 covered. Still: free + first policy gameplay is now 4 clean of 4 (ex2g, st2g, dp1g,
                 oc3), free + conflict ordering 1 lost of 2.
                 WALKER SLOW LOADS TODAY (default path, lp2 log): ~150 slow loads/s of ~1 ms each
                 (wait for the GPU + download) = ~158 ms/s = ~11 ms per frame = 16% of the execution
                 thread; lazy readback is ON, direct reads (mapped buffers) are NOT on.
                 NEXT-CUT CANDIDATES (mine, not built): (A) GPU-WAIT HAND-OVER: a lane that waits for
                 the GPU inside the walker's batch download (FinishWalkerBatch -> DownloadBufferMemory,
                 the wait already tolerates other operations running: ExecuteWhile) gives the renderer
                 to the other lane for the wait (p48's island plumbing, no "waiter" gate; the wait is
                 ~1 ms, the hand-over back ~10 us) -> bound = GPU wait inside operations, 66-100 ms/s
                 under exec2 = up to ~+10%; needs exec2 + streams + free order. (B) per-call cache
                 locks = the real split, large. (C) finish the by-address stores so the chain's ~6 sync
                 points per frame stop waiting (all configurations gain; the user's open call on that
                 stack). Open defects of the exec2 path: the loading deadlock (1 of ~8 boots at depth
                 8192, watcher armed, no stacks yet) and the lp1 device loss.
                 !!! I SHOULD HAVE READ MY OWN NOTE OF 12-22 FIRST ("GPU HANG + DEVICE LOSS IN AN
                 EXPERIMENT ... READ BEFORE ANY FURTHER STEP OF C"): the lp1 loss IS that hazard. When
                 BOTH recorders' buffers hold work, the conflict rules alone decide the GPU order, and
                 they have a hole nobody found (two losses now: give-way 12-22, exec2 free order +
                 kyty_threadsplit_overlap 12-26; same signature: fps drops, one command buffer hundreds
                 of ms long, ErrorDeviceLost). SAFE REGIME = the two buffers never both hold work:
                 old split "strict turns", exec2 "first policy" (FlushOtherStream submits the other
                 buffer at every hand-over) -> GPU order = execution order. RULE: under exec2 NEVER
                 create kyty_threadsplit_overlap (or any scheme that leaves both buffers open) without
                 telling the user first; it is hazardous until the ordering is PROVEN.
                 CONSEQUENCE FOR THE SIZING: in the safe regime the lanes cannot record side by side,
                 so what the lane split can still give is what the OLD split got from handing the
                 renderer over during download waits: kyty_threadsplit_pause_walk (+8% gameplay) and
                 _pause_dl (+1%) - code exists (bufferCache.cpp ~2333: SubmitForHandOver +
                 RendererPauseRelease/Acquire + g_download_windows keep-off; GuestGpu::PauseRelease
                 checks m_split) but is wired to the old split and to OverlapPolicy(). Candidate (A)
                 = wire it to exec2 lanes under first policy. Beyond that ("both threads inside the
                 caches", old estimate ~+11%) needs both buffers open = the hazard.
                 => (A) BUILT + COMMITTED 7e5dc157 (patch p51 = patches\exec2_download_handover_2026-
                 12-26.py; local HEAD, TWELVE commits unpushed): PauseRelease accepts a lane inside its
                 own operation, lanes install SetRendererPause, m_pause_back (prompt yield of the other
                 lane), SubmitForHandOver without OverlapPolicy when GpuExecStreams(). Switch files as
                 in the old split: kyty_threadsplit_pause + _pause_dl + _pause_walk (run-time), with
                 KYTY_EXEC2=1, KYTY_EXEC2_STREAMS=2, KYTY_PIPE_DEPTH=8192, kyty_exec2free_on, NO
                 kyty_threadsplit_overlap. ho1 title clean (forest path, 22 fps, ~60 walker downloads/s
                 handed over). Gameplay A/B toggling _pause_dl (errors 0 both): ho1g level on average
                 (13.38 vs 13.47; steady stretch 16 vs 13.3, later dips = scene events); ho2g (steadier)
                 15.22 vs 14.25 fps = +7%, ops/s 111.9k vs 98.8k (+13%), cpu/op 7.86 vs 8.82 us, wait/op
                 2.40 vs 0.86 us. ~350 walker downloads/s handed over (~270 ms/s), "kept off a window"
                 0 times, 0-2 faults handled again per 2 s. FIRST REAL GAIN OF THE EXEC2 PATH.
                 WHY NOT MORE: DownloadPauseOn switches the walker WINDOW BATCH off (bufferCache.cpp
                 ~2784) -> ~3x the GPU round trips. NEXT = batch + hand-over together: hand over at
                 FinishWalkerBatch's wait; needs keep-off + "published, not yet settled" for SEVERAL
                 windows per lane (today one g_download_windows / g_download_settle entry per role;
                 the other lane must be able to settle a published window itself, else it spins on
                 the keep-off while the returner waits for the renderer = deadlock).
                 free order + first policy in gameplay: 7 clean of 7 now (ex2g, st2g, dp1g, oc3, ho1g,
                 ho2g + is2g's off halves do not count).
                 *** USER 12-26 ~10:30: "Yes finish the lane split".
                 => BATCH + HAND-OVER BUILT + COMMITTED 1d3b125a (patch p52 = patches\exec2_batch_
                 handover_2026-12-26.py; THIRTEEN commits unpushed): run-time file
                 C:/Dev/kyty_exec2_batchpause (+ kyty_threadsplit_pause; NOT _pause_dl): the batch
                 stays on, FinishWalkerBatch hands the renderer over for its one wait;
                 DownloadWindowSet g_batch_windows (keep-off for every window of the batch, checked in
                 OtherDownloadCovers / WaitOtherDownload / the fast fault path) and g_batch_settle
                 (published, not settled: whoever meets it settles it); t_download_handed = true so
                 ReadMemory settles the walk's own window the careful way.
                 RESULTS (same boot, free order, errors 0, picture right): bh1 title clean; bh1g =
                 BALCONY TITLE scene +7-8% (16.6-17.1 vs 15.3-15.9); bh2g = BAR TITLE scene +3.6%
                 (14.40 vs 13.90); bh3g = GAMEPLAY: normal phase ~+1% (13.9 vs 13.75), slow phase
                 after the level restart +4% (4.08 vs 3.92). All batch round trips are handed over
                 (60-70/s gameplay) = only ~50 ms/s; "walker slow loads" are ~200 ms/s, i.e. three
                 quarters of a slow load is the batch's CPU work with the renderer (joins ~100
                 remembered windows per round trip: 12-14k window downloads per 2 s, 2.5k with bytes).
                 => FOR GAMEPLAY the hand-over WITHOUT the batch (_pause + _pause_dl + _pause_walk)
                 is the better set: +7% and LESS cpu per op (7.86 vs 8.82 us). Kept off / settled by
                 the other lane: 0-2 per 2 s (rare paths, exercised without error).
                 KEY INPUT OF THE TEST SCRIPTS (bh1g, bh2g stayed at the title): the user was NOT at
                 the PC and it was NOT locked -> Windows' foreground lock refused SetForegroundWindow
                 to the script and the J presses went to whatever was in front. FIX 1: kyty_input.ps1
                 verifies GetForegroundWindow, Alt-tap retry (worked: bh3g reached gameplay).
                 FIX 2 (patch p53, window.cpp, being tested = boot ki1): SCRIPTED KEYS in the
                 emulator: file C:/Dev/kyty_keys.txt with lines "<SDL key name> <hold ms>", taken (and
                 removed) by the window loop every 200 ms, pressed through HostInputKey; log lines
                 "[input] scripted key ...". kyty_input.ps1 now writes that file first and only falls
                 back to synthetic keys (window verified in front) if the file is not taken in 3 s.
                 Backup of the old helper: kyty_input.ps1.bak-2026-12-26.
                 => SCRIPTED KEYS TESTED + COMMITTED ebe9a29b (ki1: three "[input] scripted key J for
                 3000 ms" lines, gameplay reached). Test boots no longer need the window in front.
                 => LANES PRESET COMMITTED 753cdc99 (patch p54; local HEAD, FIFTEEN commits unpushed,
                 tree clean): start-up KYTY_LANES=1 or file C:/Dev/kyty_lanes_on = exec2 + streams 2
                 + depth 8192 + free order + hand-over during download waits WITHOUT the batch
                 (GpuLanesPreset / GpuLanesHandOver in render.h); run-time off of the hand-over part:
                 C:/Dev/kyty_lanes_handover_off (matches the scripts' clean-up pattern). ln1g
                 (gameplay A/B through the preset, errors 0; "absent" = hand-over ON): clean segments
                 13.08 vs 12.64 fps = +3.5%.
                 SUMMARY OF THE LANE SPLIT IN THE SAFE REGIME (same-boot A/Bs, all clean): hand-over
                 without batch, gameplay: +7% (ho2g), +3.5% (ln1g), level (ho1g, scene events); batch
                 + hand-over: gameplay +1-4%, title scenes +3.6% / +7-8%. So: a single-digit gain, as
                 the ceiling estimate said. Lanes vs the default path was never A/B'd in one boot
                 (start-up switch); exec2 without hand-over measured neutral against it.
                 LEFT OPEN: the loading deadlock (1 of ~20 exec2 boots, depth 8192; not reproduced;
                 watcher armed) -> the preset stays opt-in; the conflict-ordering hazard (two device
                 losses) -> anything with both buffers open stays off-limits.
                 Run recipe: run_switch_ab.ps1 -Name x -Switch C:\Dev\kyty_lanes_handover_off -Env
                 KYTY_LANES=1 (A/B of the hand-over); order check: add KYTY_DIAG_ORDER=1.
                 *** USER 12-26 ~11:45: "Yes" to my question "move on to removing the walk's GPU round
                 trips (completing the by-address stores)". !!! MY QUESTION WAS WRONG (I had not re-read
                 the 12-24 notes): the by-address stores + atomics ARE BUILT (3b7f8239, opt-in files
                 kyty_rtbuf_on + kyty_rtbufw_on + kyty_window_nowait_on, chain wait-free, sound) and
                 MEASURED TWICE BEHIND the default combination (ab3d, fixc3: full stack 13.05-13.90 fps,
                 thread 9.46-10.10 us/op vs default programs + chainpar 14.37-15.06, 9.04-9.05); since
                 then the default lost more of its waits (window batch, lazy readback). Nothing to
                 "complete" there; the user's open call is only whether to KEEP that opt-in stack.
                 Also already ruled out for the walker's waits (12-24/25, do not redo): label-readback
                 batch, mapped game buffers (5-6.5 GB heaps not mappable), dword mirror "hot reads",
                 wide 32 MB windows, value guessing (W1), per-reader batch windows, early submit of the
                 split passes.
                 TODAY'S WALKER WAITS, DEFAULT PATH (log lp2, per 2 s, ~15 fps): 0xcb9a 30x = 147-165 ms
                 (ONE 5 ms wait per frame, value differs each frame), 0x4aea 30x = 93-106 ms (one 3.3 ms
                 wait per frame, a CONDITION, value always 0 -> 0), 0x0f28 135-176x = 9-38 ms, 0xf733
                 30x = 23-27 ms; sum ~310 ms = ~155 ms/s. cb9a and 4aea are the cases the by-address
                 stack REFUSED too (per-frame pointers / condition). Both readers are on the compute
                 queue -> with KYTY_LANES their waits are handed over (that is the +3.5-7%).
                 "wait anatomy": 220-239 waits, 85-109 ms/s = GPU on work queued in front 31-47, on the
                 awaited buffer 22-33, end stamp to return 21-34. GPU busy 721 ms/s (graphics 524,
                 compute 178); compute buffers stand 260-271 ms/s behind graphics buffers.
                 NEW LEAD (not in the notes before, NOT BUILT): GAME-THREAD FAULTS. Default path, per
                 2 s: 3300-3600 faults from game threads reach the execution thread as commands; the
                 game threads wait 1570-1890 ms for it (~0.5 ms each), 2000-2300 of them queued while
                 the execution thread sat in a GPU wait; "0 served inside GPU waits" (fast path),
                 handling 210-239 ms (= ~11% of the execution thread; RunUrgentCommands is 14% in the
                 profile); only 177-223 of them download anything; page protection 229,682 changes =
                 287 ms per 2 s. CODE FACTS: only game READ faults use SendCommandSyncFast +
                 TryFastReadFault (bufferCache.cpp ReadMemory tail); WRITE faults (is_write) always take
                 SendCommandSync(full); read set says ~1200 of ~2100 tracked faults are writes;
                 TryFastReadFault returns false while m_fast_fault_blocked != 0 = during EVERY walker
                 batch (the batch's wait is where most GPU waits are now) and its early returns are not
                 counted. The execution thread is still ~94% busy, so the game threads' blocked time is
                 not the frame's limit - the gain to expect is on the execution thread's command share.
                 *** USER 12-26 ~12:00: "I want the lanes switch. So fix the deadlock" + ~12:15: "Make the
                 lanes switch the default once the soak is clean".
                 *** THE LOADING DEADLOCK OF THE LANE PATH - CAUSE FOUND + PROVEN (12-26 ~12:10):
                 ResolveThread stored m_lane_pushed[lane], PUSHED the operation, and only then stored
                 m_routed ("handed out"). A lane that executed the operation before that last store
                 computed in PublishPrefix: own frontier = routed (OLD, because done == pushed), other
                 lane's frontier = routed (old) -> prefix one operation short -> lane sleeps in
                 WaitPeek; the later m_routed store publishes nothing. A command processor waiting for
                 exactly that operation (WaitForExecution: snapshot ring, WaitFlipDone, ExecuteSync)
                 never wakes; lanes + resolve thread idle; heartbeat "busy=1 commands=0 queues: q0=..,
                 host ticks N submitted, N done" for ever.
                 PROOF: temporary switch KYTY_DIAG_ROUTE_RACE (patch kept: patches\lanes_routing_race_
                 PROOF_with_temporary_switch_2026-12-26.py; tool run_race_probe.ps1): =1 old order +
                 50 us pause in the window -> STAND-STILL at frame 366 within the first minute, stacks
                 (deadlock_race1.txt): both ExecutionLane threads + ResolveThread in SpscQueue::
                 WaitForElement, command processor in ProgressCounter::WaitFor <- WaitFlipDone <-
                 CpOpSetUconfigReg. =2 new order + the same pause before the push -> runs 300 s, title.
                 FIX: m_lane_pushed, then m_routed, THEN the push (safe for PublishPrefix's read order:
                 routed can only name an operation whose lane already has it as "pushed"); plus the
                 resolve thread publishes the prefix + Notify when it runs out of operations. The
                 temporary switch is out of the tree again.
                 TOOLS: run_lanes_soak.ps1 -Boots n -Name x (KYTY_LANES=1 gameplay boots, stops at the
                 first that does not come through).
                 => FIX COMMITTED 2e121238. SOAK ls (12:18-13:00): 6 OF 6 lane boots through the load
                 into gameplay, fatal 0 (fps 11.2 / 13.3 / 12.0 / 14.9 / 9.6 [scene event] / 14.1).
                 => LANES ARE THE DEFAULT, COMMITTED 4a0d9882 (patch p56 = patches\lanes_default_on_
                 2026-12-26.py; LOCAL HEAD, SEVENTEEN commits unpushed, tree clean, installed exe =
                 HEAD): GpuLanesPreset() = on unless KYTY_LANES=0 / file C:/Dev/kyty_lanes_off
                 (start-up), and only where recording thread + pipeline + resolve thread are on and
                 neither kyty_threadsplit_on nor kyty_asyncqueue_on exists. Hand-over part off at run
                 time: C:/Dev/kyty_lanes_handover_off. The old C:/Dev/kyty_lanes_on is not needed.
                 CHECKS: ld1g (no switch at all, gameplay, hand-over toggled): "[exec2] LANES ON"
                 lines, errors 0, picture right (switch_ab_on_131143.png; the other shot is the known
                 black death fade at fps 0); clean segments hand-over on 14.9 / 15.8 vs off 13.1-13.9.
                 ld1o (KYTY_LANES=0, title): clean, 0 [exec2] lines, 37 fps cabin scene.
                 NOTE FOR TESTS: every plain boot now runs the lanes. For the old single execution
                 thread pass -Env KYTY_LANES=0. Default-on applies to every game; only Wolverine tested.
                 STILL OFF-LIMITS: kyty_threadsplit_overlap with the lanes (both buffers open = the
                 unexplained device losses).
                 *** USER 12-26 ~13:25: "Yes, push and suggest where to continue?" -> PUSHED: fork =
                 4a0d9882 (8fd7493b..4a0d9882, branch wolverine-amd-fixes); nothing unpushed. Suggested
                 next (the user's pick is open): (1) find the hole in the stream-ordering rules with a
                 SHADOW CHECK in the safe regime (what would conflict ordering have submitted first vs
                 the execution order) - the only CPU lever left with a large ceiling (both lanes
                 recording side by side); (2) game-thread faults, a few percent; (3) draws 21% of the
                 thread; parked: big-table phase after a level restart, Logan's missing trousers.
                 *** USER 12-26 ~13:30: "Start with option one" (find the hole in the stream ordering).
                 HOW THE CONFLICT ORDER DECIDES (read in commandScheduler.cpp, do not re-derive): with
                 kyty_threadsplit_overlap a lane that takes the renderer keeps its buffer and only BUMPS
                 its reserved tick to the newest (TakeRendererReserved -> Bump; m_first stays); at a
                 Submit, OlderOtherFirst sends the OTHER recorder's open buffer ahead when its m_first
                 <= the caller's (bumped) tick -> after one hand-over each, WHICHEVER LANE SUBMITS FIRST
                 SENDS THE OTHER'S BUFFER AHEAD OF ITS OWN, whatever their contents; only Conflict()
                 (an access that must follow the other buffer's) fixes an order. In the "first" policy
                 a lane that takes the renderer with an OLDER recorded buffer flushes it first, so no
                 lane adds work to a buffer older than the other's open one = execution order.
                 THE MODEL (shaderResourceBarrier.cpp ~347): shader accesses of the two queues never
                 conflict - "the game's business ... its waits are honoured because a label reaches it
                 only when the work in front of it is done".
                 THE HOLE (found by reading, 12-26 ~13:50): under the PIPELINE the game's waits are NOT
                 honoured that way. A wait/condition of one queue on the other queue's label is decided
                 by the command processor from the PENDING value (CommandProcessor::ReadDecision ->
                 GuestGpu::PendingWriteValue) and becomes only an EXECUTION dependency (m_sync_after ->
                 GpuOperation::after). Lane L executes after lane O's label op, records into its open
                 buffer, and if O's lane submits first, L's buffer (with the work that WAITED) goes to
                 the GPU BEFORE O's buffer (with the work it waited FOR). Frequency: "exec2 order 2s:
                 ... N times a queue was put behind an operation of the other lane by a guest
                 synchronisation" = 450-640 per 2 s in gameplay (~17 per frame; lp1, the lost boot:
                 456-547), 0 at steady title scenes -> fits "title clean, gameplay loses the device".
                 (The old split without the pipeline read real label memory, so this hole is new with
                 the lanes; the 12-22 give-way loss must have another cause.)
                 BUILT (patch p57, UNCOMMITTED at the time of writing): GpuOperation::sync_point (first
                 operation a queue emits after such a synchronisation; every host command), counted in
                 "[diag] sync points 2s" with whether the other recorder's buffer still held unsubmitted
                 work (CommandScheduler::DiagOpenWork) - measurable in the SAFE order; and the rule for
                 the conflict order: at a sync point Conflict("a guest synchronisation") submits the
                 other buffer first. Boot sy = the measurement (default lanes, safe order).
                 sy (first form: sync point = new m_sync_after): 350-520 sync points per 2 s, the other
                 lane's buffer still held unsubmitted work at 58-115 of them; "this lane's buffer held
                 work too" = 0 always (= the first policy's invariant, confirmed).
                 SECOND FORM OF THE HOLE (found in ReadLabel): a label of the other queue that has
                 EXECUTED but not landed is read from g_queued_labels - no pending write, no
                 m_sync_after, no trace. -> WIDENED: every CommandProcessor::ReadDecision (a wait or
                 condition on guest memory) makes the queue's next operation a sync point
                 (GuestGpu::NoteDecision / m_sync_decided). sy2: 1850-3275 sync points per 2 s (~100
                 per frame), other buffer open at 100-230 of them (50-115/s) = the extra submissions
                 the rule would cost in the conflict order.
                 COMMITTED fe2401a7 (local; patch copy patches\sync_points_rule_and_diag_2026-12-26.
                 diff): diag + rule; the rule only acts with kyty_threadsplit_overlap, which stays OFF.
                 NOT TESTED IN THE CONFLICT ORDER (that is a real-GPU gamble: other holes may exist -
                 the 12-22 give-way loss was in the OLD split, where this hole did not exist, so at
                 least one more cause is out there, unless it was give-way's packet-level hand-over).
                 AND: the conflict order by itself gains NOTHING (ov1g: 14.2 vs 14.6 fps, one renderer
                 lock); it only matters as the base for "both lanes inside the caches at once" (per-call
                 cache locks, the big build, replay ceiling +40-65%). So the road is: (1) soak the
                 conflict order with the rule in gameplay [GPU risk, the user's go needed], (2) the big
                 build, (3) the gain. Asked the user 12-26 ~14:00.
                 *** USER 12-26 ~14:00: "Run the soak now. Then continue with the possible large gain".
                 co1 (TITLE, conflict order + rule, hand-over off): clean; the rule fires 180-214x per
                 2 s ("a guest synchronisation" among the conflict reasons); both buffers held work at
                 6-8 sync points per 2 s.
                 co1g (GAMEPLAY, same): FAILED IN THE LEVEL'S LOAD, 1 of 1 - NOT a GPU hang this time
                 but a CPU-side EXIT: "BufferCache: invalid buffer discovery request"
                 (bufferCache.cpp FindBuffer; "[diag] invalid buffer discovery 0x0000018c1155c27c size
                 0x3cc", stack FindBuffer <- RenderExecutor::FindBuffers <- DispatchDirectPass <-
                 RunSplitPasses <- DispatchDirect <- ExecuteDispatch <- ExecuteComputeQueueOperation,
                 lane 1) = a compute-queue dispatch materialized a JUNK descriptor = its walk read
                 wrong guest memory. Log bench_log_co1g_ERROR_full.txt. GPU clock stayed 2850 (no
                 driver reset). => THE SYNC-POINT RULE IS NOT ENOUGH: ANOTHER HOLE.
                 WHY THE LARGE GAIN NEEDS THE CONFLICT ORDER (thought through, do not re-derive):
                 lookups outside the lock on every operation = the lanes alternate per operation. In
                 the "first" policy every such hand-over flushes a command buffer (a lane must not add
                 to a buffer older than the other's open one) = one submission per operation. ONE
                 shared stream instead would interleave draws and dispatches per operation on the GPU
                 (render passes and dispatch runs cut to pieces, chainpar's gain lost). So: two
                 streams + conflict order, or nothing.
                 NEXT (building): STRICT SHADER RULE as a diagnostic (file C:/Dev/kyty_overlap_strict):
                 shader accesses of the two queues DO conflict (read after the other's write, write
                 after the other's read or write, by-address ones against everything), with counts by
                 reason and the programs. If gameplay then holds, the hole is in the model's "shader
                 accesses never conflict" and the list of pairs says which guest sync is missed.
                 cs1g (GAMEPLAY, conflict order + sync rule + STRICT, guards KYTY_DIAG_DISPATCH_GUARD /
                 _THREADS_GUARD on, hand-over off; patch p58, UNCOMMITTED): CLEAN - errors 0, fatal 0,
                 full A/B length incl. the level restart. "[diag] strict order 2s": 460-500 strict hits
                 per 2 s = a shader access met a shader access in the OTHER queue's still OPEN buffer,
                 i.e. with NO sync point of its lane in between (the sync rule would have emptied that
                 buffer): the compute queue's chain (0xa194, 0xfb3c, 0x0f28, 0xd500) against graphics-
                 queue programs 0x9439d0f68aa4828a, 0xb1b8b8b4ce99b497, 0xd4526a350524b689,
                 0x7b9afb57ad4a6c7b, 0x7bffb5abc15324cb (both directions: reads what was written,
                 writes what was read). Conflicts 1759 per 2 s in all (501 strict, 330 ranges, 244
                 split/linked, 208 guest synchronisation, ...); only 3.5% of scopes began while the
                 other buffer held work (lanes alternate in 300 us turns).
                 READING: 1 clean boot is not proof, but it fits "unsynchronised shader-to-shader
                 dependencies between the queues exist" (at 64 KiB / 16 MiB granularity - how many are
                 real byte overlaps is the next measurement: boot cs2g, tool strict_summary.py).
                 WARNING FOR THE LARGE GAIN: with per-operation alternation both buffers are open nearly
                 always, so strict hits would multiply (each = a submission); the game binds whole
                 heaps (42-45% of bindings over 1 MiB), where exact tracking cannot know what is read.
                 Also seen in the code: the ONE command processor thread takes whole submissions
                 round-robin from the guest queues (m_next_queue), so the emission order across queues
                 is the emulator's choice; the default order replays exactly that order on the GPU.
                 cs2g (second strict gameplay boot, with exact ranges per block; COMMITTED 67cf9d57
                 [diag] strict rule, local, 2 commits unpushed): CLEAN again (2 of 2 with strict;
                 without: lp1 lost the device, co1g junk descriptor, is2g clean). Over 534 s: 101,800
                 strict hits = 288 EXACT range overlaps (0x2c5450c5.. on the 256-byte sink
                 0x11d083ae00; 0x222d72bd.. (queue 1) writes 0x1193023900+0x4b0000 that 0x2c5450c5..
                 (queue 0) reads), 658 block-only, 40,693 with a binding over 16 MiB on the accessing
                 side, 60,161 "other" = the same pairs seen from the writer's side (superblock path).
                 => ~99% ARE: graphics-queue programs that READ THROUGH WHOLE-HEAP BINDINGS
                 (0xb1b8b8b4ce99b497 8172x, 0x9439d0f68aa4828a 6163x + 2604x, 0x7b9afb57ad4a6c7b,
                 0xd4526a350524b689, 0xf37853a7beaa8d80) against the compute queue's chain writing
                 inside those heaps (0xfb3c.., 0x0f28.., 0xa194.., 0xd500..); and 0xa194 (queue 1,
                 itself with a giant binding) reading what queue-0 programs 0x4e9c5e81.., 0x311b7ad8..,
                 0x7bffb5ab.. wrote. The emulator CANNOT know whether such a pair really overlaps.
                 VERDICT ON "THE LARGE GAIN" (12-26 ~14:45, mine): NOT REACHABLE ON THIS ROAD NOW.
                 (1) The conflict order is only sound here with the strict rule (or with a guest sync
                 I have not found); (2) with the strict rule and per-operation alternation nearly every
                 hand-over would meet a whole-heap reader/chain writer pair = a submission per hand-over;
                 (3) the "lookups outside the lock" prize is smaller than I said: lane 1's 124-179 ms/s
                 at the lookup sites is mostly GPU WAIT in walker slow loads (already handed over), and
                 lane 0's draws are pre-walked by the resolve thread already - what is left to move is
                 ~100 ms/s (~10%). The replay ceiling of +40-65% assumed fully independent lanes.
                 Do not re-propose: conflict order as a base for per-operation alternation; one shared
                 stream with per-operation alternation (cuts render passes and dispatch runs).
                 OPEN QUESTION KEPT: which guest synchronisation orders the chain against the whole-heap
                 readers (if any) - SetPredication reads memory after WaitForExecution without a sync
                 point (occlusion results), nothing else found.
                 *** USER 12-26 ~14:55: "Page fault. The phase after level load is less problematic" +
                 "continue with the fault fast path once the numbers are in".
                 FAULT KINDS MEASURED (diag patch p59 "[diag] fault kinds 2s", boot fk, default lanes,
                 gameplay; per 2 s): game READ faults ~25-35, all downloads (18-31 ms). Game WRITE
                 faults: ~2000 NOTHING LEFT TO DO when served (16-29 ms handling), ~950 settled WITHOUT
                 a copy (22-31 ms), ~150 downloaded (103-119 ms). Fast path refusals are noise (reads
                 are few). Game threads wait ~470 ms per 2 s for the renderer in all. So no-copy faults
                 cost ~25 ms/s of handling + ~3000 interrupting commands; the real downloads ~55 ms/s.
                 (12-21 note says the same: 86% of write faults exist only because the GPU-written
                 marking is coarse; worth 3-5% at most. Skipping write-fault downloads = RULED OUT.)
                 WHY "nothing left": MemoryTracker::InvalidateRegion (game thread, region lock) sends a
                 fault to the renderer only when the page is GPU-modified; serving one settles the whole
                 512 KB window, and other game threads' faults in that window were queued meanwhile.
                 (Boot fk hit rec_boot's 900 s limit although the emulator ran fine in gameplay: its
                 20 s window never came - not understood, the next boots worked; watch for it.)
                 BUILT (patch p60, UNCOMMITTED at the time of writing): FAULT JOIN, run-time file
                 C:/Dev/kyty_faultjoin_on: BufferCache::FlushWriteFault - a game thread whose write
                 fault falls in a 512 KB window another thread's fault is being served for waits for
                 that one, then asks the tracker again (InvalidateRegion: decides + marks CPU-written
                 under the region lock); only if the page is still GPU-written does it go to the
                 renderer. Diag "[diag] fault join 2s". Test fj1 (title) + fj1g (gameplay A/B).
                 RESULT (COMMITTED 413e9993, local; OPT-IN; three commits unpushed): fj1 title clean
                 (1200-1300 joins per 2 s, all then needed nothing); fj1g gameplay clean (errors 0): with
                 the join the "nothing left to do" faults at the renderer 2024 -> 0-1 per 2 s, faults
                 from other threads 3190 -> 650-730, game threads' wait 280 -> 40-110 ms per 2 s; the
                 fps of that boot is unreadable (scene events in most segments). fj2 = SAME-BOOT A/B AT
                 A STEADY TITLE SCENE (new tool run_switch_ab_title.ps1; forest path, 22.5 fps, every
                 segment within 22.0-23.0): on 22.43 fps vs off 22.54, cpu/op 6.79 vs 6.71 us, wait 1.45
                 vs 1.46 = NO GAIN. => THE PAGE-FAULT PATH IS NOT A LEVER: the no-copy faults cost the
                 renderer ~1%, the real downloads (~150 per 2 s) are needed (12-21: ruled out skipping)
                 and run nested (the lane goes on with operations), the game's threads are not the
                 limit. Do not re-propose a write-fault fast path. (RunUrgentCommands' 14% in profile
                 lp2 INCLUDES the operations a nested fault download executes - not overhead.)
                 TOOL: run_switch_ab_title.ps1 -Name x -Switch file = A B B A x3 at the title = the
                 clean way to A/B anything that also acts at the title (no scene events).
                 NEXT: fresh per-lane profile of the current default (boot lp3).
                 PROFILES OF THE LANES DEFAULT (lp3, lp4; gameplay ~12-14.5 fps; profile_now.ps1 now
                 samples SIX threads and passes the build directory as symbol path - the PDB is in
                 _Build\windows, see memory kytyps5-profiler-needs-pdb-path; names of static functions
                 are STILL the neighbour's, so the PDB seems to hold public symbols only):
                 lane lines: lane 0 holds the renderer 596-611 ms/s, waits for it 225-233; lane 1 holds
                 516-530, waits 294-355 (sum of holds ~1120 = ~110 ms/s side by side).
                 GRAPHICS LANE (wall time): executing graphics-queue operations 42-56%; waiting for the
                 renderer 17-19%; WAITING FOR THE COMPUTE LANE at sync points (WaitForLane) 6-16%; no
                 operation queued 13-16%; commands of other threads 7-10%. Inside the operations:
                 DrawAuto 18-27% (PrepareDrawRenderState 9-14, ExecutePreparedDraw 9-14), RunSplitPasses
                 21-25% (GetComputeProgram 15-17), DispatchDirect 5-7%; MaterializeResources 16-22%
                 inclusive = split-pass programs ~8.6 (FindModule<1>), pixel shaders ~4, vertex ~1.4,
                 plain compute ~1.8; of it the JIT walker 5-6%, the rest MaterializeImpl bookkeeping in
                 small pieces (specialization buffers 4%, ImageHeap::Acquire 0.5%, clock reads 0.6%).
                 No single hot spot.
                 COMPUTE LANE (wall time): operations only ~22%; WALKER SLOW LOADS -> DownloadBuffer
                 Memory 31-33% inclusive, of it MasterSemaphore::Wait 27.8% (GPU round trips, renderer
                 handed over); LockPatient 28.4% inclusive (16.9% at turn starts, the rest getting the
                 renderer back after a hand-over); no operation 7%; WaitForLane 7%; RebindBuffers/
                 ObtainBuffer 10%, RangeSet::Add 4.2% self, NtProtectVirtualMemory 2.5%.
                 => WITH THE LANES THE COMPUTE LANE IS LATENCY-BOUND: over half of its time is waiting
                 (GPU round trips of the walker + getting the renderer back), and the graphics lane
                 waits for it at sync points 6-16% of the time. The recording threads spin 80% of a core
                 each in SpscQueue::WaitForElement (harmless with 16 logical cores, noted).
                 The busiest game thread: 84% guest code, 12% fault handling (9% blocked in
                 SendCommandSync) - with the fault join that blocked part goes away, without fps.
                 *** USER 12-26 ~16:10: "Shorten the GPU round trips on the compute lane. Getting FPS to
                 playable levels is still the top priority" + "Check again the notes if something is now
                 feasible and again check upstream, forks and GTA vi projects for code and ideas".
                 ROUND TRIPS TODAY (lanes default = hand-over WITHOUT the batch; log lp4, per 2 s):
                 walker waits by reader: 0x0f28 1193x = 405 ms (0.34 ms each, ~43 per frame, "0 differ"),
                 0xa194 226x = 49 ms, 0x087a 25x = 25 ms; 509-563 downloads handed over (370-438 ms);
                 "wait anatomy" (only the ~90 waits/s it notes): 49-56 ms/s = GPU on work queued in
                 front 21-27, on the awaited buffer 10-13, END STAMP TO THE WAIT'S RETURN 16-19 (= ~0.19
                 ms wake-up per wait). FLOOR (12-20 note "PER-SUBMISSION COST"): any submission takes
                 the GPU ~0.25 ms -> fewer round trips is the lever. MasterSemaphore::Wait: 20 us slices
                 of waitSemaphores only when the wait service applies; a HANDED-OVER wait
                 (RendererPaused) blocks in one waitSemaphores(UINT64_MAX).
                 bt1 = SAME-BOOT A/B AT A STEADY TITLE SCENE, switch kyty_exec2_batchpause under the
                 lanes default (absent = default, present = BATCH + hand-over): 16.87 vs 16.00 fps =
                 +5.4%, thread 10.89 vs 14.11 us/op (wait 1.38 vs 5.05, cpu 9.51 vs 9.06); ~105 batches
                 per 2 s, all handed over. bt1g = the same in gameplay (running at the time of writing).
                 NOTES SWEEP (agent, 12-26; items whose old reason no longer holds, by its ranking):
                 (1) split-dispatch CPU on the graphics lane (share the caller's materialization across
                 passes, read/scan the call table once; "big change, each <= ~10%"); (2) THINLTO + AVX2
                 BUILD: measured -6.5% per lookup / ~+3% fps, not adopted only for my build loop
                 (_Build\windows_lto kept); (3) SIDE COPY for downloads whose writer is submitted
                 (kyty_sidecopy_on; 0.12 vs 0.27 ms; caused the 12-15/16 hangs, fixed by StampWrites;
                 must be checked against two streams); (4) WIDE WINDOWS (kyty_widewindow_on, 32 MB
                 settle in tracked memory; "suspected crashes" were from the side-copy period, never
                 re-tested; 0x0f28's load lies in a tracked range, writer done = its exact case);
                 (5) by-address stack: one A/B under the lanes, expect neutral; (6) 0xcb9a count on the
                 GPU / 0x4aea condition; (7) SplitGroup > 1 (30-minute compile figure never re-measured
                 after the 12-14 root cause); (8) flip handed back at the presentation copy's submit;
                 (9) never swept: KYTY_EXEC2_SLICE_US, periodic submit interval.
                 FORK CHECK (agent, 12-26): upstream main unchanged (d3e32515); zm-perf, simnJS repos,
                 Senaxx unchanged. NEW: alielmorsy/yotei-port (GPL-2.0, 96 ahead, 12-24..26; claims
                 28-40 fps calm / 17-24 busy in Ghost of Yotei): 6c507732 + a16b6ea5 "FULL_SELECTOR /
                 FULL_ROWS" (offer the superset instead of reading a GPU-written selector/count back),
                 cpuOnlyLoads.h (words only the CPU writes are read without waiting), KYTY_ASYNC_COMPUTE
                 (listed shaders on their own Vulkan compute queue, two-part tick, MasterSemaphore Free
                 vs Finished, labels held until AfterCompute), FAST_WRITES (guest memcpy/memset/packet
                 builders through the backing alias, no fault), JOIN_MAPS, descriptor sets written on
                 the recording thread; fa4683ee hot copies of one pass share a submit + fence; ba1b452d
                 vkQueueSubmit2 + bulk pool resets. carbonimax/Kytsu 963ddb4f: adaptive spin (poll the
                 timeline semaphore up to 96 us before blocking); AnyPS5 PR #1452: 100 us fence spin.
                 Upstream PRs: #2936 submit when the GPU is idle (every 8 draws; GT7 title 15-17 ->
                 21-24), #2802 readback of submitted data in a detached buffer without a flush (= our
                 side copy), #2909 GPU-written mask selects table slots on the GPU. CarRamRod 7f091b4c /
                 Crispy81 a6148928: the recording thread submits itself; 211e21ea / 035c477e occlusion
                 results published as priority operations. PaN1C27 (GPL-3-derived code inside: IDEAS
                 ONLY): c046e99d promoted shader variant reading raw buffers by address after repeated
                 GPU-dirty walks (= our rtbuf idea), 76c57df3 COND_EXEC with a no-op body skipped.
                 PegasusVI v3.4.2 (GPL-3, ideas): MWAITX/UMWAIT in spin waits. vodka still DMCA-blocked.
                 Agent scratch: scratchpad\research. CHECKED AGAINST W1 HISTORY: "CPU-only loads" does
                 NOT fit 0x0f28 (its "0 differ" breaks while objects spawn: predict3 refused it at 52 of
                 256) - value assumptions stay ruled out.
                 bt1g (GAMEPLAY, batch + hand-over vs the default, errors 0): NO GAIN - comparable
                 segments 13.58 fps with it vs 12.92-14.08 without; most of the boot sat in the restart
                 phase. => batch + hand-over = +5% at a steady title, level in gameplay: DEFAULT STAYS
                 (hand-over without the batch).
                 WAIT POLL, BUILT + RULED OUT (patch kept: patches\wait_spin_poll_NO_GAIN_2026-12-26.
                 diff; file kyty_waitspin_on, KYTY_WAIT_SPIN_US 300): MasterSemaphore::Wait polled
                 getSemaphoreCounterValue before blocking. ws1 (steady title, 33 fps): 33.18 vs 33.03
                 fps, wait per op 3.24 both; 1320-1355 waits per 2 s ended in the poll (0.1 ms each),
                 470-500 went on to block. => THE WAKE-UP IS NOT THE COST OF A ROUND TRIP (as noted
                 12-23; holds under the lanes). Do not redo.
                 NEXT: wide windows re-test (ww1 = steady-title A/B of kyty_widewindow_on, breadcrumbs).
                 WIDE WINDOWS RE-TESTED + RULED OUT FOR SPEED (no device loss this time, errors 0 in
                 both): ww1 steady title 22.18 vs 22.60 fps (cpu/op 6.85 vs 6.59; each wide settle walks
                 ~6600 pages: 91 windows, 600k pages skipped per 2 s); ww1g gameplay steady segments
                 12-12.5 / 10-11 with it vs 13-14.5 without, cpu/op 10.4-11.9 vs 9.1-9.4. Do not redo.
                 SIDE COPY UNDER THE LANES (testing; patch in the tree, UNCOMMITTED): its "writer is
                 submitted" test compared page ticks with the CALLING lane's CurrentTick(); with two
                 recorders the other lane's OPEN buffer can hold an older tick -> new CommandScheduler::
                 OldestOpenTick() (min of both recorders' m_first, else CurrentTick), used in
                 DownloadBufferMemory's side decision. The side path already waits for the recording
                 threads (WaitRecorded) and returns before the hand-over block = side copy holds the
                 renderer for its ~0.12 ms fence wait but does NOT flush the lane's own buffer (the
                 hand-over path submits it every time; returning from a hand-over also flushes it:
                 TakeRendererReserved, first policy). Test sc1 (steady title), then gameplay.
                 sc1 (steady title, breadcrumbs): CLEAN, picture right, 23.63 vs 22.80 fps = +3.6%
                 (every on-segment above every off-segment), gpu/op 4.77 vs 5.22 us; 580-830 side copies
                 per 2 s at 0.4-0.5 ms each (holding the renderer).
                 !!! sc1g (GAMEPLAY): SLOWER (steady segments 10.5-12.5 fps with it vs 12-14.5 without,
                 cpu/op 11.4-11.7 vs 8.8-9.5) AND A GPU HANG -> DEVICE LOST in the fourth on-segment
                 (fps 8.9, 3.5, 1.1, then "vkQueueSubmit (recording thread) failed: ErrorDeviceLost");
                 breadcrumbs: ten dispatch-indirect of 0x78272daf629b667c started and not finished (the
                 shader of the old hangs = junk inputs). Driver reset, PC fine, GPU clock still 2850.
                 Log bench_log_sc1g_ab_full.txt. => THE SIDE COPY IS UNSAFE UNDER THE LANES TOO (with
                 the OldestOpenTick fix) AND LOSES IN GAMEPLAY: RULED OUT FOR GOOD. Patch kept as
                 patches\side_copy_oldest_open_tick_DEVICE_LOSS_IN_GAMEPLAY_2026-12-26.diff; tree back
                 at 413e9993. Never switch kyty_sidecopy_on in gameplay again.
                 BALANCE OF THE ROUND-TRIP WORK 12-26: batch + hand-over level in gameplay; wait poll
                 no gain; wide windows slower; side copy slower + device loss. The round trips of the
                 compute lane are NOT made cheaper by any of the known mechanisms.
                 ThinLTO + AVX2 RE-MEASURED UNDER THE LANES = NO GAIN (exe\base413.exe vs exe\lto413.exe
                 = HEAD 413e9993, tool run_exe_cmp.ps1 = alternating title boots; three boots landed in
                 the same 12 fps title scene: base 12.32 / 11.97 fps, cpu 62.1 / 63.7 ms/frame, draw
                 materialize 2.79; lto 12.20 fps, 61.9 ms, 2.84). Ruled out; do not redo.
                 By-address/no-wait stack NOT re-tested under the lanes: 4 of 12 gameplay boots stalled
                 with it on 12-24 (cause unknown), gpu +19% - not worth a boot.
                 SPLIT DISPATCH COST TODAY (log ww1g, steady 13-14 fps segments, per 2 s): 1300-1480
                 passes recorded in 120-140 ms (~95 us per pass; materialize 2700 calls = ~90 ms, of it
                 the walker ~70%) = 60-70 ms/s of lane 0's ~570 ms/s with the renderer = ~11%. Pre-walk
                 on worker threads is on (530 walks, 157 left to the GPU thread). Small lever (+3-5% if
                 halved); NOT started.
                 SUBMISSIONS TODAY (same log): 3505 command buffers per 2 s = ~1750 submits/s = ~130 per
                 frame, GPU busy only 433 ms/s; lane turns 982 + 832 per 2 s (761 + 575 ended by the
                 slice / a returning lane), every turn start = FlushOtherStream (the other recorder's
                 open buffer is submitted). TESTING (patch p62, UNCOMMITTED): run-time turn length, file
                 C:/Dev/kyty_exec2_longslice_on -> KYTY_EXEC2_SLICE_LONG_US (2000) instead of 300; sl1 =
                 steady-title A/B. Changes no order, only how long a lane keeps the renderer.
                 sl1 (both lanes 2 ms turns vs 300 us, steady title): 14.53 vs 14.49 fps = NO GAIN (cpu
                 per op -4%, wait +7%). pr1 (file kyty_exec2_prio_on = "compute lane first": the graphics
                 lane yields after its current operation as soon as the compute lane waits, compute lane
                 keeps 2 ms): 21.93 vs 21.71 fps = +1% = noise level; the compute lane's wait for the
                 renderer fell 235 -> 25 ms/s and it changed nothing. BOTH RULED OUT, patch kept:
                 patches\exec2_turn_length_and_compute_first_NO_GAIN_2026-12-26.diff. Do not redo.
                 !!! READING THE LANE LINES: "holding the renderer" of a lane INCLUDES the time it had
                 the renderer handed over inside a download wait (the turn timer spans the operation).
                 Title scene pr1: lane 1 "holds" 742 ms/s but 390 of it is waiting on the GPU; lane 0
                 holds 364 and waits 300 ms/s for operations of the compute lane. => AT THE TITLE the
                 chain is: compute lane <- GPU round trips (39% of its time; ~2600 submits/s). In
                 GAMEPLAY (ww1g): lane 0 571, lane 1 516 incl. ~170 GPU waits -> real occupancy of the
                 renderer ~92%, both lanes without work ~13% (the game's side), so there the CPU time
                 per operation with the renderer is what counts, and there is no hot spot.
                 BALANCE 12-26 EVENING: seven experiments, none gains in gameplay (batch + hand-over,
                 wait poll, wide windows, side copy [device loss], ThinLTO + AVX2, turn length, compute
                 lane first). Tree = 413e9993, installed exe = 413e9993, nothing uncommitted.
                 *** USER 12-26 ~18:10: "What about the idea from the yotei project?" and: "'the' title
                 might be incorrect? As there are multiple" -> RULE: THERE ARE SEVERAL TITLE BACKGROUNDS
                 (forest ~22-23 fps = sc1; cabin with the fireplace ~21-22 fps = nw1; a ~33 fps one; a
                 ~12-14 fps one; fps does NOT identify the scene - forest and cabin are both ~22). Name
                 the scene from the screenshot with every title result; one title boot speaks for ONE
                 scene only; a second scene + gameplay before any conclusion.
                 YOTEI "FULL_SELECTOR / FULL_ROWS" READ IN THE DIFF (research\yotei_a16b6ea5.diff,
                 ResourceMaterialization OfferedKeys / ResolveSelectorKeys): for an indirect descriptor
                 whose GPU-written selector picks one of <= 32 keys / table rows, ALL rows are offered
                 and the selector is not read back. Wolverine's waits are NOT that shape: 0x0f28 reads a
                 GPU-written byte offset, 0xa194 counts, inside the per-object memory = the superset is a
                 memory bound around the object = OUR "bound and drop" (stage 2, kyty_window_nowait_on,
                 WindowBoundFor). Same family; nothing to port.
                 nw1 (cabin title scene, lanes default, breadcrumbs, switch kyty_rtbuf_pause with
                 rtbuf_on + rtbufw_on + window_nowait_on present; ABSENT = stack active): clean, +4%
                 (21.2-21.6 vs 19.8-21.4 fps; wait/op 2.81 vs 4.07, gpu/op 4.43 vs 4.94) BUT ONLY STAGE
                 1 ENGAGED: 0x0f28 580 -> 0 waits per 2 s, the wait moved to 0xa194 (627x = 516 ms);
                 "by-address windows: 0 loads did not wait"; reason 2 = fewer than WindowLearned (128)
                 anchors: 0xa194's extent [1416, 219976) seen at only 40 places (the scene has 40
                 objects); 0xcb9a / 0xd18a at 1 place, 0xf733 at 5. IDEA (not built): trust a bound from
                 fewer places when it was confirmed by many walks (e.g. >= 32 places and >= 2000 walks);
                 the 128 rule came from a title hang 12-23 (0xd18a: a per-frame pointer, 1 place).
                 nw1g = the same in gameplay, stack PAUSED while loading (pause file present from the
                 start; the 12-24 load stalls happened with it active), running.
                 nw1g RESULT (gameplay, errors 0, no stall, GPU clock 2850): THE FULL STACK ENGAGED
                 (50-57k loads per 2 s did not wait, 25-28k bounds of ~2.05 MB each; waiting on the GPU
                 266 -> 59 ms/s; wait/op 2.7 -> 0.9-1.9 us) AND IT IS ~10% SLOWER: steady segments
                 10.5-12 fps active vs 12-14.5 paused; cpu/op 11-12.3 vs 9.3-9.9 us.
                 WHY (budget lines, same boot): with the hand-over the waits were ALREADY overlapped by
                 the graphics lane, so removing them frees little; the no-wait path adds CPU WITH the
                 renderer: lane 1 really holds ~380 ms/s paused (645 minus 266 of handed-over waits) vs
                 490 active = +110 ms/s, and then both lanes queue for the renderer (lane 0 waits 366
                 vs 199 ms/s). Of the +110: PAGE PROTECTION 358 vs 167 ms per 2 s (210k vs 135k changes)
                 = +95 ms/s = nearly all of it (the 2 MB bounds: above = hi*2 + 1 MiB although 0xa194's
                 real extent is ~220 KB; ~3 protection changes per bound).
                 => under the lanes the no-wait path pays only if a bound costs (almost) no page
                 protection: (a) do not re-protect / re-mark a bound that is already marked, (b) tighter
                 bounds (drops outside a bound = hang hazard, 12-23: tell the user, title first).
                 *** USER 12-26 ~18:55: "Yes, do both options" (cut the bounds' page-protection cost:
                 skip re-protecting + tighter bounds).
                 TIGHTER BOUNDS = COMMITTED dcbe0ef6 (local): KYTY_WINDOW_MARGIN_PCT (default 100) /
                 KYTY_WINDOW_MARGIN_KB (default 1024) in WindowBoundFor. nw2g (gameplay, PCT=25 KB=64,
                 errors 0, NO store dropped, no hang, clock 2850): bounds 687 KB on average (gameplay
                 extents [264, 437896)); steady segments active ~11.9 vs paused ~12.0 fps = LEVEL (was
                 -10% with 2 MB). BUT the costs did not fall: page protection 373 vs 145 ms per 2 s
                 (200k vs 113k changes), readback 2080 MB copied / 1018 MB published per 2 s vs 173 /
                 167, 71.7k vs 22.4k pages released; lane 0 + lane 1 hold 521 + 493 ms/s (renderer
                 saturated, both wait ~370 ms/s for it).
                 WHY THE SIZE IS NOT IT: every dispatch marks its WHOLE bound GPU-written (untracked,
                 at once: descriptors.cpp comment, the 12-23 title hang); the game's CPU accesses meet
                 those falsely marked pages -> their 64 KB chunks become "wanted" (NoteReadbackWanted,
                 30 s+) -> every label the readback copies and publishes the marked parts of those
                 chunks and RELEASES the pages -> the next dispatch protects them again. = false marks
                 -> false readback -> release / protect cycle per frame.
                 "SKIP RE-PROTECTING" AS I OFFERED IT IS NOT POSSIBLE: the pages are released in
                 between. Keeping tracker pages marked after the publish (bytes gone from
                 m_gpu_modified_ranges) breaks the tracker's invariant (ValidateGpuDirtyOwnership) and
                 the fault handler only unmarks after a download that copied or filtered - NOT BUILT.
                 ESTIMATE OF THE PRIZE: active holds 1014 ms/s at ~11.9 fps = 85 ms of renderer time per
                 frame; without the extra 114 ms/s of protection = ~76 ms -> ~13.4 fps = ~+12% over
                 paused in gameplay (plus the publish memcpy of 0.5 GB/s). Uncertain, one boot.
                 DESIGN LEFT (not started, hang-prone code, user's call): "mark at once, protect only
                 what was written" = the bound's pages get the tracker's GPU-dirty bit at bind (the
                 walker's inline check sees them pending - what the 12-23 hang lacked) but stay
                 UNPROTECTED (MemoryTracker::SetUnprotected exists) and tracked; after the dispatch the
                 bitmap scan (RecordAddressWrite bits) protects only the written pages and clears the
                 rest out of m_gpu_modified_ranges; the readback then sees only real writes.
                 *** USER 12-26 ~19:30: "Yes, build it" (mark as pending, protect only what was written).
                 RE-READ OF THE 12-23/24 NOTES FIRST (lines ~880-1030): a TRACKED binding ALREADY sets
                 gpu_dirty on every page at bind and only leaves the access watcher out (lazy
                 protection) = the wanted model; the "tracked = bit comes later" explanation in the
                 descriptors.cpp comment was WRONG (noted 12-24); the old tracked-bound attempt died of
                 the missing fills and of the large-mark eviction bug (fixed 280930d2). RecordAddress
                 Write existed and was NOT CALLED; tracked bindings are >= 16 MB (WriteTrackMinBytes),
                 so every bit consumer trusts the bitmap only via NewestLargeMark.
                 BUILT (patch p65, UNCOMMITTED, opt-in run-time file C:/Dev/kyty_boundtrack_on, only
                 meaningful with the no-wait path): (1) emitter: StoreIndirectBuffer + the by-address
                 atomics call RecordAddressWrite when bit 63 of the buffer's bound slot is set
                 (WindowRecordFlag; pages field masked to 23 bits); (2) descriptors.cpp: a bound of a
                 by-address written buffer is bound tracked (bound_tracked), slot bit 63 set;
                 (3) BufferCache::ObtainBuffer(.., tracked_bound): m_bound_keys (exact ranges) make
                 DiagNoteGpuWrite / NoteWriteSeq treat the bound as a LARGE MARK whatever its size;
                 m_bound_lazy = pages bounds left unprotected; an UNTRACKED writer over them calls
                 MemoryTracker::ProtectWritten (the "sticky m_unprotected + untracked writer = readable
                 stale page" fragile spot, only where bounds are); PublishReadback gives a released
                 page inside m_bound_lazy back to lazy protection (RestoreLazy). [diag] "tracked bounds
                 2s". Not changed: the label readback leaves tracked ranges out (really written array
                 pages then come by fault + bitmap download) - watch the fault counts.
                 TEST bt1x (running): gameplay, no-wait active from gameplay on (ab_after_switch.ps1
                 now removes $env:KYTY_AB_REMOVE first = the loading pause), A/B of kyty_boundtrack_on,
                 margins 25% + 64 KB, breadcrumbs.
                 RESULTS OF THE TRACKED BOUNDS (all gameplay, errors 0, no store dropped, no hang, clock
                 2850; tree REVERTED to dcbe0ef6 afterwards, the work is patches\tracked_bounds_p65_p66_
                 CLEAN_BUT_SLOWER_2026-12-26.diff = p65 + p66, applies on dcbe0ef6):
                 bt1x (p65 only; A/B of kyty_boundtrack_on inside the active no-wait state): the false
                 readback is GONE (78.6 MB copied / 8.9k pages released per 2 s vs 1496 MB / 53k) BUT
                 game READ faults 912 downloaded per 2 s (361 ms; default: 15-25) - the really written
                 pages are tracked, so the label readback leaves them out; fps equal or lower.
                 p66 = the label readback also takes the pages scans found written (m_bound_written,
                 m_bound_pending in RecordReadback; PublishReadback runs before PublishLazyScan, so a
                 published page is not protected by the scan).
                 bt2x (p65 + p66; A/B full no-wait + tracked bounds vs paused): active 10-11 fps vs
                 paused 10.5-12 = still 5-10% BEHIND; read faults 705 per 2 s (242 ms), "ranges newer"
                 10227 (default ~2000), 441-868 MB of "written" bound pages offered per 2 s, page
                 protection 443 ms; and in the PAUSED segments of that boot the new bookkeeping runs too
                 (43-58k ProtectWritten calls per 2 s, read faults 317) = the paused side is slower
                 than a real default.
                 WHY: (1) the bitmap's bits are NEVER CLEARED except by a download, so "written" = ever
                 written -> nearly all array pages are offered and protected at every label (~35 labels
                 a frame); (2) bounds of neighbouring objects overlap and a tracked bound is a large
                 mark over its whole range, so any later binding of an overlapping bound makes a
                 recorded copy "older than a write" (NewestWriteSeq) -> the publish is skipped -> the
                 scan protects the page -> the game's read faults.
                 WHAT THE NUMBERS SAY ABOUT THE PRIZE: in an active segment at 13.0 fps the lanes hold
                 469 + 403 ms/s and are without work 242 / 295 ms/s (the GAME is blocked: 959 ms per
                 2 s waiting for the renderer in faults) = 67 ms of renderer time per frame vs ~73 paused
                 -> ~+10-15% IF the read faults went away. Not reached.
                 WHAT IT WOULD TAKE (not started, user's call): (a) a GPU pass at each label that clears
                 exactly the bits the scan read (a compute shader like the collect shader; whole words
                 cannot be written from the CPU, later writers set bits meanwhile), with pages a scan
                 found written turned into untracked-dirty on the CPU; (b) freshness per page instead of
                 per bound for the publish check. Both in hang-prone code.
                 *** USER 12-27: "Yes, build the bit-clearing pass". BUILT, FOUR GAMEPLAY BOOTS, ALL CLEAN
                 (errors 0, no hang, clock 2850), STILL ~10% BEHIND THE DEFAULT -> NOT IN THE TREE:
                 patches\tracked_bounds_collect_pass_p65-p68_CLEAN_BUT_10PCT_SLOWER_2026-12-27.diff
                 (applies on dcbe0ef6; includes p65; p66's readback part replaced; scripts p67.py/p68.py
                 beside it). Tree + installed exe = dcbe0ef6 again. New tool: seg_budget.py <log> <marks>
                 (per segment means: fps, lane holds, faults, protection).
                 WHAT IT IS: gpu_bound_collect.comp at each honest label (RecordBoundCollect before
                 RecordLazyScan): per pending bound page, if its bit is set (or the page is "forced")
                 take a staging slot (atomic counter), copy the page, clear the bit. Publish (before
                 PublishReadback, PublishBoundCollectsUpTo(serial)): bytes to guest memory, page settled
                 clean when nothing wrote it since (exact tests: m_bound_pending, per-lane open lists
                 m_bound_open filled at ObtainBuffer and moved at that lane's StampWrites, later
                 collections' lists, large-mark + page sequences). Bounds no longer large marks:
                 g_bound_marks = tick + seq per 128 KB word. Hooks: DownloadBufferMemory publishes
                 collections in flight over its range first, TryFastReadFault refuses them, LazyScanNow
                 publishes all. "Forced" = small untracked writers (<= 256 KB) over bound pages are
                 copied whatever their bit says (ProtectForced where no collection follows).
                 RESULTS (same-boot A/B, active vs paused; scene = the usual gameplay start):
                 bc1 (pass only): read faults still 757-1062 per 2 s - found why with bc2's counter:
                 THE CHAIN'S OWN SHADERS (0xfb3c ~14 KB x9585, 0x0f28 ~100 B x5858, 0xd500 ~120 B x5171,
                 0xa194 ~12 KB x3630 per 2 s) also write the same object pages through small ordinary
                 buffers that set no bits -> each such write protected the page again.
                 bc3 (+ forced pages <= 64 KB): read faults 150-220, active 11.6 vs paused 12.8 fps
                 (but the paused side used the forced path too). bc4 (+ <= 256 KB, paused side = real
                 default): active 10.8 vs paused 12.3 fps = -12%; page protection 328 vs 186 ms per
                 2 s, read faults 89 vs 29, 93k pages copied per 2 s (80 ms publishing).
                 WHY IT CANNOT WIN (the finding to keep): with the hand-over the chain's GPU waits are
                 already overlapped, so the only currency is REAL renderer work per frame = lane holds
                 minus handed-over GPU waits: paused 1165 - 276 = 889 ms/s = 72 ms/frame, active
                 997 - 87 = 910 ms/s = 84 ms/frame (bc4; bc3: 65 vs 79). The no-wait path does 12-14 ms
                 MORE real work per frame; even with every measured excess gone it only reaches parity.
                 MY "+10-15%" OF 12-26 WAS WRONG: I compared lane holds (67 vs 73 ms/frame) although
                 the paused holds include the handed-over waits - my own caveat. The remaining excess
                 protection is not the fallback writers (28 per 2 s in bc4); most likely write-watch
                 re-arming + uploads of CPU-written pages inside the wide bounds (not verified).
                 => BY-ADDRESS / NO-WAIT LINE CLOSED UNDER THE LANES. Do not re-propose: tracked bounds,
                 bit-clearing pass, forced pages, "the prize of the no-wait path". What would change the
                 picture: a renderer that is not saturated (then removing waits pays), i.e. less real
                 CPU work per operation - not fewer waits.
                 Recipe that avoided the load stall: -Switch C:\Dev\kyty_rtbuf_pause -Also rtbuf_on,
                 rtbufw_on, window_nowait_on AND kyty_rtbuf_pause (paused until gameplay).
                 WHAT IS LEFT (for the user to pick): (a) fewer round trips = the by-address/no-wait
                 stack under the lanes - needs its load stall (4 of 12 boots, cause unknown) and its
                 +19% GPU work solved first; (b) CPU per operation in gameplay = many small pieces
                 (split-pass cost ~11% of lane 0, draw preparation 9-14%); (c) draw preparation moved
                 to the resolve stage (structural).
                 !!! CORRECTION 12-26 ~20:30 (user: "Didn't we try that already?" - YES, my circle):
                 (c) IS ALREADY DONE AS FAR AS IT GOES - DO NOT OFFER "draw preparation ahead of the
                 renderer" AGAIN: 34ce9620 walk-only look-ahead (12-19, fps = noise); resolve thread
                 stages 2a/2b (12-23, walks ahead, +6-12%, in the default); stage 2c direct sections
                 (2cf14215, ~4% of the thread, fps not measurable; note there: rest = heap paths that
                 need renderer state, ~6% of the thread); islands E1 + T2 (draw lookup outside the
                 renderer lock, NO GAIN twice). Never moved: ExecutePreparedDraw's binding part
                 (9-14% of lane 0; needs buffer cache = renderer state, can only get cheaper, not move).
                 IDEAS: (1) a fast path for write faults whose window needs no copy (settle as
                 TryFastReadFault, then MarkRegionAsCpuModified + QueueBdaSync); (2) fast faults allowed
                 during a batch for windows outside it (WalkerBatchHolds / g_batch_windows instead of
                 the global block); (3) count the early-out reasons first.
               OPEN/USER'S CALL: whether to keep the by-address/no-wait stack (not needed for the gain,
                 measured twice); pushing the default-on commit.
             ASKED THE USER 12-24 ~14:30: next = (a) hunt the load stall (soak with the capture until one is
               caught) before any default-on, or (b) go on with the next fps lever (execution thread is the
               limit again with chainpar on). Default-on of chainpar is the user's call.
             => NEXT LEVERS (not started): (a) the execution thread again (thread split by guest queue is
               parked by the user; the remaining a194 waits + the larger downloads); (b) megabyte bounds ->
               tracked bounds (smaller downloads); (c) SubmitPeriodically closes runs every few dozen dispatches.
           NEXT AFTER B = COST: megabyte bounds marked whole make every later download huge. Plan: the bound
             as a TRACKED binding + the shader records the pages it wrote (RecordAddressWrite exists, not
             called) - yesterday's "tracked bound" attempt died of the missing fills, not of the design.
       - USER 12-24 ~03:10: "Pause again for now". Stopped the running wenv3 task; no emulator or build left,
         the six switch files it had set are removed, GPU clock 2850.
         TREE AT THE PAUSE: HEAD 0a261f9b + UNCOMMITTED = the experimental delta (bound and drop) + trace code
         (unmark trace, event ring, DiagStalePage, walk dump, drop flags at loss) + per-site bounds +
         KYTY_RTBUF_FORCE / NOCLAMP / NOBIND / NOTEX / SHADOW; saved as
         patches\gpu_owned_region_jobA_2026-12-24_WIP.diff. Installed exe = that tree (exe\wenv2.exe was the
         last complete build before the shadow edit; the shadow build may or may not have finished).
       - STATE 12-24 ~03:10: PAUSED. Nothing running, no switch files, GPU clock 2850. Tree = stage 1-3 UNCOMMITTED on
         7ab1a0cf (everything opt-in; no-wait = file kyty_window_nowait_on = KNOWN UNSOUND, never a default);
         saved as kyty_tools\patches\by_address_windows_stage1-3_2026-12-23_NOWAIT_UNSOUND.diff. Installed exe =
         that tree plus the distance diag and the kyty_rtbuf_pause switch (exe\rtpause1.exe; the saved patch was refreshed and holds all of it). Scripts: run_window8.ps1 (title + gameplay, all on), run_window_each.ps1.
       STEP 3 (READ-ONLY PART) COMMITTED e1c555d9 (local, 12-23 ~14:55), OPT-IN. Off/on pair of boots (rtbuf4,
       bench_log_rtab_off/on.txt, per operation, last 25 windows): OFF thread 10.60 us (cpu 7.79 + wait 2.81),
       0x0f28 868 waits / 2 s; ON 11.37 us (cpu 7.45 + wait 3.91), 0xa194 1109 waits = 575 ms / 2 s -> alone
       ~7% SLOWER (the wait on 0xa194 is larger). Both clean.
       STATE 12-23 ~15:00: HEAD e1c555d9; fork = fd42ec33; unpushed: 2cf14215, a1fa32d0, 5716111d, 44e9f4e9,
       e1c555d9. Installed exe = HEAD (exe\rtbuf4.exe). With the pipeline switches the DEFAULTS are now: fault
       nesting on, census not waited for; run-time buffers off. Asked the user: W1 or W2 (or leave the walker).
       IDEA FOR AN ALMOST-EXACT CENSUS (not built, measure first): wait only for the frame's FIRST split
       dispatch and record the other two from its census + their memory - valid if the three programs of a
       frame use the same functions (same call table, same pixels?): count bits of census k not in census
       k-1 of the same frame.
       NEXT IN THE PROGRAM: census (re-apply kyty_tools\patches\split_census_nowait_2026-12-22_no_gain.diff
       under the new conditions and judge it with the trace; its two costs then were "the wait moves" - now
       partly answered by step 1 - and ~0.15 ms CPU per extra recorded pass), then the walker chain (six
       readers, four kinds: count, counter value, two conditions, pointer; see GPU-SIDE DESCRIPTOR SIZING).
       THE OTHER BIG ONE, KNOWN SINCE 12-15: the material dispatch is split per function because the AMD
       driver cannot compile the unsplit shader (docs/table-calls-design.md: 14 functions linked = > 30 min
       unfinished; now 125-205 distinct targets). NVIDIA runs it unsplit (#1975: ~30 fps on the same CPU).
       Everything census / pass / table-parse / V#-index related (~15-25% of the execution thread incl. the
       census wait, ~115-130 ms/s of GPU time) exists only because of the split.
     RECORDING THREAD, title-only run 12-23 01:08 (bench_results140): clean, but 10.95 fps / waiting 435 ms/s
       at the title where earlier title boots gave 14.3-17.4 -> NEEDS a title run with the switch OFF from the
       same exe before default-on is considered (scene variant or a real title cost?).
     NEXT WHEN RESUMED (in this order):
       1. Recording thread: decide default-on after a longer soak incl. a heavy variant (43k/62k/85k rows)
          and a title run; make it work WITH the thread split (two recorders = two streams, or the split's
          second buffer stays direct) - today the switch is refused with kyty_threadsplit_on, so the two
          gains (+14% split in heavy scenes, +8% recording thread) cannot be combined yet; record RT
          builds and PSSR Upscale into the stream (AnyKyty's commandRecorder has both).
       2. Stage 3/2 of the pipeline: the RESOLVE thread. Read ref_gta render.h / renderDraw.cpp
          (ResolveDrawAhead, ResolveDispatchAhead, UseResolvedDraw, ReleaseResolvedDraw), graphicsRun.cpp
          (GuestGpu::ResolveThread, operations queue m_operations / m_resolved, GpuOperation with a
          register snapshot) and scout.cpp. It needs stage 1 first in some form: the command processor
          must EMIT OPERATIONS with a snapshot of the registers instead of executing draws inline (our
          CommandProcessor calls RenderExecutor directly from ProcessPm4). So the real order is:
          operations queue (decode stage) -> resolve ahead with a read log -> execution checks the log.
          Our pieces that already exist and map onto it: PrewalkSrt / DrawWalkPool (walk on workers, own
          scratch), specialization_reads (read log of a materialization), the split passes' prewalk.
       3. Their extras worth taking after that: flip handed back when the presentation copy is submitted,
          "read window" for game read faults, draw templates.
       - STILL RAW ON PURPOSE (must be handled in R2): commandScheduler.cpp BeginOpenBuffer (m_buffer.begin,
         DiagFrameBegin(m_graphics, Cmd().m_buffer)), line ~870 m_buffer.end(), Submit (DiagFrameEnd(Cmd().
         m_buffer), buffer handed to vkQueueSubmit), CommandBuffer::End (m_buffer.end()), the clock probe's
         own buffer; `.Direct()` users = Upscale (renderPssr.cpp: FSR/DLSS SDK calls), draw debug labels
         (renderDraw.cpp, only when IsDirect), presentation (swapchain.cpp RecordPresentCommands,
         openxrHeadset.cpp) - the presentation scheduler stays direct. Presenter::Frame::CopyFrom records
         into the RENDER buffer (it is one of the recorders seen in graphics buffers) and goes through the
         recorder already.
  *** USER 2026-12-22 ~20:30: "Note and park C for now and continue with reducing CPU and GPU time per frame"
     => THREAD SPLIT PARKED at 72a075a5 (all opt-in; the set that gains = start-up _on, _streams, _reserve +
     run-time _overlap, _pause, _pause_dl, _pause_walk; ~+14% in heavy scenes, -2% in a light one; NOT default).
     What is left of C = both threads inside the caches at once (per-cache locks), ceiling ~+11% more; the
     give-way deadlock is fixed, one device loss with both buffers open is unexplained (see THE HUNT below).
     CURRENT WORK: CPU and GPU time per frame (frame ~93 ms wall at 10.7 fps: GPU-thread CPU ~66 ms/frame,
     GPU busy ~53-57 ms/frame). Start from a fresh accounting, then the ruled-out log before any proposal.
     FRESH ACCOUNTING 2026-12-22 ~21:00 (boot prof2 = HEAD 72a075a5, UNSPLIT default config, 10.9 fps, cpu 66 /
     gpu 55.7 ms per frame; files kyty_tools/profile_draws_graphics.txt, profile_draws_drawauto.txt,
     profile_prof2_*.txt, ab_after50.ps1). Graphics queue = 100% (~700 ms/s wall):
       census wait 27% | DrawAuto 37% (NOT 85% as I first guessed: ~25.8k draws/s x ~10 us; inside it
       MaterializeResources 53%: PS lookup 39%, VS 16%; ExecutePreparedDraw 34%: PrepareGraphicsBindings 15,
       CommitBindings 5.7, PrepareBindings 4) | split-dispatch CPU work ~20% | direct dispatches on q0 15% |
       ProcessCommands 9% (PublishReadback 5.4% = memcpy of ~640 MB/s readback into guest memory).
       Self time: memcpy (_NLG_Return2) 9.8%, JIT walker 9.7%, MaterializeResources 6.2%, wait machinery
       (NtCreateEvent/NtClose/NtWaitForSingleObject, inside waits) 6.9%, NtProtectVirtualMemory 2.5%.
       (Sampler symbols are function-level and ICF-folded: "unordered_map<Inst*,vector>" / "vector<
       ComputeAccess>::_Emplace_reallocate" / "codecvt_null" entries are OTHER code - codecvt = amdvlk.)
     SPLIT-DISPATCH FIXED COSTS per 2 s (65 dispatches, 3 per frame, ALL THREE OF A FRAME USE THE SAME CALL
       TABLE; the table address alternates per frame): refresh: table read 10.3 ms + parse 18.7 + SHARED COPY
       31-33 (14 per dispatch x 36 us: site.table_entries = cache.entries per pass) + relink ~10; V# index:
       read 8.5 + build 27.2 (= the "dense heap 0.55 ms per dispatch" of pass 0); split pass materialize 17
       (in the 43k variant another 61 ms "dense list" path 4). ~95-130 ms per 2 s = ~7-9% of the graphics
       queue. Reusing the parse for dispatch 2 and 3 of a frame needs proof the table did not change
       (tracker: only "dirty since last upload"; a compare costs a pass over 5.76 MB) - NOT built.
     BUILT 21:10 (exe tbl1, testing): ShaderSource::Call::TableEntryList (shared_ptr<const vector>) for
       site.table_entries / Linked::table_entries / the refresh's TableCache - the shared copy becomes a
       pointer copy; parse loop skips runs of rows with the same target before the hash set.
     CENSUS WAIT = GPU TIME OF THE SPLIT PASSES (reasoned from the numbers, matches 12-19): the three split
       dispatches of a frame follow each other, so census k+1 waits for dispatch k's passes 1..N (~4.3 x
       ~1 ms) + its own pass 0. Unused passes cost < 20 us on the GPU, so the ~1 ms per pass is real
       shading work. Options not built: (a) exact but needs all 84-127 passes recorded per dispatch (CPU
       ~0.1-0.27 ms each today = far too much); (b) record a long-memory prediction and never wait = a
       material that newly appears is shaded one frame late (user decision; earlier estimate ~7%, now
       census wait is 27% of the unsplit graphics queue, handed over in split mode).
     COMMITTED bc92f346 (local, 21:15): the shared table entries. "source refresh: shared copy" 31-33 ms ->
       0.0 per 2 s; gameplay boot tbl1 clean, 10.85 fps / cpu 66.4 (noise level, as expected for ~2%).
     *** CENSUS WITHOUT WAITING - BUILT, MEASURED, RULED OUT (2026-12-22 ~21:40; option (b) above; NOT in the
       tree: kyty_tools/patches/split_census_nowait_2026-12-22_no_gain.diff, exe nowait1.exe, scripts
       ab_after51.ps1 + absplit_nowait.py, logs bench_log_nowait.txt (title) / bench_log_nowait_game.txt).
       Switch file kyty_splitnowait_on: passes of the functions used by one of the program's last 512
       censuses recorded at once, the census summary goes to a ring slot and is read (harvested) when its
       tick is done, only feeding the memory; warm-up 16 waited censuses per program.
       TITLE 4 rounds x 16 s: clean, picture correct, 14.50 off vs 14.48 on; 1 missed function in ~900
       censuses; +25% passes recorded. GAMEPLAY (62k variant) 4 rounds: 10.96 off vs 10.56 ON (-4%);
       0 errors; misses 2-6 censuses per 16 s (~0.2/s, 1 function each); passes recorded 6100-6900 per
       16 s vs 1640-2180 after a census (13 per dispatch instead of 4); "waiting on the GPU" only 244-270
       -> 201-225 ms/s although the census waits were 2500-3050 ms per 16 s (= ~170 ms/s).
       WHY: (1) the wait MOVES to the next sync point (walker / fault downloads), exactly as on 12-19 and
       12-20; the unsplit thread is saturated (working ~975 ms/s). (2) each extra pass costs ~0.1-0.2 ms
       of CPU, so 3x the passes eat what is saved. A shorter memory halves the passes but misses ~1/s.
       => DO NOT re-propose any "do not wait for the census" variant while a recorded pass costs ~0.15 ms
       and other sync points remain. What would change the picture: a split pass that costs ~0.02 ms to
       record (it shares 21 buffers + 16 images with its caller; today each pass looks up, materializes
       and binds everything again) - NOT measured in parts yet: focus profile of DispatchIndirectPass next.
     COMPUTE DISPATCH PATH PROFILED (boot prof3 = HEAD bc92f346, 11.25 fps; profile_prof3_*.txt; whole GPU
       thread = 100%): DispatchIndirectPass 13.6% + DispatchDirectPass 9.2% = ~23% for ~22k dispatches/s
       (~10 us each). Inside: GetComputeProgram ~10.5% - and nearly all of that is the KNOWN walker waits
       (flush causes: 0xcb9ae72e 23x 127 ms, 0x4aea 44x 37 ms per 2 s; "compute materialize 4.8 us" includes
       them, the CPU part is ~2.5 us); PrepareBda->SynchronizeBda 1.8% (real uploads of CPU-written pages
       for by-address readers); RebindBuffers/ObtainBuffer ~2.5%, StampWrites/DiagNoteGpuWrite ~1.5%,
       thread-count conversion 0.4%, barriers 0.5%. No single wasteful piece found.
     THE FRAME, STATED PLAINLY (unsplit, ~90 ms): CPU work ~66 ms (draws ~24 = 2300 x ~10 us; compute
       dispatches ~20 = ~2000 x ~10 us; split-dispatch extras ~3; commands + readback publish ~6; rest) +
       waits ~22 ms. Waits are only a quarter and they move when one is removed; CPU work per item is the
       term that counts, and every piece of an item is ~1 us. => no single big cut left in the safe class;
       what remains is (1) grinding 1-3% items (table reuse inside a frame ~3%, one read + one scan of the
       call table ~1.4%, readback publish off the thread ~3-5% unsized), (2) the parked structural ones:
       two-thread caches (+11% ceiling), GPU-side descriptor resolution (walker waits ~10% of the thread).
     *** OTHER REPOS RE-CHECKED 2026-12-22 ~22:20 (user: "check again upstream, forks and other projects incl.
       AnyPS5 and its forks and the vodka project"; scripts scratchpad forks_compare.sh / forks_all.txt):
       - UPSTREAM KytyPS5/KytyPS5: main still d3e32515 (pushed 12-04), one branch, 1736 forks; open PRs only
         per-title fixes (HTile, texture extents). Nothing for us.
       - vodka (skuza-oss/vodka): GONE - "Repository access blocked, reason dmca", 2026-12-22 18:17 (Take-Two).
         TheCruZ/KytyPS5-GTA also 404. PaN1C27/KytyPS5 (103 ahead, 12-19) now consists largely of "Adopt VODKA
         v0.8.1 ..." commits (RegionEpochs, CleanSpanCache, AVX2 diff writeback, Sync2 barrier coalescing,
         FramePacer, PGO, multi-wave wave64): vodka is GPL-3.0 -> DO NOT take code from those commits.
       - !!! THE BIG ONE: A FOUR-STAGE GPU PIPELINE EXISTS IN SAME-LICENSE FORKS and is what the fast forks
         run. Origin TheCruZ (repo gone), kept in simnJS/KytyPS5-GTA (fork of upstream, GPL-2.0, 237 ahead /
         214 behind, last push 11-18; src/graphics/guest_gpu/scout.cpp, graphicsRun.cpp 125 KB, "draw
         templates", "table state", "host copy thread"), developed further in simnJS/AnyPS5 branch AnyKyty
         (= AnyPS5 with a Kyty GPU core in core/kyty/, GPL-2.0, to 12-16; boykopovar opened "AnyKyty
         integration" discussion #32077 on 12-22 to merge it into AnyPS5 main) and Z0mbieee547/KytyPS5-zm-perf
         ("Yotei fork", v9 12-21, docs/ARCHITECTURE.md = good description). Also in fozter/KytyPS5-NHL27
         ("Thread_GpuResolve"), Erlou, KytyPlus lines.
         STAGES: command processor thread (PM4 -> registers, emits OPERATIONS with a register snapshot, in
         stream order) -> resolve thread (finds/translates programs and walks descriptors of the NEXT draws
         ahead, logging every guest read) -> execution thread (owner of the renderer: checks the logged bytes
         are unchanged, else redoes it; targets, pipelines, bindings, records) -> recording worker (vkCmd*
         copied into a ring, the driver calls + vkQueueSubmit on another thread). Single-producer queues,
         spin then sleep, each stage pinned to its own core of one L3.
         NUMBERS (AnyKyty doc, Subnautica, 7950X3D + 4080S): CPU per draw 3.6 us execute, 3.1 resolve, 2.5
         record, 1.6 command processor (native Kyty of that line: 7.2 / 6.3 / 4.0 / 3.4); ours: ~10 us per
         draw on ONE thread. Upstream issue #1975 (noted 12-15): Wolverine ~30 fps in game on 9800X3D + RTX
         5090 with a Senaxx build = that lineage, SAME CPU as ours.
         OTHER IDEAS THERE: flip handed back when the presentation copy is submitted (+2-5%); "read window" /
         replay-after-readback for game faults; bindless table with a feedback bitset (textures 1-3 frames
         late); eager readback only of 64 KiB windows the CPU keeps reading; GPU stage threads on the V-cache
         (n/a: 9800X3D has one CCD).
         WHAT IT MEANS FOR US: the stage split (decode / resolve ahead with read-log verification / execute /
         driver calls) is the proven way to get the per-draw CPU cost down and overlapped - a different cut
         than our split by guest queue (parked C). Our walk-only look-ahead (12-19/20) did not pay because
         the scan re-ran the decode; their design makes the decode a stage of its own, so nothing runs twice.
         Our tree is upstream d3e32515 + ~155 own commits in the same files, so it is a port of a design,
         not a cherry-pick. NOT STARTED - put to the user.
       - AnyPS5 main (boykopovar, GPL-2.0, 64k stars): very active; Wolverine items #6099 (DRS storage cache
         4.8x, open), #25529 image-table reuse (closed). Forks: AnyTogether/AnyPS5-ARM, BiladeiroSupremo/
         AnyPS5Wolverine (10-30, "native path": walk-free draws reuse a shape's compiled stages, "reuse
         covers ~98% of draws (verify-proven)" - idea worth reading if draws stay the cost).
       - sanchrt601-creator/KytyPS5 (19 ahead, 12-21/22, "SC:" commits): async compute + graphics pipeline
         builds, image pool/recycling, texture heap change lookup by serial, per-section timers.
         carbonimax/Kytsu (1878 ahead, daily): KYTY_GPU_CLOCK=host, buffer-cache small gains. gr33k (291):
         GPU memory pressure, suballocated small BDA buffers. PegasusVI v3.1.1 (GPL-3, D3D12): nothing new
         for us.
     *** GPU-SIDE DESCRIPTOR RESOLUTION, STEP 1 = ELEMENT COUNTS (user 12-22 ~21:50: "Start on resolving the
       shader-computed descriptors on the GPU"). BUILT, TITLE-TESTED, NO GAIN - NOT in the tree: patch
       kyty_tools/patches/srt_count_on_gpu_v1_2026-12-22_wait_moves.diff (incl. the DiagBindingsNear diags),
       exes cnt1/cnt2, scripts ab_after52.ps1 + absplit_counts.py, logs bench_log_counts*.txt, rdr1.
       READERS THAT WAIT NOW (gameplay, per 2 s, ~115 ms; each once or twice per frame, all on q1):
         0xcb9ae72e flat+desc4 67 ms: ONE RW buffer at 0x118c5f0100, stride 16, NumRecords = dword loaded from
           the counter block 0x11871ed400 (+0x160, written by 0xf54c7f21, 0x29b6e33e, 0xfbec3f4e); "flat 1
           words"; the earlier writer 0xa1a595bc binds the same base with its capacity (0x1800 at load).
         0x4aeaa757 cond 24 ms (never differs), 0x087a0e81 cond 12 ms (0x41 -> 0x51, differs): field +0x1c of
           64-byte records in 0x119765b900+0xbe0000, written by 0xe51abbc7 / 0xc1f921d6.
         0xf733f4dd flat+desc4 6.5 ms: pointer dword at 0x118723e580, written by "other fill" (0xf54c binds
           0x118723e520+0xe0 written); 0xd18adac4 3 ms: 0x118c5f0030 (0x43da's block); 0x0f28200e 1.4 ms.
       MECHANISM v1: ClassifyLoads marks loads that are a plain buffer descriptor's dword 2 unchanged and no
         other descriptor / condition / pointer use (LoadSite::count_sources); slow load of pending bytes ->
         SrtWalkerDeferCount: flats to gpu_fills, (source, address) to gpu_counts, the walk goes on with
         max(stale, 1); MaterializeResources -> snapshot.buffer_count_address; FindBuffers binds
         BufferCache::GpuWrittenExtent(base) = largest written binding that began at that address within 4096
         ticks (m_write_extents, noted in ObtainBuffer(is_written)), else the pending GPU-written run, else
         reads the count (waits). Shader data size dword = the bound range = bounds check is wider than the
         guest's (not exact). First version used only the pending GPU-written run: "bound 0, waited 232" -
         the writer's bytes are already read back when the reader binds, so the run is empty.
       RESULT (title, heavy variant, 4 rounds x 16 s): clean, picture correct; 0xcb9ae's wait gone (430 ->
         0 ms per 16 s) BUT walker waits 930 -> 1050 ms per 16 s: 0xf733 124 -> 480 ms (the wait moved to the
         next reader) and a NEW waiting reader 0x1f594653 (177 ms); 4080-4260 counts deferred per 16 s (not
         264: many other count sites qualify, 0x0f28 etc.), bound 2.4-2.5 GB per 16 s (~600 KB each) = wider
         written bindings mark more bytes GPU-written; fps 17.42 off vs 17.24 on. Gameplay not run.
       => as the 12-20 known-fill step and tonight's census test: one reader off the CPU = the wait moves.
         The whole chain needs FOUR different mechanisms (count, pointer-from-fill, two conditions, counter
         value) and then the census / fault downloads take the wait. Expected payoff small; the frame is 75%
         CPU work (see THE FRAME above). Put to the user together with the staged-pipeline find.
     DO NOT re-derive: 0xfb3c (86 ms/s GPU, lone wave), replay by level (dangerous), readback restriction
       (3b slower), render-pass restarts (no change), frame-repeat memo (dead) - all in the log below.
  *** USER 2026-12-21 ~08:40: "yes, continue with the split" => THREAD SPLIT BY GUEST QUEUE WAS THE WORK UNTIL 12-22.
     STAGE 1 DONE + COMMITTED (63d95446, 2026-12-21 ~10:45): start-up switch file C:/Dev/kyty_threadsplit_on; second
     thread (GuestGpu::ComputeThreadRun, role 1) takes the compute queues, role 0 keeps graphics queue + flips +
     suspend points + commands; STRICT TURNS through GuestGpu::TurnLock (fair ticket lock, spin then wait), one
     Process() slice or one batch of commands per turn (TurnScope). No parallelism yet, none expected.
     Diag "[diag] thread split 2s": gameplay graphics holds 644-756 ms/s, compute 221-238 ms/s.
     Tools: kyty_tools/ab_split.ps1 (on boot, then off boot), split_on_once.ps1. Results: title clean; gameplay
     clean twice; SAME SCENE VARIANT (43k rows): 11.30 fps on vs 11.21 off = neutral.
     BUGS FOUND ON THE WAY (both mine, both fixed before the commit):
       (1) ProcessCommands raced (count read, other thread popped) -> EXIT at "m_commands.empty()".
       (2) GUEST STALL while loading into gameplay (game stops submitting, main thread spins, no error):
           role 0 popped a command and THEN waited for its turn while the compute thread ran later commands
           between its packets -> commands out of order -> two label writes to one address swap -> game
           waits forever. Fix: take the turn first, then pop (ProcessCommands under the turn). LESSON for
           every later stage: commands sent to the GPU thread (label writes, interrupts, publishes) MUST
           run in FIFO order whatever thread runs them.
     *** GAMEPLAY SCENE VARIANTS (found 12-21, matters for EVERY cross-boot A/B): the save loads into one of
     several variants per boot, visible as "[diag] call table at ...: N used": ~14k, ~42k, ~62k or ~85k rows
     used (+ distinct targets 140-205). fps depends on it: 85k -> 8.5-10.5 fps, 42k/62k -> 10.5-11.5. A first
     split-on run "lost 24%" (8.5 vs 11.2) ONLY because it landed in 85k. ALWAYS compare boots of the same
     variant (python snippet: average of "(\d+) used" over the last 15% of the log); same-session switches
     are not affected.
     STAGE 2 PLAN (mine; inventory by an Explore agent 12-21, to be verified as each item is changed):
       WHY: a big lock gives nothing (replay +3.5%, strict turns measured neutral). The +27% of the replay
       needs both threads to WORK at once: two recorders + per-thread dispatch state + shared caches under
       their own short locks. No shortcut found (checked: recorder-only thread = driver's own work is 7.5%;
       graphics releasing the lock only in GPU waits = the old +3.5%; lock handed over inside
       MaterializeResources = granularity mismatch, compute's units are 60-100 us).
       2a. Turns change hands BETWEEN PACKETS (not submissions). Needs per thread: the command buffer's
           register binding (CommandBuffer::Bind is per submission, GetShaders()/GetRegisters() read it) and
           g_diag_current_queue (global, FUNCTIONAL: lane choice, m_stream_tick, OverlapLaneNow,
           NoteCacheModification, Image::Transit storagepass). Everything else found is per-packet scratch or
           belongs to the shared command buffer. This exercises interleaving on ONE stream.
       2b. Two recorders: a stream per thread (CommandScheduler state: m_command, pool, DynamicState,
           host-read flag, batch state g_batch, overlap g_cb/g_ov), ticks RESERVED at first use per stream
           (today CurrentTick() = "the tick the one open buffer will get"; with two open buffers resources
           stamped with it would be freed early = GPU use-after-free risk), cross-stream order by flushing
           the other stream first (allowed while turns are at packet boundaries).
       2c. Per-thread executor state: RenderExecutor scratch (m_split_*, m_targets, m_bound_images,
           m_descriptor_*, m_compute_bindings), PipelineCache split state (m_split_pass/targets/hash/
           prewalk, m_lookup_key, Program::resources/specialization rewritten per lookup - both queues run the
           same compute shaders), TextureCache bind epoch, ImageHeap m_active, BufferCache m_unstamped_*,
           single GPU slots (m_fp_summary, m_split_fingerprints, LDS utility buffer at offset 0).
       3.  Shrink the lock: BufferCache, PipelineCache, TextureCache under their own locks; the run-time
           switch statics (static checked/on pairs) become atomics.
       Gain arrives only in stage 3; stages 2a-2c are structure and must each be fps-neutral and clean.
     STAGE 2a DONE + COMMITTED (62efaaa5, 12-21 ~11:00): run-time file C:/Dev/kyty_threadsplit_packets (with the
       start-up switch); GuestGpu::YieldTurn at the top of the ProcessPm4 loop, slice KYTY_SPLIT_SLICE_US=200;
       CommandBuffer::m_bound[g_gpu_thread_role] (role thread_local, 1 on the compute thread);
       g_diag_current_queue thread_local. Test script ab_after38.ps1 (same-session off/on rounds).
       Title: clean, picture correct, 14.4 fps both. Gameplay (62k variant): clean, picture correct, BUT
       9.25/9.44/9.75 fps on vs 11.55/11.61/9.99 off. Why: ~2000 hand-overs/s on ONE command buffer ->
       compute queue's sync downloads "writer submitted" 450 vs 100 per 2 s (+100 ms/s of waits on the compute
       side), compute holds the renderer 400 vs 230 ms/s (part of it is lock spin). NOT TUNED: 2a is only the
       proof that packets of the two queues can interleave; a recorder per thread removes this friction.
     STAGE 2b-i DONE + COMMITTED (53ee32e2, 12-21 ~11:20): start-up file C:/Dev/kyty_threadsplit_streams (with the
       split): CommandScheduler::m_command1 + m_stream_pool for the compute thread, all uses via Cmd() (by
       g_gpu_thread_role), HostRead() per recorder, CommandPool::Stamp(tick) at submit (a pool slot was stamped
       with the tick current at Commit = wrong once a buffer stays open across the other's submits: the slot
       would be handed out again while pending -> GPU hang class; KEEP this when changing ticks).
       FlushOtherStream() at every taking of the renderer (TurnScope, YieldTurn), run "as the other thread"
       by flipping g_gpu_thread_role -> at most one buffer holds work, GPU order = recording order, ticks
       still given at submit. Title + gameplay clean, picture correct; strict turns 10.7-11.6 fps (62k).
       What 2b-i does NOT do: both buffers open with work at once (= 2b-ii below).
     STAGE 2b-ii DESIGN (next; nothing built): both command buffers hold work at once.
       *** REFINED 12-21 ~11:40 after surveying the ~50 CurrentTick() call sites (26 in bufferCache.cpp): the
       code compares ticks as TIME ("newest >= CurrentTick() = in my open buffer", "min(newest, CurrentTick())",
       "newest < CurrentTick() = submitted", Wait(CurrentTick()) = flush + wait). So TICK ORDER MUST STAY =
       SUBMIT ORDER = GPU ORDER, also with two open buffers. Rules that keep it so:
         R1 a stream RESERVES its tick at first use (lazy, in CommandScheduler::CurrentTick() / first
            recorder) and submits with it; an unused reserved tick is RETIRED (lane pending list) when the
            guest submission ends without recording (FlushIfRecorded skip) - else it blocks "done".
         R2 before a stream submits tick T, any other open stream with an OLDER reserved tick is submitted
            (or retired) first. => submit order = reservation order.
         R3 Wait(tick): the other stream's reserved tick <= tick is submitted/retired first (else hang).
         R4 CONFLICT (my access depends on work in the other stream's OPEN buffer): submit mine if older,
            submit the other, then I reserve anew -> my tick is newer than every existing mark, and all
            existing tick logic holds. A conflict flushes BOTH.
         R5 safety net: a mark newer than my reserved tick that is the other's open tick = a missed conflict
            -> handle as R4 and count it in a diag line (must read 0 before trusting the rules).
         R6 deferred/priority operation queues are FIFO by queueing order; make them ordered by tick (else one
            queue's labels wait for the other's later submit).
       Lanes: MasterSemaphore two lanes on the ONE host queue (EnableSecondLane at start, BeginSubmit(lane) at
       reservation, no cross-lane semaphore waits needed: one VkQueue runs in submit order).
       Conflict rules = model-2 overlap notes, asked at ACCESS time against the other lane's open tick.
       Costs to watch: R2 makes each compute submit flush an older open graphics buffer (~350-700/s).
       2b-ii-a DONE + COMMITTED (84f54aa8, 12-21 ~12:45; title + gameplay clean, picture correct, strict turns
       11.0-11.6 fps in the 43k variant, packets 8.7-10.1; per 2 s with packets: ~3700 submissions of the other
       recorder, ~110 signal-only, 2-4 older-first): start-up file C:/Dev/kyty_threadsplit_reserve (with
       _on and _streams). CommandScheduler::CurrentTick() reserves per recorder (MasterSemaphore::BeginSubmit(lane),
       two lanes on the one queue), Submit uses the reserved tick (OlderOtherFirst = R2), Wait = R3,
       SignalReserved = a submission WITHOUT a command buffer that signals a reserved tick nothing was
       recorded with (not "retire": a waiter on the lane semaphore would never wake), SettleRecorder at the
       end of every TurnScope, TakeRendererReserved at every taking of the renderer (own older unrecorded
       tick given up, so "the other's open tick is always before mine" while I work), operation queues are
       deques kept in tick order, an EARLY label waits for min(reserved) - 1. FIRST POLICY for order: a
       recorder's first use (OnFirstUse) submits what the other recorded => still at most one buffer with
       work; this version only proves the tick machinery. Diag "[diag] reserved ticks 2s".
       KNOWN LIMITS: a mid-packet re-reservation leaves resources stamped with the old tick (same class as
       today's mid-packet Wait(CurrentTick())); a non-GPU thread submitting on the main scheduler while
       lane 0 holds a reserved tick EXITs on purpose.
       2b-ii-b step 1 DONE + COMMITTED (9e4b6d17, 12-21 ~13:15; title + gameplay clean, picture correct): the per-open-buffer
       bookkeeping is per RECORDER: thread_local g_gpu_recorder (= role once the compute thread has its own
       buffer; AsOther flips both), g_cb_by[2]/CbNow(), g_ov_by[2]/OvNow(), g_batch_by[2]/BatchNow(),
       RecorderBatchCloseDue(), RecorderPlainWatch(). Without the recorders: index 0 for everyone.
       2b-ii-b DONE + COMMITTED (b0770a44, 12-21 ~14:30): ORDER BY CONFLICT. Run-time file
       C:/Dev/kyty_threadsplit_overlap (needs _on, _streams, _reserve at start-up; test script ab_after39.ps1
       = packets on + overlap off/on rounds; diag "[diag] recorder overlap 2s"). How the open problem below was
       solved: a conflict submits ONLY the other's buffer; if my tick is the older one my buffer takes a
       newer tick too (CommandScheduler::Bump; m_first = oldest tick the open buffer holds, m_reserved =
       newest; Submit signals the newest, which finishes them all; Wait/R3 and the early-label tick go by
       m_first). No flush of my own half-recorded buffer anywhere. Hooks: OverlapDepend (noted tick of the
       other lane >= its buffer's m_first -> RecorderConflict), OverlapNoteShared, CommandBufferHook
       (undeclared recorder), RecorderScopeBegin in CommandBufferPlainScope/ComputeBatchScope (other buffer
       not plain / shared / immediate label). Notes off inside a submission (t_recorder_submitting).
       BUGS ON THE WAY: (1) ~8 s freeze: R2 compared OLDEST ticks, so a label at my newest tick waited for
       the other's open buffer whose thread waited for the turn -> R2 goes by my NEWEST tick, and
       WaitPriorityOperations submits open buffers up to its tick first. (2) process died silently =
       STACK OVERFLOW: after a bump the tick ranges interleave, each buffer is "older" for the other ->
       OlderOtherFirst must not recurse (m_no_older_first while it submits the other).
       RESULT gameplay (43k variant, packets on, same session): clean, picture correct. Per SECOND: ~28,000
       declared recorders begin while the other buffer holds work, ~116,000 while it holds none; ~1,260
       CONFLICTS: ranges ~480, split/linked dispatch (shared) ~430, GDS ~110, tiler scratch ~90,
       write-tracking scan ~70, rest ~70. Buffers/frame 285-296 (first-use order 320-337, strict turns
       ~145). fps 8.9-9.6 vs 9.4-9.8 = no change (still one lock; this stage is about order, not speed).
       READING (mine): in the parallel stage each conflict = a forced submit of the other's buffer = a
       handshake with the other thread. ~1,260/s x ~80 us = ~100 ms/s over both threads: affordable but
       not free. Reducible: split/linked "shared" (per-recorder fingerprint buffer + summary), tiler
       scratch per recorder -> maybe ~700/s. Ranges/GDS/scan are real.
     *** STAGE 3b DONE + COMMITTED (24d5f49b, 12-21 ~15:30): FIRST REAL PARALLEL WORK. Run-time file
       C:/Dev/kyty_threadsplit_pause (with _overlap; start-up _on, _streams, _reserve). The thread waiting for
       a split dispatch's CENSUS gives the renderer (turn lock) and the context mutex to the other thread:
       CommandScheduler::WaitPaused(tick, mutex) in RenderExecutor::SplitCensusRead; hooks SetRendererPause
       / GuestGpu::PauseRelease/PauseAcquire; RendererPaused() stops fast-request service and the wait diags
       on a thread that handed over. Needed first (3a): RenderExecutor PER RECORDER
       (RenderContext::m_render_executor1), PipelineCache::PerRecorder (lookup_key, split_pass,
       split_prewalk, prewalk_jobs, split_targets, split_hash, split_generation with recorder 1 counting
       from 2^62 because shared Program objects keep prewalks under it).
       NOTE the context mutex: DispatchDirect/Indirect hold RenderContext::m_mutex for the whole dispatch -
       a hand-over without releasing it deadlocks (other thread takes the turn, blocks on the mutex).
       RESULT gameplay 62k variant, STRICT turns, 5 same-session rounds (ab_after41.ps1): off 10.99 10.69
       10.30 9.50 10.81 (mean 10.46), on 11.00 10.36 11.12 10.56 11.93 (mean 10.99) = ~+5%; renderer handed
       over 100-156 ms/s. With packet turns: lost in noise. Title: +3-5% in 2 of 3 rounds.
       WHERE THE REST IS (strict + pause, ms/s): graphics holds the renderer ~600, is BLOCKED by compute
       ~240, paused in census ~130; compute holds ~250. Next islands, biggest first:
         (1) the synchronous downloads (BufferCache::DownloadBufferMemory: walker flushes, game faults):
             ~75-100 ms/s on graphics, ~60 on compute; mid-operation, so the cache must tolerate the other
             thread during the wait (the buffer being downloaded may be merged/deleted, the range written
             again on the GPU before the publish) - audit before pausing there.
         (2) vkQueueSubmit outside the lock (~1000/s x 30-60 us).
         (3) materialization (graphics ~170 ms/s in 3-7 us pieces): useless as islands unless the compute
             side takes the lock in equally small pieces = the per-cache locks endgame.
       Waits-only endgame estimate: blocked 240 -> ~140 ms/s = ~+11% in all.
       SYNC DOWNLOAD HAND-OVER - READ 12-21 ~15:50, NOT BUILT (BufferCache::DownloadBufferMemory<0>, lines
       ~1302-1700): NOT a clean point like the census. State kept across its waits: the Buffer& (a merge by
       the other thread deletes it), the window's write-track words copied to local_bits after the wait
       and written back with updateBuffer ("no shader sets these bits now" - false once the other thread
       records), m_gpu_modified_ranges/m_tracked_ranges already subtracted BEFORE the data is published
       (the window reads as clean with stale guest memory), ONE download guard slot
       (m_download_guard_begin/end, saved and restored by a nested download) that fast faults obey.
       What it would take: a guard window PER THREAD covering the 128 KiB-aligned window, obeyed by every
       cache entry that takes an address (ObtainBuffer, ReadMemory/faults, InvalidateMemory, uploads,
       merges, CopyBuffer/FillBuffer, RecordReadback, and the texture cache's reads of guest memory), and
       the blocked thread has to hand the renderer back at that entry - safe only at entries where a flush
       of its own buffer is tolerated (ObtainBuffer yes; StampWrites, quick lookups between bind and
       dispatch NO). A whole-cache lock held across the wait deadlocks for the same reason. Missing one
       entry = stale data that a 60 s test will not show. Expected +3-6%.
       VERDICT (mine): delicate for its size; decide with the user after the soak test of the +5% set.
       SOAK 12-21 ~16:10 (ab_after42.ps1, boot split3b_soak): 8 min gameplay, strict turns + _overlap +
       _pause: 0 errors, 0 stuck, 10.5-11.5 fps per minute (62k variant), picture correct in 4 screenshots,
       renderer handed over ~153 ms/s. ONE 9 s hitch = a driver pipeline compile ("cs #555 ...
       driver=8930 ms", a new specialization of material program 0x1a04c58a9fbc2052), NOT the split - such
       compiles also happen without it. (So the "~8 s freeze" seen in the first conflict-ordering title run
       may have been one of these too; the R2 weakness fixed then was real either way.)
       THE SET THAT GAINS (~+5%): start-up files kyty_threadsplit_on, _streams, _reserve; run-time files
       kyty_threadsplit_overlap, _pause; NOT _packets (packet turns cost ~15%).
       USER 12-21 ~16:20: "do B and then C" => ORDER: B (hand-over in sync downloads), then C (per-cache
       locks / both threads working all the time).
     *** STAGE 3c = B, PART 1 DONE + COMMITTED (86e783c6, 2026-12-22 ~12:50): run-time file
       C:/Dev/kyty_threadsplit_pause_dl (needs _pause, _overlap). ONLY downloads serving ANOTHER thread's
       fault (ReadMemory's `full` with remote == true -> thread_local t_fault_command): they run between
       packets. Mechanism in bufferCache.cpp: g_download_windows[role] (waiting download; the other thread
       WAITS for the publish holding the renderer: WaitOtherDownload in ReadMemory, DownloadBufferMemory,
       HasGpuDirtyBytes, HasOnlyGpuDirtyBytes; fast faults refuse), publish() runs on the waiting thread
       WITHOUT the renderer (MasterSemaphore::Wait + WaitPriorityOperationsRaw + publish), then
       g_download_settle[role] (published, tracker not yet settled: whoever meets it first calls
       SettleDownloaded = unmark the pages between GPU writes recorded since), scheduler
       SubmitForHandOver(tick). Test script ab_after43.ps1.
       TWO BUGS FOUND BY THE TRACKER'S CHECK "CPU dirty state conflicts with GPU dirty state"
       (regionManager.h:106) - the kind C will meet again: (1) the other thread GPU-writes the faulting
       pages during the hand-over -> the write fault is handled AGAIN without hand-over (t_no_handover);
       (2) the other thread serves a second write fault in the window while its pages are still
       tracker-GPU-dirty -> settle by whoever comes first.
       RESULT: title +5% in 5 of 5 rounds (17.37 -> 18.19); gameplay 62k strict turns 5 rounds 10.75 ->
       10.88 (noise), ~75 downloads/s = ~90 ms/s handed over. So: mechanism proven, gameplay gain ~+1%.
     *** C1 + B PART 2 DONE + COMMITTED (d900a0f1, 12-22 ~13:20): run-time file C:/Dev/kyty_threadsplit_pause_walk
       (needs _pause_dl, _pause, _overlap). A thread hands over IN THE MIDDLE of a draw/dispatch, at a walker
       download (ReadMemory with SrtWalkerFaultClass() != null on the GPU thread -> t_walker_download). Made
       per recorder for it: Program objects (ProgramKey::recorder; m_program_cache.reserve(1<<17) so the
       other thread's inserts cannot rehash under a lookup's iterator; pipelineSerialization.cpp enters a
       stored COMPUTE program for both recorders, sharing the SPIR-V module - the store key does not hold
       the recorder), ImageHeap (m_active_by[rec], m_current[rec] draw numbers from one counter), the
       context mutex (ContextLock counts per thread; ReleaseContextLocks/RestoreContextLocks; WaitPaused
       has no mutex parameter any more). Fixed a bug of 24d5f49b: RunPrewalks' pool threads used Rec().
       RESULT, strict turns, 5 same-session rounds each (ab_after44.ps1): title 10.28 -> 11.03 (+7%, 5/5);
       gameplay 85k variant 9.31 -> 10.02 (+8%, 4/5); clean, picture correct. Per second in gameplay: ~40
       walker + ~75 fault downloads handed over, renderer handed over ~170 ms/s in all (census included).
       THE SET THAT GAINS NOW: start-up _on, _streams, _reserve; run-time _overlap, _pause, _pause_dl,
       _pause_walk (NOT _packets). Sum of the same-session steps in gameplay: census ~+5%, fault downloads
       ~+1%, walker downloads ~+8% => ~+14% over the unsplit emulator (not yet measured in one A/B).
     *** GPU HANG + DEVICE LOSS IN AN EXPERIMENT (2026-12-22 ~14:30, HEAD after it 66bb8332) - READ BEFORE ANY
       FURTHER STEP OF C. Experiment "give way" (file kyty_threadsplit_prio, REMOVED from the tree; diff
       kyty_tools/patches/threadsplit_prio_experiment_2026-12-22_GPU_HANG_AND_DEVICE_LOSS.diff, binary
       exe/hunt_prio_DEVICE_LOSS_do_not_use_prio.exe, log bench_log_prio_devicelost.txt): the compute thread
       handed the renderer to the graphics thread between ANY two of its packets when that one waited. It
       worked as scheduling (graphics blocked 364 -> 173-201 ms/s, fps level to slightly up) BUT:
       run 1 (43k variant): emulator "hung" ~8 s after the switch - host ticks "651577 submitted, 651576
       done" for 30 s = THE GPU stopped, not a CPU deadlock. Run hunt_1 (43k, 5th on-round): frame rate 3 fps,
       "longest 182.7 ms" command buffer, compute walker 4 s in 2 s, then "vkQueueSubmit failed:
       ErrorDeviceLost" ("device fault (0): Device lost detected; 0 addresses"). 15 min of the same in light
       variants (15k, 22k rows) were clean. Signature = the old garbage-count dispatch hangs (see "HANG
       CAUGHT" / side copy history): something executed with stale or unordered inputs.
       WHY THERE AND NOT IN THE COMMITTED SET (reasoned, not proven): in strict turns each thread's buffer is
       submitted when it leaves the renderer (end of slice, SettleRecorder, SubmitForHandOver), so the two
       buffers never both hold work; with give-way (and with kyty_threadsplit_packets) they do most of the
       time, and then the conflict rules alone decide the GPU order - and they have holes or a wrong
       assumption somewhere. NOT FOUND. One hole closed on suspicion: BufferCache::CopyGpuDwords recorded
       its reads without a note (now OverlapNoteCopy read).
       => kyty_threadsplit_packets AND any future fine interleaving are HAZARDOUS until the ordering is
       proven (a GPU hang can freeze the PC). Do not run them without telling the user first. The
       committed set (strict turns + _overlap + _pause + _pause_dl + _pause_walk) ran 10 + 8 min of soak
       and ~40 min of A/B rounds without a GPU fault.
       ALSO MEASURED there (diag "GPU waits holding the renderer"): with all hand-overs on, waits left
       under the lock = 0-2 ms/s graphics, 5-6 compute. So B is complete; the remaining ~200 ms/s that
       block the graphics thread are the compute thread's CPU work in the caches. Every way to get at
       that (give-way scheduling, parallel cache work) needs both buffers open = the hazard above.
       SCENE DEPENDENCE of the walker hand-over: heavy title scene +7%, gameplay 85k +8%, but a LIGHT
       title scene (15.5 fps) -2% in 5 of 5 rounds (15.57 -> 15.27): each handed-over download submits
       the thread's buffer first (buffers/frame up ~10%).
       New diag: "[stall]" lines in the GPU heartbeat when no tick was given for 10 s (what each thread
       waits for, turn lock, open ticks, operation queues, download windows); kyty_tools/hunt_stall.ps1.
     *** THE HUNT (2026-12-22 15:00-17:10, user said "Yes, go on with C" = hunt approved). Tree at the time:
       66bb8332 + UNCOMMITTED: give-way code restored (for the hunt only, never commit as usable), early-label
       rule fix (QueueOperation early path: tick = max(min(open firsts)-1, m_last_submitted[me]); counter
       "early labels held back" in "[diag] recorder overlap 2s"), reason tag "the walker's dwords copied on
       the GPU" for CopyGpuDwords conflicts (OverlapNoteCopyAs). Exes hunt2.exe / hunt3.exe (tag added).
       Scripts: hunt_stall.ps1 -Boots n -Tag x -NoBuild -After <script> (env vars set by the caller);
       ab_after46.ps1 = toggling A/B, ab_after48.ps1 = give-way on continuously 6 min.
       RESULTS: 9 gameplay boots with KYTY_DIAG_DISPATCH_GUARD, KYTY_DIAG_THREADS_GUARD, KYTY_BREADCRUMBS
       (3 toggling + 6 continuous; variants 15k, 22k, 43k x3, 61k x2, 63k, 97k) = NO stall, NO error, 0
       absurd/stale lines, "early labels held back" 0 in every line. => my early-label diagnosis is NOT the
       cause (the fix is right in principle, zero effect; keep it). The fault did not reproduce guarded.
       GIVE-WAY IS NOT A GAIN: graphics blocked 370 -> 170 ms/s but then idles ~320 ms/s on guest waits for
       compute-queue results; fps 11.4 -> 10.4 in 2 of 3 boots. Scheduling only moves the bottleneck.
       WHAT THE TWO FAULT LOGS SHOW (bench_log_prio_devicelost.txt): a REAL GPU hang on one buffer the
       COMPUTE thread submitted for a walker download, writer in its current buffer = CS 0xf54c7f21511e8e59
       ("flush causes: walker:flat+desc4|current|0xf54c7f21511e8e59 5x 3828ms" - normally ~3 ms each), a
       182.7 ms buffer just before (normal max 57), host ticks stuck at N submitted / N-1 done, then device
       lost ~4 s later. Same class as the old garbage-input hangs.
       RULED OUT BY THE LOGS: a wrong order BETWEEN the two buffers. In every give-way log (the faulting ones
       too) "tick bumps" = 0 and the older buffer always goes first, i.e. the GPU order = the recording
       order (compute's buffer is always recorded entirely before the graphics turn that finds it open).
       So "the conflict rules have a hole" does NOT explain it; what is new with give-way is only that the
       compute queue is interrupted between any two packets (and its buffer is submitted by the other
       thread). Batch close / host-read barrier / register binding are per recorder and close in Submit
       (read, looks right). Guards print when they fire, so they did not hide anything; open question was
       whether the breadcrumb markers mask it (GPU-side timing) -> hunt3 run with breadcrumbs OFF:
       hunt3, guards on, breadcrumbs OFF, 4 boots x 6 min give-way (bench_results125.txt; variants 22k, 75k,
       15k, 74k - NONE at 43k): clean; "conflicts from the walker's GPU dword copy" = 0 in all (the note
       added in 66bb8332 never raised a conflict itself).
       FACT (diffed): the fault-time tree (hunt.exe == exe/hunt_prio_DEVICE_LOSS_do_not_use_prio.exe) is
       66bb8332 + give-way MINUS the CopyGpuDwords note; nothing else differs from hunt2/hunt3 besides the
       label fix (0 effect) and the reason tag. Both faults were in the 43k variant; the variant is known
       when gameplay starts (last "N used" rows 41-43k BEFORE the switches go on; other variants 15k, 22k,
       62k, 70-96k), so a script can gate on it: ab_after49.ps1 (38k..48k rows, else skips the boot at once;
       hunt_stall.ps1 -StopFile hunt_enough.txt stops after two runs in the variant).
       NEXT TEST STARTED 18:15: the OLD faulting exe (-Tag hunt) with guards + breadcrumbs, 43k only, up to
       8 boots (bench_results126.txt). Fault -> the breadcrumb report names the hung dispatch and the note
       is what cured it; clean -> breadcrumbs mask it or it was chance; then hunt3 without breadcrumbs in
       43k decides.
     *** FOUND 18:45 (old exe, guards + breadcrumbs, 2nd 43k run, after 243 s; log kept as
       kyty_tools/bench_log_prio_deadlock_2026-12-22.txt): NOT a GPU hang - A CPU DEADLOCK in the priority
       operations queue. Stall report: "graphics thread: running [= holding the renderer]; compute thread:
       waiting for the renderer; recorder 1: open ticks 1011917..1011917, buffer open with work; done
       1011916; priority operations: 57 queued (front tick 1011916), running tick 1011917".
       MECHANISM: the compute thread queued an at-tick operation with its OPEN buffer's tick (1011917) and
       handed over between packets (give-way; kyty_threadsplit_packets has the same exposure). The single
       runner thread (PriorityOperationsThread) popped it and blocked in m_master.Wait(1011917). The
       graphics queue's early labels then got tick = oldest open tick - 1 = 1011916 (done on the GPU) and
       were queued IN FRONT, but the runner was already stuck behind the open tick -> the graphics thread
       waited for its operations (WaitPriorityOperations(1011916): no open buffer that old, so it submits
       nothing) while holding the renderer; only the compute thread could submit 1011917 and it waited for
       the renderer. In strict turns impossible: a thread leaving the renderer submits/signals its tick.
       LESSON: "host ticks: N submitted, N-1 done" in the heartbeat means N RESERVED - an open buffer's tick
       counts as submitted. I misread exactly this as "the GPU stopped" for incident 1. Incident 2 (device
       loss) started with the same signature (N / N-1, q0 blocked) but did end in a real
       "ErrorDeviceLost"; whether that is the same cause is NOT known.
       The 13 clean boots with hunt2/hunt3 were chance + variant (rate roughly one per 5-10 min, 43k only);
       the CopyGpuDwords note and the label fix have nothing to do with it.
       FIX (uncommitted at the time of writing, exe hunt4.exe): with reserved ticks the runner leaves the
       front operation QUEUED until its tick is done and waits for it with MasterSemaphore::WaitFor(tick,
       500 us) (new), then looks at the front again; m_priority_active_tick is only set while an
       operation runs. Counter in "[diag] recorder overlap 2s": "N older operations overtook one waiting
       for an unfinished tick". Stall report: new state "holding the renderer, waiting for operations"
       (SplitMark 6 in WaitPriorityOperationsRaw). Without reserved ticks the runner is unchanged.
       RESULT hunt4 (bench_results127.txt): 5 boots, two 43k runs x 6 min give-way = clean; "operations that
       overtook a waiting one" 601 and 646 per run (0 in strict turns = the case only exists with a buffer
       left open across a hand-over). Not a statistical proof (old rate ~3 stalls in ~25 min of 43k, 12 min
       clean has p ~ 0.2), but the mechanism was captured exactly and is removed.
       THEN (19:47): give-way code REMOVED from the tree again (patch incl. the stall mark:
       kyty_tools/patches/threadsplit_prio_experiment_v2_on_66bb8332_plus_stallmark.diff; GiveWayOn() +
       3 lines in YieldTurn). Kept: runner fix, WaitFor, label rule fix + counter, reason tag, stall mark.
       exe splitc2.exe; soak of the gaining set with it: bench_results128.txt.
       COMMITTED 72a075a5 (local, 2026-12-22 20:15; 54 commits ahead of the fork's ccd6e119). Soak of the
       gaining set with it (no guards): 2 gameplay boots x 6 min clean, same session 10.72 -> 11.15 (43k)
       and 10.72 -> 11.54 fps (15k), counter "overtook" 0.
       CORRECTION to the "GPU HANG + DEVICE LOSS" block above: incident 1 was this CPU deadlock, not a GPU
       hang, and "the conflict rules have holes" was never shown. What remains hazardous about packets /
       fine interleaving is only the unexplained device loss of incident 2 - still tell the user first.
       WHERE C STANDS: waits are all handed over (B done, ~+14% sum). Give-way proved that scheduling
       cannot help. What is left of C is CPU work of both threads inside the caches at the same time =
       the "per-cache locks endgame" (see STAGE 3b notes: materialization in 3-7 us pieces is useless as
       islands); replay ceiling was +27% for two independent threads, so at most ~+11% more for a deep
       restructuring. Not started; put to the user as a decision.
       STILL OPEN: incident 2's real device loss (same start signature). If "both buffers open" work is
       taken up again, soak give-way / packets in 43k with breadcrumbs first (ab_after49.ps1 gates on it).
       ASSUMPTION the walker hand-over rests on (checked by reading, not enforced): programs are looked up
       BEFORE a draw/dispatch binds images or obtains buffers, so nothing else of the packet lives in shared
       objects at that point (TextureCache bind epoch / Image::binding, BufferCache m_unstamped_*, draw
       window stay shared).
       (history) B PART 2 (walker downloads inside draws/dispatches, ~60-80 ms/s on graphics) needed C's per-thread
       draw state first: a download there is in the middle of a packet whose scratch lives in SHARED
       objects (ImageHeap m_active/m_draw, TextureCache bind epoch + Image::binding flags, Program's
       per-lookup fields, BufferCache m_unstamped_*, draw window).
       (history) ASKED THE USER 12-21 ~16:15 how to go on: (a) stop here and keep it opt-in / make it default after
       more soak, (b) hand-over in the sync downloads (+3-6%, delicate), (c) per-cache locks (the rest of the
       replay's gain, weeks).
       (the text below is the problem statement as it stood before; kept for the reasoning)
       2b-ii-b OPEN DESIGN PROBLEM (think before coding): ordering by CONFLICT instead of "first use".
         * A conflict (my access vs the other's OPEN buffer) needs the other's buffer on the GPU first.
           If the other's tick is OLDER than mine: SubmitOtherRecorder, done. If it is NEWER: tick order =
           submit order forces MINE first, i.e. a flush of my own buffer in the middle of a packet. That is
           safe only where today's download flushes happen (ObtainBuffer, FindBuffers, RebindBuffers/
           RebindImages: before CommitBindings and before the dispatch takes its vk handle). NOT safe:
           notes inside CommitBindings (ImageHeap::Commit heap use/update) and image transitions recorded
           right before a draw. Those need their check moved UP to a safe point (module info says up
           front whether a packet uses the image heap / images).
         * TakeRendererReserved today flushes my own older RECORDED buffer on every taking of the renderer
           (so the "newer" case never arises) - with that, the turn lock never shows real overlap. To
           see overlap under the turn lock that flush must go, and the newer-tick case must be handled.
         * Under real parallelism (stage 3) "submit the other's buffer" becomes a REQUEST + wait for the
           other thread's safe point (packet boundary, or before its own GPU waits). ~1000 submits/s x the
           wait. Labels must then wait per lane (own queue's work), not for the global tick, or one
           queue's labels wait for the other's open buffer.
         * Revised expectation (mine, 12-21): the replay's +27% assumed independent threads. Seen today:
           finer interleaving makes the compute queue's walks meet unfinished GPU writes 4x as often,
           submits need ordering handshakes, tracking has holes to close first. Realistic end gain
           +10-20%, several more sessions, GPU-order risk at each step. TELL THE USER (done in the 12-21
           ~13:15 report).
       2b-ii-b INPUT (overlap tracking audit by an Explore agent 12-21, shaderResourceBarrier.cpp; verify
       when used): all tracking state assumes ONE open buffer and must become per recorder: g_cb,
       g_cb_plain_watch, g_ov (tick/dep/shared), g_batch + g_compute_batch_close_due, the 1024-slot "recent"
       dedup keyed by tick, g_overlap_host_lane. Lane tables g_ov_lanes[2] hold "newest tick per access kind"
       per 64 KiB block (shader_write, copy_write, copy_read; no shader_read) + supers/summary; an entry
       belongs to the other's OPEN buffer iff its tick == the other's reserved tick. Rules: ShaderRead vs
       copy_write; ShaderWrite vs copy_read; CopyRead vs shader_write|copy_write; CopyWrite vs
       copy_read|copy_write; images per image any-vs-any (only hook: Image::GetBarriers); heap use vs heap
       update|image transition; shared (split/linked dispatch, GDS, LDS buffer) = full order.
       NOT COVERED by notes (inside the wide "plain" scopes, so no fallback either): BDA page table Fill on
       Unregister + its insert noted under a fake address, the fault buffer, the thread-dims ring, ray
       tracing Prepare, GDS in DRAWS, the LDS utility buffer when TextureCache::CopyImage uses it, tiler
       scratch/staging, occlusion queries, labels other than ReleaseMem's immediate path. Each needs a note
       or a "shared" mark before conflict-only ordering can be trusted.
       * MasterSemaphore lanes already do "tick given out before submit, pending list per lane, done = min
         over lanes, Wait on both" (BeginSubmit/LastPendingTick/Refresh/Wait). Stream = lane; each lane its own
         timeline semaphore, both submitted to the ONE main host queue (GPU order = submit order; no need
         for the second/compute-only queue).
       * Tick RESERVED per stream at first use (first CurrentTick() query or first recorder), not at submit:
         today CurrentTick() means "the tick the one open buffer will get"; resources stamp themselves with
         it; with two open buffers the later submitter would get a higher tick than it stamped = freed
         early. A reserved tick with nothing recorded must be RETIRED (erased from the lane's pending list)
         at the end of the turn, or the idle stream blocks "done" for everyone.
       * Wait(tick) on the OTHER stream's reserved, unsubmitted tick: flush that stream first (allowed while
         the lock changes hands only between packets); later, with finer locks, a flush request.
       * Deferred operations are a FIFO checked at the head by tick: ticks are no longer monotonic in queue
         order -> order by tick. A label's "work in front of it" = its own stream's last submitted tick.
       * GPU order between the streams: submit order. An access that depends on something recorded in the
         other stream's OPEN buffer flushes that stream first; then every dependency points at a submitted
         buffer. "Depends" = the model-2 overlap rules (shader accesses across queues never; emulator
         copies, images, heap, shared scratch yes). First version may flush the other stream at every turn
         change (same GPU order as 2a, proves ticks/lanes/operations), then relax with the tracking.
       * Per open buffer globals become per stream: g_batch/g_compute_batch_close_due, g_cb, g_ov,
         m_host_read_barrier, DynamicState, g_render_pass_ends, draw window.
  USER 2026-12-20 ~19:55: "Reopen the second-queue overlap work, measure-only first, then truly start"
     (also said: even if it is much work). => ORDER NOW: SECOND QUEUE STAGE 2 = REAL OVERLAP. PLAN (mine):
     WHY: ~170-180 ms/s of GPU busy is tiny serial compute (0xfb3c etc.) with the GPU almost idle; the console
     runs it beside the rendering; the waits (25-45% of the thread) are GPU backlog.
     DESIGN: keep ONE global tick per command buffer. Two host queues, one timeline semaphore each, signalled
     with the buffer's global tick. "Tick T done" = every buffer <= T done on BOTH queues (KnownGpuTick = oldest
     pending tick - 1; Wait(T) waits on each queue's last tick <= T) -> all tick users stay correct.
     A buffer waits on the OTHER queue's semaphore for its DEPENDENCY tick only: the newest other-queue buffer
     it conflicts with; default = the newest other-queue buffer at all (today's order). Graphics buffers keep
     the default. A compute buffer gets a smaller dependency only if EVERYTHING recorded in it came through
     recorders whose GPU effects are fully described by (a) guest buffer ranges, tracked for every bind /
     copy / upload / download at the buffer cache (per queue, coarse blocks: last write tick, last read
     tick; a write conflicts with pending reads and writes of the other queue, a read with pending writes),
     and (b) images, tracked at Image::Transit (any use conflicts with a pending use by the other queue).
     Any other recorder (CommandBuffer::Handle() outside a declared scope) = default dependency.
     Known shared things to treat as "default dependency" until analysed: BDA page table updates, GDS, the
     write-track bitmap scans (RecordLazyScan: register as a read of the written guest ranges), split-pass
     dispatches (census), buffer merges (register read+write of the union), readback copies (register reads).
     STAGES: M1 measure-only: the registry + scopes + per compute buffer "dependency tick vs newest graphics
     tick", with the reason whenever it is the default. M2: per-queue timelines + done/wait bookkeeping with
     the ORDER UNCHANGED (default dependency everywhere) = must behave exactly like stage 1. M3 (opt-in file):
     compute buffers use their computed dependency. Title first, warn before gameplay (GPU order changes).
  PROGRESS 12-18 evening: 583f40a2 split-pass census skip (95% passes skipped; title 13 fps; gameplay small: census
  wait ~7 ms = GPU time of pass 0 + backlog; prediction from last 8 censuses misses 10-20% -> rejected);
  fbfb53dc periodic submit every 48 (+10% gameplay A/B); draw materialization measured (per 2 s: draws 306 ms:
  samplers 172 (indirect tables), walk 94; compute plain 121 (walk); PS w/ call tables 102 (86 ms in 144 heap
  image acquires!); split passes 22); keyed sampler memo committed (selector shape 146->29 ms/2 s, fps within noise).
  NOW the GPU thread waits on the GPU ~28% (census + walker syncs) -> CPU savings stop showing as fps; TODO 2 next.
  Remaining CPU items: bounded byte-key sampler tables (shape 0x2, ~40 ms/2 s, per-row reads in the byte_keys
  branch), PS call-table heap image acquires (~0.6 ms each, 144/2 s), draw walks 94 ms/2 s.
  TODO 2 STARTED (user OK): GPU timer kinds (commit after dbf06fd3): split pass 0 ~0.6 ms/dispatch (cheap, runs caller
  everywhere); passes 1..N that run: ~0.75 ms each, 8-9/dispatch, 250-300 ms/s GPU (~half of all GPU work). Census
  wait ~15 ms/dispatch in that scene = mostly previous heavy passes + backlog, not pass 0.
  RGA (C:/Dev/RDTS/.../rga.exe -s vulkan -c gfx1100 --comp-spvas X --isa .. -a ..; dumps via KYTY_DIAG_DUMP_HASH on a
  no-cache title boot: kyty_tools/start_title_nocache.ps1, 134 modules of 0x1a04 in install/_diag): one pass =
  ~47k instructions, ISA 262 KB, VGPR 256/256 (occupancy floor), SGPR 106, scratch 288 B, LDS 4.6 KB;
  v_cndmask 6.1k, v_cmp 3.5k, s_waitcnt 4.2k, v_mov 2.6k, buffer_load 568, global_load 366, image_sample 50.
  Guest function ~900 words. => translation inflation + register pressure, not the caller. Tool kept: kyty_tools/rga/.
  FOUND (12-18 ~22:10): since fa617332 (12-09) ALL linked/material pass pipelines are created with
  VK DISABLE_OPTIMIZATION (shaders.cpp; KYTY_CALL_PIPELINE_OPTIMIZE=1 = optimized). The commit itself measured it
  did not shorten compiles; the real slow-compile cause was fixed 12-14 (spirvEmitterMemory). Testing opt1 run.
  USER (12-18): the early shader structure (split passes, per-function linking, lane kill, link constants) is
  NOT set in stone - may be changed, but keep in mind why: inlined-all shader never compiled (>30 min), per-
  function linking keeps code stable while materials stream, lane kill = each pixel shaded once, link constants
  = address-independent SPIR-V for driver-cache hits.
  RESULT opt2 (sync compile; async compile run opt1 HUNG at 0x7827 = skipped passes leave outputs unwritten):
  optimized passes ~0.51 vs ~0.75 ms, pass 0 0.23 vs 0.6 ms, census wait ~100 vs 150-300 ms/s, longest CB 18 vs
  40-63 ms, 8 vs 6-7 fps; compiles still ~7.5 s. COMMITTED 8c2bed7a (optimization default on, =0 old).
  RGP: RadeonDeveloperPanelCLI -m profiling -p kyty_emulator -a frame:N --rgp-instruction-tracing (start CLI first,
  then emulator). Frame 5200 capture WITH instruction tracing -> device lost, capture failed (-2). RGP GUI has no CLI
  (RadeonGPUProfiler.exe --help opens the GUI). Next: capture without tracing, or dispatch mode on a few dispatches.
  RGP FRAME captures (with or without instruction tracing, gameplay AND title) always -> device lost, GPU page
  fault at address 0, all breadcrumbs finished = the driver's trace start faults, not our work. DISPATCH mode WORKS:
  RadeonDeveloperPanelCLI -m profiling -p kyty_emulator --rgp-capture-mode dispatch -a dispatch:1:2500
  --rgp-auto-capture-delay 840000 -o X.rgp (start CLI, then play_test; 840 s ~ gameplay). Saved:
  kyty_tools/rgp/gameplay_dispatch.rgp (165 MB, 443 code objects >150 KB = material passes), title_dispatch.rgp.
  RDF format (AMD_RDF v3; chunks SqttData/CodeObject/QueueEvent) - no CLI export; reading needs the RGP GUI
  (computer use needs one-time set-up in the desktop app, not possible over Remote Control).
  12-19: computer use granted; RGP only takes real mouse input (needs full control). Full-screen screenshots of the
  5120x1440 display came back BLANK (only taskbar) while app_screenshot showed the window; full-screen clicks
  missed / "pointer moved". gameplay_dispatch.rgp turned out to hold ONE command buffer only (195 events: 48 mesh
  draws, 25 draws, 14 dispatches, no material passes) -> dispatch mode captures within one CB. For material passes:
  turn periodic submit off (kyty_periodic_off) so CBs are long, or start the capture at a material dispatch.
  Retake 12-19 00:09 (periodic off, dispatch:1:20000, delay 840 s): level load slower with periodic off, capture
  landed at 0 fps loading; gameplay_long.rgp = 3 CBs, 336 events, ~15 ms, mostly draws -> dispatch mode captures a
  short window regardless of count. Full-screen screenshots still blank (masked by a full-screen window not granted;
  open_application did not bring RGP up), tabs refuse background clicks. RGP route parked.
- SELECT/REGISTER WORK 12-19 (user: "go ahead" with selects; then "can we get registers below 256?"):
  Pass 0x1a04 SPIR-V: 7765 OpSelect, 5899 with LogicalAnd (exec) conditions, 2043 distinct conditions.
  * select(c,b,select(c,a,o)) chains (3509): driver ALREADY folds them (RGA cndmask 6079->5968). Dead end.
  * Upper bound (exec selects -> then-value, INVALID): 47.2k->28.6k instrs, VGPR 256->179, ISA 262->151 KB.
  * Prototype if-blocks (scratchpad\selan\ifruns.py: runs of same-cond selects -> OpSelectionMerge/if + phis,
    hoisting pure ops): 513 runs/5361 selects; RGA 47.2k->40.5k instrs, cndmask 6079->2181, VGPR STILL 256,
    livereg max STILL 231 (same as original). Runs broken by GroupNonUniform ballot/any, SampledImage, calls.
  * In game via diag hook (pipelineCache.cpp CompileModule: file C:/Dev/kyty_spv_override + _diag/override/
    <stage>_<hash>_<id>.spv; dump takes KYTY_DIAG_DUMP_HASH list): 170 gameplay passes transformed, all valid
    (kyty_tools/spvval/spvval.exe = SPIRV-Tools validator; needs fixiface.py to list globals in OpEntryPoint,
    the emulator's own modules omit them). RESULT: DEVICE LOST at title on the FIRST overridden 0x1a04 pass
    (log C:/Dev/kyty_play_ifr1_lost.txt). Cause unknown (semantics in lane-mask loops / reconvergence, or driver).
  * Livereg (RGA --livereg, original pass): max live 231, alloc 256; >half the shader at 192-231 (first ~9k ISA
    lines). Material passes are WAVE64: occupancy steps 256=3 waves/SIMD, 192=4, 128=6 -> target <=192 (-40).
    SGPRs 106 + ~300 SGPR spills to lanes of v1-v4 (314 writelane, 2762 readlane reloads).
  Material programs in gameplay: 1a04 (220 passes), cfd5afe3cfc3907 (89), ef9eb2f9c84e5ec5 (83), 486d89261afda77a
  (44), ef6b7434fa2a949d (12).
- CPU WORK 12-19 (user: "switch to CPU work, whatever promises the best improvement"):
  * c6541e84: per-draw/dispatch GPU timers (DiagGpuTimerBegin: query read + host reset per draw) cost ~25% fps
    (A/B 5.5-5.7 vs 6.8-7.5). Now opt-in: KYTY_DIAG_GPU_TIMERS=1 or file C:/Dev/kyty_gpu_timers_on. Other diags
    (kyty_diag_off) = noise. NOTE "gpu compute time" lines need the opt-in now.
  * Profile (timers off, minute 20): GPU thread 31.6% waiting on pipeline compiles (GetComputePipeline async
    _Get_value), SplitPassesInUse census 15-22%, MasterSemaphore waits 20% total, DrawAuto 11%, Materialize 8%.
    GPU busy ~620 ms/s, GPU thread waits ~290 ms/s -> CPU/GPU serialized by the census.
  * Slow compiles: material functions stream in at the same pass address (new function code), and each compiled
    3-4 specializations: diag "[diag] pass X specialization change:" (pipelineCache.cpp CompileModule) showed
    only scalar tables B3/B20 flipping empty<->16-byte stride (scalar_empty/zero_stride_oob/stride).
    FIX (uncommitted, testing): ShaderRecompiler::SetNullBufferReadsZero (robustBufferAccess2+nullDescriptor,
    vulkanWindow.cpp) -> EmptyScalarBufferKeepsLayout() (off: file C:/Dev/kyty_emptykeep_off): scalar-only
    buffers (memory_info only ScalarBuffer, no indirect) get a canonical layout (stride 0, no fold), empty
    scalar buffers keep the previous layout. Run empty2: specialization changes 100+ -> 2 (B2 vector buffer).
    Renders correctly (empty2_pw screenshot). First run recompiles all passes once (new SPIR-V).
  * kyty_input.ps1 now captures with PrintWindow(PW_RENDERFULLCONTENT): CopyFromScreen gave BLACK shots
    (4976 bytes) while the display was dark (all tm1/cpu1/empty2_m* shots of 12-19 are black). Backup:
    kyty_input_copyfromscreen.ps1.bak.
  * COMMITTED a26d3dc6 (empty/real scalar tables share a module). Runs empty2 (first, recompiles) and empty3
    (warm): spec changes 100+ -> 2/run; modules per material function 1.61 -> 1.19 (max 8 left = genuine image
    table variety: 2D vs cube, heap, sampler pool 73 vs 65545); gameplay reached at minute 6 (was 9-10);
    fps 8-9 (minutes 10-16) vs 6.8-7.5 before (includes timers-off gain).
  * STEADY-STATE PROFILE (empty3, warm): GPU thread: DrawAuto 37% (FindModule<0> 18%, PrepareDrawRenderState
    19%), RunSplitPasses 38% (census wait 11%, DispatchIndirectPass 14%), materialize 22%, plain compute 13%,
    DownloadBufferMemory 10%, MasterSemaphore waits 19%. Per 2 s: draw (plain) materialize 73k calls 332 ms
    (walk 130, samplers 111, buffers 56, images 19); compute plain 29k calls 171 ms (walk 155); other linked
    (PS call tables) 90 ms (images 66 = heap acquires); split passes 13 ms; census 231 ms waiting/2 s.
    Sampler shapes: 0x2 byte-key 15k in 59.7 ms/2 s; 0x1 keyed memo all hits 38 ms.
    ~2300 draws/frame. Ceiling math: GPU busy ~620 ms/s at 8 fps -> GPU-bound at ~13 fps unless GPU work drops
    or CPU/GPU overlap improves (GPU idles ~38% while the census serializes).
- DRAW LOOK-AHEAD 12-19 afternoon (user: "prepare draws ahead on worker threads"). COMMITTED 34ce9620, OPT-IN
  (KYTY_DRAW_PREWALK=1 / file C:/Dev/kyty_drawprewalk_on): CommandProcessor::ScanDrawWindow (graphicsRun.cpp) at a
  draw op runs the following register packets + draws in scan mode (m_scan: Draw* -> RenderExecutor::ScanDraw ->
  GetGraphicsPrograms in PipelineCache m_draw_scan collect mode -> DrawWalkJob queue, max 384), restores
  m_ctx/m_ucfg/m_sh_ctx + index state from ScanState, DrawWalkPool (async, spin then sleep) walks with
  PrewalkSrt(own_scratch) (WalkSrt takes a scratch pointer; SrtPrewalk.scratch copied into the plan at use),
  GetProgram non-call branch TakeDrawWalk (match program + shader_base + user_data, in order, CAS job states).
  CancelDrawWalks before translation. NOT scanned: call-table PS, CPU-patched indirect records, tess.
  RESULT: render correct; gameplay ~32k of ~52k stage lookups/2 s pre-walked, 0 bailed, ~0 unmatched; draw
  materialize 4.5 -> 3.5 us/lookup (~2.5% of GPU thread); A/B fps = noise (7 vs 7). WALK-ONLY DOES NOT PAY.
  Windows are short: 6800 windows/2 s for 22000 draws; ended by op 0x49 RELEASE_MEM (3065 windows), 0x79
  SET_UCONFIG_REG with SQ_THREAD_TRACE_USERDATA_2 tag (2342, 1 draw each), 0x46 EVENT_WRITE (1211), 0x15 dispatch
  (104); 4800 windows have one draw (not published, < 4 jobs). Scan could SKIP those packets (no register effect).
  TO MAKE IT PAY (stage 2 = whole draw materialization on workers, ~10% of the thread): hazards found:
  (1) image_heap->Acquire is GPU-thread only; (2) table reads (TryReadBufferBacking) can fault on GPU-protected
  pages -> cross-thread fault -> GPU thread may be spinning on that job (deadlock) -> needs worker-mode bail for
  all reads; (3) plan-mutable state: srt_scratch (Walked* read plan scratch), selector_keys.resolved; (4) result
  depends on the PREVIOUS specialization (empty-buffer layout keep) -> order-dependent; (5) snapshot +
  specialization must be per job and swapped into the Program. Memos are already thread_local.
  Draw cost per draw ~50 us: materialize 2 x 3.5-4.5 us, ExecutePreparedDraw (binding/recording) ~25 us = bigger.
- NON-BLOCKING CENSUS 12-19 ~15:00 (user: "go on with the non-blocking census"). RULED OUT as a big win:
  * MY EARLIER CLAIM "up to +40%" WAS WRONG: the census is 11% of the thread (115 ms/s); the wait is the GPU working
    off its backlog (mostly the previous material dispatch's heavy passes), so the CPU can only overlap with work
    that does not need the result. Later commands cannot be recorded first without a way to insert the passes
    BEFORE them: flush order (any flush submits the later CB first), buffer merges/uploads and image layouts are
    tracked in recording order -> a late-recorded pass would read buffers/images in a wrong state.
  * Prediction without waiting, measured ("[diag] split census memory 2s", player moving with W held): memory of
    last 8 censuses misses a function in 10-25% of censuses, 32: 0-12%, 128: 3-5%, 512: 0-2%; predicted set =
    1.6x / 2.2x / 2.6x / 3.7x the used functions (each pass ~0.27 ms CPU to record). A miss = unshaded pixels of
    that material for a frame. Net gain would be ~7% WITH glitches -> not built.
  * BUILT, COMMITTED 37aabdcf, OPT-IN (KYTY_SPLIT_PREDICT=N / file C:/Dev/kyty_splitpredict_on): passes of
    functions used by the last 16 censuses are recorded + flushed BEFORE the wait, the rest after (always
    correct). Census wait 230 -> 120-165 ms/2 s, ~40% of ahead passes unused, fps A/B 4 rounds 8.6 vs 8.7 = NOISE.
    RunSplitPasses now: SplitCensusRecord (+Flush) / SplitCensusRead(tick) / record(want) lambda; m_split_memory.
  * STATE at 8.7 fps: GPU thread ~830 ms/s CPU work + ~150 ms/s waiting; GPU busy ~550 ms/s. Per frame: ~95 ms
    CPU on ONE thread (~2300 draws x ~20 us, ~1750 plain dispatches x ~15 us, 3 material dispatches), ~63 ms GPU.
    => remaining single items are worth 2-10% each. Not tried yet: a per-draw memo of the whole preparation keyed
    by program + user data, validated by CPU-dirty tracking of the ranges read (needs a measurement first: how
    many draws repeat with identical user data from the previous frame).
    [DONE right below: FRAME-REPEAT MEASUREMENT 12-19 -> exact-input memo is dead. Do not re-propose.]
  * Movement in tests: kyty_input.ps1 -Keys W -HoldMs 4000 (left stick forward).
- FRAME-REPEAT MEASUREMENT 12-19 ~15:50 (user OK; diag KYTY_DIAG_REPEAT=1, "[diag] frame repeat ..." at each flip,
  PipelineCache::DiagFrameEnd + SrtWalkerDiagLoads). Gameplay, per frame:
  * draw stages: 3400-4200 lookups, ~3000 distinct (program + user data); ONLY 12-23 repeat the previous frame's
    key -> EXACT-INPUT MEMO IS DEAD (per-frame relocated SRT memory: 800 pages read by walks, 150-170 also read
    last frame). 57-63 walker loads per lookup.
  * BUT 78% of lookups walk the SAME VALUES as a lookup of the same program last frame (relocated data); only
    150 (4%) get the same full resources (buffer descriptors point to per-frame memory).
  * descriptors seen last frame: buffers 71% (36k of 51k per frame), images 95% (16.5k of 17.5k), samplers 100%
    (162k per frame = ~47 per stage lookup: the same sampler tables bound again for every draw).
  * plain compute: ~1800 lookups, 330 repeat exactly (18%), 250 on unchanged pages; 78% same values.
  Focus profile of ExecutePreparedDraw (15.5% of thread): RebindBuffers -> BufferCache::ObtainBuffer 4.2%,
  PrepareBindings -> SamplerCache::GetSampler (hash lookup per sampler, 162k/frame) ~2.8%, CommitBindings ~2.5%.
  => candidates: resolve a stage's sampler LIST once per content (one hash instead of ~47 lookups, ~2.5%);
  systematic answer = GPU-side resolution / bindless (TODO 3).
- USER 12-19: "there must be large speedups hidden, real hardware manages the draws" + look at
  https://github.com/skuza-oss/vodka (GPL-3.0: IDEAS ONLY, no code). It is a D3D12 Xbox Series compat layer in Rust
  (GTA VI runner), 7-9k draws/frame at ~30 fps with CPU frame prep 3-6 ms. Relevant ideas from README/docs:
  (1) Fat LTO + PGO + x86-64-v3 took their CPU prep 6.2 -> 3.0 ms (>2x). OUR BUILD: clang-cl /O2 /Ob2, NO LTO,
      NO PGO, NO -march (baseline SSE2) -> untried cheap lever.
  (2) "8 subrender workers": draws recorded on several threads into separate command lists; fewer command-list
      submissions (152 -> 78 per frame); split "sendprep" submissions for CPU/GPU overlap.
  (3) offline replay harness (docs/cpu-replay.md): capture the hot path's inputs (descriptor table decodes) from a
      live run, replay them without game/GPU, ABBA/BAAB paired runs to get the A/A noise -> precise A/B for CPU
      changes (our live A/B noise is ~+-5%).
  (4) lock-free descriptor hot paths; pipeline manifest prewarm; hitch logging with copies_ms/copyback_ms.
- BUILD OPTIMIZATION 12-19 16:00-18:30 (user OK). RULED OUT, nothing adopted, tree back at 01dfe8b7:
  * Tools (kyty_tools): build_variant.ps1 (-Name -Flags -Lto -> _Build/windows_<name>, kyty_emulator only, ~80-140 s
    full build), bench_exe.ps1 / bench_series.ps1 (install a binary from kyty_tools/exe, boot, measure fps from
    the frame counter + per-call costs from the materialize diag lines; copies the log to bench_log_<tag>.txt),
    pgo_train.ps1 (needs a KYTY_PGO_DUMP hook calling __llvm_profile_write_file on file C:/Dev/kyty_pgo_dump -
    patch NOT committed, scratchpad dw/patch11.py). Binaries kept in kyty_tools/exe (base, v3, lto, pgo, pgogen).
    clang-cl flags that work: /clang:-march=x86-64-v3 /clang:-ffp-contract=off, -flto=thin,
    /clang:-fprofile-generate + /DKYTY_PGO_DUMP, /clang:-fprofile-use=<profdata> (llvm-profdata in the VS Llvm bin).
  * RESULTS: AVX2 (v3) vs base in gameplay: 8.55 vs 8.51 fps, CPU 93.4 vs 96.7 ms/frame = noise.
    PGO+ThinLTO+v3: draw materialize 3.85 vs 4.2-4.3 us/call (-10%), compute materialize 5.83 vs 5.9-6.0 (same);
    fps not resolvable; ONE pgo run ended "emulator exited" during the level load (cause not captured).
    Why so little (unlike vodka's 2x): the hot paths are JIT'd SRT walkers, memory-latency-bound table reads,
    kernel calls (NtProtectVirtualMemory, waits) and driver calls - not compiler-generated compute.
  * BENCHMARK NOISE: title scene differs per boot (5.8-19 fps) = unusable. Gameplay varies 5.4-8.6 fps for the SAME
    binary depending on when the window falls (frame counter at gameplay start varies 1900-5300 between boots,
    slow compiles land in the window). Per-call metrics are steadier than fps. A replay harness would be needed
    to resolve < 10%.
  * TRIED AND REVERTED: S_GETPC_B64 of linked functions via link constants (dw/patch12.py). Functions DO load at
    many addresses (fn dumps: 13429 code variants = ~400 distinct functions per caller once address words are
    masked; 188 copies of one 3047-word function differ in 5 words = own address + 4 getpc literals), BUT their
    SPIR-V was already identical across addresses (dumped modules byte-identical; the literal is dead after
    folding), so the patch changed nothing useful.
  * Each boot still compiles 5-15 never-seen pass modules (~7-8 s each, 40-110 s per boot): not relocation, not
    the binary - new (function, specialization) combinations (specialization variety: image dims/cube/heap,
    sampler pool sizes).
- DRIVER PIPELINE CACHE IS AT ITS LIMIT (found 12-19 18:30): _PipelineCache/PPSA03671.bin = 4284.5 MB
  (4,284,524,456 bytes), +230 MB today; PipelineCache::WriteDriverCache REFUSES sizes > UINT32_MAX (4294.97 MB)
  -> ~10 MB (a few dozen pipelines) until every save fails ("save failed") and nothing new persists. It is
  also loaded whole at every boot and rewritten whole (4.3 GB) by the store thread up to once a minute while
  new pipelines appear. Most of it is stale: every change to generated SPIR-V (decoder table, wave64, driver
  optimization on, empty-table layout...) left ~120-240 MB of dead pass pipelines behind. Vulkan cannot prune a
  cache. Options: start a fresh cache (keep the old file aside; first session recompiles, ~25+ min of stalls
  spread over load and play), and/or lift the 32-bit limit in the save (chunked write). ASKED USER.
  USER 12-19 18:30: "start a fresh cache and lift the limit. FPS isn't the best measurement on its own anyway.
  Then start with Todo 3". DONE: 852957f3 (chunked read/write past 4 GiB, verified on the 4.28 GB file). Old file
  renamed to _PipelineCache/PPSA03671.bin.old-2026-12-19 (4.28 GB, user's backup - do not delete without asking).
  FRESH CACHE RESULT: NO rebuild pain - the AMD driver has its own disk cache: boot with an empty app cache loaded
  617 stored pipelines in 0.45 s; to gameplay: 552 compute pipelines, 11 slow (76 s) = same as with the 4.3 GB
  file; fresh file 149 MB. => our cache file adds little on this driver; the per-boot 5-15 slow compiles are new
  to BOTH caches.
  MEASURE BY (user: fps alone is not it): per-call costs (bench_exe.ps1), CPU ms/frame of the GPU thread, GPU
  ms/frame, slow compiles per boot, profiler shares.
- TODO 3 STARTED 12-19 ~18:45. First resource class = SAMPLERS (162k descriptors/frame, 100% recurring):
  step 1 (built, testing): per-module memo of the bound sampler list in RenderExecutor::PrepareBindings
  (descriptors.cpp; values equal -> reuse the vk::Sampler handles; off: file C:/Dev/kyty_samplermemo_off;
  "[diag] sampler lists 2s"). Next steps planned: sampler HEAP (one global sampler array bound once, per-table
  index buffers like ImageHeap views, shader indexes -> no per-draw sampler materialization, no s9/s73/s65545
  specialization variants), then buffers via the BDA page table, then the SRT values themselves.
  STEP 1 COMMITTED 09507c17: sampler-list memo. Gameplay: ~24k bindings/s with ~3.4 MILLION samplers/s (avg ~146
  per binding!), 99.7% reuse; PrepareBindings ~3.5-4% -> ~2.2% of the thread; A/B 4 rounds 9.2 vs 8.9 fps; render OK.
  WHAT IS LEFT per 2 s (same run, 9 fps): draw materialize 345 ms = walk 143 + samplers 109 (128k sampler
  resources via 115k indirect descriptors) + buffers 57 + images 20 + build 12; compute plain 182 ms = walk 165;
  PS call tables 93 ms (images 68); split passes 14 ms. => SRT WALKS = 300 ms/2 s (15% of the thread, JIT code,
  memory-bound) and sampler table materialization 5.4% are the two blocks GPU-side resolution would remove.
  Sampler shapes: 0x1 selector (keyed memo, all hits) 53k in 41 ms; 0x2 byte keys 15k in 60 ms (no memo yet).
  STEP 2 COMMITTED 4e308669: SAMPLER HEAP (user OK 12-19 ~19:15). Design as built:
  * heap set (IR::ImageHeapSet = 1) binding 1 = sampler array, SamplerHeapGroups 2048 x SamplerHeapVariants 8
    (variant bits: 1 integer_border, 2 force_point_filtering, 4 depth_compare = IR::SamplerHeapVariant);
    ImageHeap::SamplerGroup(descriptor) -> group (0 = null descriptor), writes the 8 variants once.
    ImageHeapSource::SamplerGroup has a default (false) so the test fake still builds.
  * ResourceSpecialization::Sampler.heap / SamplerResource.heap (Serialize lists +1 field each);
    uses_image_heap is also set for heap samplers (pipeline gets set 1, ImageHeap::Commit binds it).
  * MaterializeIndirectDescriptor (samplers): keyed path = for(;;) with use_heap; mapping pairs (key, group) +
    DEFAULT GROUP word after the pairs (EmitSamplerHeapGroup loads it for unlisted keys); root keeps entry 0's
    descriptor in the stage array (ImageQueryLod / packed-unorm paths still use it); all-same tables keep no
    mapping. Dense path = one span read + DenseSamplerMemo (t_dense_sampler_memo), mapping = group per row.
    Refused groups (heap full) fall back to candidates. gather_lod roots never use the heap.
  * Emitter: LoadImageSamplers heap branch -> EmitSamplerHeapGroup -> slot = group*8 + variant -> LoadHeapSampler
    (array defined on first use, NonUniform unless the source is wave-uniform).
  * Switch: KYTY_SAMPLER_HEAP=0 / file C:/Dev/kyty_samplerheap_off (flipping at run time recompiles the old
    variants -> stalls for minutes: NOT usable for a same-session A/B).
  RESULTS (gameplay, same scene): samplers bound per stage 146 -> 5; sampler tables 100 -> 38 ms/2 s (0x1 0.78 ->
  0.62 us, 0x2 4.1 -> 0.34 us); draw materialize 4.14 -> 3.35 us/lookup; PrepareBindings ~1.2%, CommitBindings
  2.5 -> 1.4% of the thread; 9.5-10.3 fps in the heap run (earlier runs today 8.5-9.2, different sessions);
  render unchanged (menu + gameplay). FIRST RUN recompiled 119 passes (670 s of stalls, level load 25 min).
  Next largest binding item: RebindBuffers -> BufferCache::ObtainBuffer ~6% of the thread.
  WARM-BOOT CHECK (bench_exe, build kyty_tools/exe/sheap.exe): draw materialize 3.36 us/lookup (base 4.2-4.3),
  compute materialize 6.05 (unchanged = walks). RECOMPILE TAIL: boot 2 compiled 173 more passes, boot 3 (title
  only) 25 more. Checked: same (program, function length, specialization) -> same SPIR-V across boots (19 of 21
  keys; the other 2 are different functions of equal length) = deterministic; copies of one function at several
  addresses still share one SPIR-V. So it is the whole (function x specialization) space compiling once in the
  new form, spread over sessions (317 so far; app cache 149 -> ~330 MB). NOT a per-boot regression.
  STILL ON CANDIDATES: sampler tables of split-pass FUNCTIONS (buffered pointer tables: s72/s136/s264/s65545
  variants, padded pools) - next step for the heap; then buffers (ObtainBuffer ~6%).
  Runtime flag flip (kyty_samplerheap_off) recompiles the other form for minutes -> A/B only across boots.
  STEP 3 COMMITTED b9ba7010 (user OK 12-19 ~20:35): material FUNCTIONS' sampler tables (buffered pointer-table
  dense branch, shape 0xe) on the heap: mapping word (offset/4) = sampler group, no padded candidates, root null
  (group 0), ALWAYS heap-mapped; memo via t_dense_memo with signature 1|64; refused -> candidates.
  RESULTS (2 boots, bench_exe build exe/sheap2.exe): passes show s8/s9 instead of s72/s136/s264/s65545
  (one s9->s65545 left: the bulk span read failed for a 65536-slot table -> candidate fallback; rare);
  split-pass sampler materialization 1.5 -> 0.6 ms/2 s; boot 2 (0 slow compiles in the window): 9.51 fps, CPU
  83.3 ms/frame (base runs 93-97), GPU 60.6 ms/frame, draw materialize 3.42 us, thread cpu 12.6 us/lookup
  (base 14.1); render OK (2 screenshots).
  RECOMPILE TAIL, CAUSE FOUND: boot 1 68 slow, boot 2 73 slow, none of boot 2's seen in boot 1. Same
  (function, specialization) -> same SPIR-V, but boots meet DIFFERENT specializations of the same function:
  "[diag] specialization change: B2.zero_stride_oob 1->0" (17x in boot 2). B2 = a caller vector buffer that is
  empty in some dispatches: a module's FIRST materialization with it empty has no previous layout to keep ->
  zero-stride variant; the next real binding makes the real variant. => 2 variants per pass function, and which
  comes first varies. PRE-EXISTING variance, but every SPIR-V change (today: 4) makes the whole space
  (~400 functions x 2 x image-table variants) compile again, ~7 s each, over many boots.
  BUILT + COMMITTED f6f61527 (user OK 12-19 ~21:32) "layout memory": BufferLayoutRecord per (shader hash,
  first_use_pc) in ResourceMaterialization.cpp (Layouts(), ImportBufferLayouts/ExportBufferLayouts), file
  _PipelineCache/<title>.layouts (PipelineCache::LoadBufferLayouts/SaveBufferLayouts, saved with the driver
  cache checkpoint); only root buffers with first_use_pc < SrtRuntime::caller_end_pc (set in
  use_link_constants for linked programs; UINT32_MAX otherwise = all buffers). Off: KYTY_LAYOUT_MEMORY=0 /
  file C:/Dev/kyty_layoutmemory_off. RESULT: slow compiles per boot 68, 73 -> 23 (0 records at start), 16
  (5462 records loaded); "B2.zero_stride_oob 1->0" gone. Boot 2: 10.57 fps, CPU 76.0 ms/frame, GPU 52.9.
  The remaining ~16/boot: image-table variants (I*.root/map/heap/cube) and other linked function sets.
  BUFFER LOOKUPS (user OK same message; profile 12-19 21:45, GPU thread): RebindBuffers == ObtainBuffer = 11.0%.
  ~1.25 M SynchronizeBuffer calls / 2 s (66k bindings per frame!). Of the 11%: clock reads 3.2% (DiagSyncScope
  2 per call, CpuSummaryEnabled, FastRequestsInWaitApply: polled file switches read steady_clock per call; whole
  thread RtlQueryPerformanceCounter 4.3%), SynchronizeBuffer self 4.5% = the 16-256 MB read class (330k
  calls, 92 ms/2 s, 280 ns each: region walk; the "no region dirty" shortcut rarely holds because regions the
  binding covers partly keep never-bound pages CPU-dirty), SynchronizeBufferFromImage 0.9%, real
  protection/upload work 0.9%.
  COMPILES PER BOOT ARE NOT A CLEAN MEASURE: boot clk1 (22:06) had 95 slow compiles, 91 of them in the
  TITLE phase: the title scene differs per boot and this one used 121 pass functions seen in none of the 4
  earlier logs (scratchpad dw/specdiff.py compares "[diag] pass X specialization:" lines across logs; same pass
  address under another caller shader shows as b21 vs b26 = not comparable). So judge the layout fix by the
  vanished "zero_stride_oob 1->0" lines (17 -> 0 in 3 boots), not by totals; a boot with slow compiles inside
  the measuring window (clk1: 4, fps 7.88, cpu 145 ms/frame) is NOT a valid A/B point -> repeat the boot.
  bench_exe.ps1 got -Focus f1,f2: sampling profiles after the measurement -> profile_<tag>_<focus>.txt.
  GPU thread self list (21:45 profile) beyond buffers: NtProtectVirtualMemory 3.8% (180k protection changes,
  3.3 GB per 2 s), NtCreateEvent 3.0%, NtFreeVirtualMemory 2.0%, memmove 2.8% - callers not yet known.
  IN TEST (uncommitted, build exe/clk1.exe): Common::CoarseNowNs() (diagSwitch.h, background thread, 100 ms)
  for all 28 switch polls; DiagSyncScope times 1 call in 32; ForEachUploadRange read path visits only regions
  whose summary bit is set (size > 2 regions), diag "region walks N over N regions, N flagged, N dirty" at the
  end of "[diag] buffer sync 2s".
  clk1/clk2 RESULTS (12-19 ~22:30): "<256M" read class 92 -> 13-29 ms/2 s; "region walks ~480k over ~116M
  regions, ~272k flagged, ~210 dirty" per 2 s; clk2 profile: ObtainBuffer 8.4-9.3% (was 11.0), SynchronizeBuffer
  self 0.5% (was 4.5), clock reads gone. WHOLE-BOOT fps/cpu DID NOT RESOLVE IT (clk2: 8.53 fps, cpu 92.6, gpu
  69.1 ms/frame - heavier scene; lay2 was 10.57/76.0/52.9) -> judge by per-call lines / same-session toggles.
  What is left in ObtainBuffer (clk2 profile) = WRITTEN bindings: RangeSet::Subtract ~2.0% + Add ~0.7%
  (std::map), DiagNoteGpuWrite ~1.5%, SynchronizeBufferFromImage ~1.0%, ChangeState/UpdateProtection ~0.9%;
  callers: DispatchDirectPass 5.2% (split passes rebind the dispatch's buffers per pass), draws ~2%.
  NtProtectVirtualMemory 3.9% self = page watcher updates (UpdateRegionWatchers/UpdatePageWatchers via
  ProtectGuestHostMemory); NtFreeVirtualMemory 1.9% = heap frees of MaterializeResources hash containers and
  RefreshShaderSource/RefreshCallSource vectors; NtCreateEvent profile caught no callers (empty focus).
  ADDED ON TOP (build exe/clk3.exe, 12-19 22:48, first run 12-20): shadow counters "[diag] binding repeats 2s"
  (read bindings repeated within a draw window / at all, and how many still upload), m_buffer_generation
  (CreateBuffer/DeleteBuffer), 1024-entry memo in DiagNoteGpuWrite (same range, same tick -> skip the page
  loop), sampled meter "[diag] buffer binding 2s: ... ns per buffer" in RebindBuffers. Tools: bench_exe.ps1
  -After <script> (runs before the profiles), ab_toggle.ps1 (toggles C:/Dev/kyty_cpusummary_off, log byte
  marks in ab_marks.txt). User paused for the GPU 12-19 night, resumed 12-20.
  clk3 BOOT (12-20 00:45): fps 10.04, cpu 80.0 ms/frame, gpu 57.1, 0 slow compiles in the window, thread cpu
  11.9 us/lookup; picture OK (clk3_bench_005744.png). "[diag] buffer sync" per call: lay2 141 ns -> clk2 80 ->
  clk3 75 (scratchpad dw/synccmp.py). Meter: ~160 ns per buffer binding, 9 buffers per stage (0.5 written),
  ~180 ms per 2 s. SAME-SESSION TOGGLE kyty_cpusummary_off: 160-200 -> 860-900 ns per buffer and 10.2-11.3 ->
  6.4-7.9 fps - but that switch turns the WHOLE summary off (worse than the old code, which had the coarse
  shortcut), so it overstates this step; honest before/after = the 141 -> 75 ns sync line.
  COUNTERS: ~1.09 M read bindings / 2 s, 96% formatted (texel), 44.5k draw windows; 76% repeat a binding of the
  SAME draw window (~0 still uploading), 91% repeat at all (~400 still uploading / 2 s). "write track: untracked
  kept ~300k / 2 s" = tracked written bindings did m_tracked_ranges.Add(all) + Subtract(each untracked piece)
  every time = map nodes split and merged per bind (RangeSet::Subtract 2.7% of the thread incl. malloc/free).
  BUILT (exe/memo1.exe, uncommitted, test boot 12-20 01:05): (a) tracked written binding adds only the gaps
  between untracked pieces (same resulting set; no-op when unchanged); off: file C:/Dev/kyty_trackgaps_off.
  (b) BufferCache::m_bind_memo (4096 slots): a read binding repeated in the draw window returns the remembered
  buffer; key vaddr, size|texel bit, window, generation = m_buffer_generation + TextureCache::
  m_register_generation (new, bumped in Register/UnregisterImage); NOT stored when SynchronizeBufferFromImage
  found an image at the range (m_sync_found_image); off: file C:/Dev/kyty_bindmemo_off. Log: "... N more
  answered from the memo". Tools: build_main.ps1 (build + install, log build_main.log), ab_after2.ps1 (toggles
  both switches -> ab_marks_memo.txt / ab_marks_gaps.txt), scratchpad dw/absplit2.py <marks> (averages the
  diag lines per switch state).
  PROFILER NAMES: "_NLG_Return2" (10% self), "boost::archive::codecvt_null..." and "RtlSizeHeap" in the GPU
  thread are NEAREST EXPORTS of modules without PDB (driver etc.), not real functions. sampler_v2.exe
  (sampler/sampler_v2.cpp) prefixes those with "module!~"; swap it in for the next profile.
  memo1 BOOT (12-20 01:05-01:22) + COMMITTED 732f956b "Cheaper buffer bindings: no clock reads, clean regions
  skipped, repeats remembered" (all of clk1-clk3 + memo + gaps; local only, fork still at ccd6e119).
  Same-session toggles: memo on 98-116 vs off 112-128 ns per buffer (77% of read bindings answered from the
  memo, ~800k / 2 s - reads were already cheap, small gain); gaps on 106-114 vs off 131-156 ns. Binding
  160 -> ~105 ns per buffer (181 -> 117 ms / 2 s); ObtainBuffer 11.0% -> ~4.8% of the GPU thread. Whole boot:
  fps 9.28, cpu 79.2 ms/frame, gpu 66.2 (heavier scene), thread cpu 11.9 us/lookup (lay2 12.5); picture OK
  (memo1_bench_012022.png). WHOLE-BOOT cpu ms/frame (76-80) DOES NOT RESOLVE a 3-5% step; "untracked kept
  ~300k" stays (now cheap no-op Adds). Buffer lookups = diminishing returns now; remaining ~5%: written
  bindings (RangeSet Add/Subtract, DiagNoteGpuWrite, ChangeState) and SynchronizeBuffer.
  sampler.exe is now the v2 (module-naming) build; old one = sampler_v1.exe.
  PROFILE WITH MODULES NAMED (12-20 01:40, memo2/memo3 boots; memo3: 10.68 fps, cpu 74.9, gpu 53.3,
  11.7 us/lookup): driver amdvlk64 = 21.7% inclusive of the GPU thread, but only ~7.5% is its own work:
  10.6% is waiting (WaitForSynchronizationObject: census read ~8-10%, DownloadBufferMemory ~6-8% via
  SrtWalkerSlowLoad->ReadMemory and ProcessCommands), 3.7% submit, ~4% NtCreateEvent/WaitForSingleObject/
  CloseHandle = the driver makes an event per fence wait. "_NLG_Return2" = VCRUNTIME140 internal memcpy body
  (11% self), spread: PublishReadback->TryWriteBacking 2.2%, vector<uint> copies in MaterializeResources
  2.2%, RefreshShaderSource ~2.7% (+ memmove 2.9% from Program copies there), DmaData CopyBuffer 1.1%, uploads
  1.0% -> no single hidden fill. exports.ps1 lists a DLL's exports by address.
  SPLIT DISPATCH FIXED COSTS (the lead): ~60 split dispatches / 2 s (~2.9 per frame), 7650 passes, 7400
  skipped by the census, ~244 run. Per dispatch: pass-0 source refresh ~2.9 ms + pass-0 find ~2.1 ms + census
  wait ~4.2 ms = ~9 ms -> ~27% of the GPU thread. find0 = "other linked materialize: indirect descriptors
  116 ms in 236 calls / 2 s" (image tables of pass 0 / PS call tables, known item).
  REFRESH TIMERS (build exe/ref1.exe, "[diag] source refresh 2s", per 2 s): table read 38 ms in 60 (the
  5.76 MB table, 0.63 ms each; 385 MB of guest reads / 2 s in all), parse 20 ms, RELINK 84 ms in 60 = EVERY
  pass 0 relinks (1.4 ms): the game ALTERNATES TWO CALL TABLES frame by frame (0x118f58b900: 211 targets,
  0x1191855d00: 214) and pass 0 compares all entries with its one kept link. 40 of 60 table reads have the
  same bytes as that table's previous read (static scene).
  BUILT (exe/ref2.exe, uncommitted, boot 12-20 02:10): ShaderSource::other_links (3 earlier links, newest
  first); RefreshShaderSource reuses one whose entries/code still hold (same_link lambda), swaps it with the
  current link, restores split_functions, bumps revision (RestoreLinkedPlan then finds the plan by code).
  Linked::unlinkable_generation must equal g_unlinkable_generation (bumped in MarkFunctionUnlinkable).
  Off: file C:/Dev/kyty_linkversions_off; ab_after3.ps1 toggles it (ab_marks_links.txt).
  IDEAS LEFT there: skip the table read+parse (58 ms / 2 s) - needs "unchanged since my last read" from the
  tracker (compare alone costs as much as the parse: 17 ms); cheaper parse (unordered_set per used row).
  RESULTS + COMMITTED 9419693b (12-20 ~02:50, local only) "Split dispatches: keep earlier links, reuse the table
  buffer, flat seen-set": relinks 60 -> 2-6 per 2 s (85 -> 3-10 ms); the 5.76 MB read buffer is thread_local
  now (a fresh vector per dispatch = VirtualAlloc + ~1400 page faults + VirtualFree = the NtFreeVirtualMemory
  2% item): table read 39 -> 10 ms / 2 s; parse 28 -> 18 (flat set; the row loop itself is what is left);
  pass-0 refresh 2.9 -> 0.5-0.6 ms per dispatch. The shadow byte compare (diag) is removed again.
  Boots: ref2 11.05 fps / cpu 70.4 / 10.7 us per lookup; ref3 10.75 / 68.7 / 10.4; ref4 10.88 / 66.8 / 9.6
  (lay2 was 10.57 / 76.0 / 12.5; gpu 52-58 ms/frame unchanged = the GPU is the next wall at ~11-12 fps).
  Same-session links switch: relink 93 vs 3-7 ms / 2 s; fps 12.1/11.1 on vs 11.4/11.5 off (fps noisy).
  PICTURE: on/off/on screenshots in one session all correct (links_on1/off/on2_0246xx.png).
  BENCH SCENE CAVEAT: the idle player is shot and DIES around frame 7000-8000 (red bar, red vignette, black
  fade, respawn with "TRASK OUTPOST" title) - a dead/black screenshot there is the game, not a render bug, and
  a measuring window can straddle the respawn. ab_shots.ps1 = screenshots with a switch on/off/on + toggle.
  NEXT CANDIDATES (per 2 s, GPU thread): census wait ~250 ms (known, see ruled-out log), pass-0 find =
  indirect image descriptors 116 ms in 118 calls (~1 ms each, 2 per dispatch), table read+parse 28 ms,
  DownloadBufferMemory waits ~6-8%, driver event per fence wait ~4%.
  PASS-0 IMAGE TABLES 12-20 morning (user: "go on with the first-pass image tables"). COMMITTED 1d4b2726 (local).
  Path timers ("[diag] <kind> indirect paths 2s", branch ids in the line; "slow indirect (other linked)") showed
  the cost is NOT the image tables themselves (heap acquire ~0): ONE call per dispatch, image 6 of pass 0, branch
  "dense heap", 1.25 ms = BufferedTableVsharp (ResourceMaterialization.cpp): per call_table_generation it re-read
  the 5.76 MB call table into a FRESH vector (cache = {...}) and built unordered_map<function, vector<pointer>>
  over all rows + sort. FIX: words keep storage; open-addressed set of distinct (function, pointer) pairs, sorted
  pairs, function's pointers = equal_range run (400-650 pairs of 13k-44k rows with a pointer). Cross-check vs the
  old index: same on 3000 dispatches (build img2, check removed). 1.25 -> 0.45-0.5 ms per dispatch (read 0.12 +
  index 0.35 = scan of 360000 rows); pass-0 find 1.3 -> 0.5-0.6 ms. Boots: img1 (timers only) 10.77 fps / cpu
  65.2 / 9.7 us per lookup; img2 11.02 / 64.8 / 9.2; img3 (= commit) 11.27 / 61.4 / 9.2; gpu 55-57 ms/frame.
  Picture correct (img2_bench_091047.png, img3_bench_091854.png). "[diag] call table V# index 2s" = reads/builds.
  LEFT there (small, ~0.4 ms/dispatch = ~1.5% of the thread): the refresh (ShaderCalls.cpp) and this index each
  read + scan the same table once per dispatch (same reader, read_specialization_memory) -> one shared read and
  one scan would save ~0.11 + ~0.25 ms per dispatch. Compare-to-skip costs as much as the scan (0.28 ms).
  PROFILE img3 (wall samples, GPU thread): RunSplitPasses 44% (SplitCensusRead wait 20%, DispatchIndirectPass
  13.5%), DrawAuto 30% (FindModule<0> 20%, PrepareDrawRenderState 19%), MaterializeResources 23%, WalkSrt 10.5%,
  DownloadBufferMemory 11%, MasterSemaphore::Wait 28.6% in all. Census wait now 330-360 ms / 2 s (the largest
  single item; it is GPU backlog, see NON-BLOCKING CENSUS in the ruled-out log before proposing anything).
  FRAME-REPEAT RE-RUN 12-20 ~09:45 (I re-proposed it by mistake; user said measure; boot rep1 = img3 exe with
  KYTY_DIAG_REPEAT=1, idle camera = best case): SAME ANSWER as 12-19. Draw stages per frame: 4312-4376 lookups,
  3354-3411 distinct program+user data, 12-17 repeat the previous frame (0.3%); 3425-3477 (79%) walk the same
  values at another address, 164-178 (4%) get the same resources. Descriptors seen last frame: buffers 71% (37k
  of 53k), images 95%, samplers 100% (5.3-5.5k per frame now; 162k before the sampler heap). Plain compute:
  ~1700 lookups, 323-334 repeat (19%), 241 on unchanged pages, 1370 same values. Pages: 860 read by walks, 150
  also read last frame, 77 of those changed. => per-draw / per-input memo stays DEAD. (rep1 fps 8.35, gpu 81.6:
  diag on + heavier scene, not comparable.)
  DRAW COST NOW (img3, per 2 s of the GPU thread): draw-stage materialize 330 ms in 98k (3.4 us each: walk 160,
  buffers 78 = 1.27 M descriptors, samplers 48, images 21, build 14); plain compute materialize 192 ms in 39k
  (4.9 us each: WALK 170 = 4.3 us per walk with only 9-13 loads, vs 1.6 us per draw walk with 60 loads ->
  per-load cost ~15x higher; suspect synchronized loads of GPU-written pages: "walker check: 150k loads of
  GPU-written pages, synchronized" / DownloadBufferMemory 11% - area with much prior work, lines ~513-960).
  Profile rep1: DrawAuto 23% = PrepareDrawRenderState 15.5% (GetGraphicsPrograms 14.7%: PS 9.8, VS 3.6) +
  ExecutePreparedDraw 8.4%.
  SLOW COMPUTE READS 12-20 ~10:00 (user: "look into the slow compute reads"). COMMITTED 5bbae251 (local).
  MY "15x per load" SUSPICION WAS THE WRONG MECHANISM. "[diag] walker slow loads 2s" (TSC timers, by kind):
  ~150k slow loads / 2 s (other linked 88k, plain compute 62k, DRAWS 0); all but ~1300-1600 are CLEAN (page
  marked, bytes not GPU-written) and cheap: old path ~15-25 ms / 2 s for all of them, new direct read
  (Memory::TryReadCleanBufferBacking, switch file C:/Dev/kyty_slowloadclean_off) 4.6 ms. THE COST = ~185 loads /
  2 s that WAIT ~0.7 ms each = 133 ms / 2 s (6.7% of the GPU thread). Flush causes: walker:flat+desc4|current|
  0xfb3ca6c727da6121 15-18x 72 ms (4-4.8 ms each, ~once per frame, writer in the unsubmitted CB);
  walker:condition|unknown|0x0 45-54x 34 ms (each downloads a 512 KB window; 3 regions 46x each; <5% of those
  pages changed); several walker:flat+desc4|submitted groups ~15 ms each. = the KNOWN genuine dependencies
  (see lines ~800-900: GPU copy for pure flat built, blind speculation RULED OUT (>1 wrong per frame), eager
  submit RULED OUT (no fps change), phase-C GPU-side resolution = the real fix). Do not re-propose those.
  Same-session A/B (2 rounds x 30 s): fps 11.0/11.0 on vs 10.5/12.2 off = noise; picture on/off/on correct
  (clean_on1/off/on2_0951xx.png). Boot slow1: 10.25 fps / cpu 66.5 / gpu 64.0 (heavier scene) / 9.1 us per lookup.
  STRUCTURE (unchanged): thread ~970 ms/s busy of which ~260-300 waiting on the GPU; GPU busy ~600-640 ms/s.
  Sync points (census ~170 ms/s, walker waits ~67 ms/s, downloads) keep CPU and GPU from overlapping.
  NOT YET LOOKED AT: who writes the "unknown" pages the walker:condition loads wait for (marker 0 = no program
  marked them: DMA copy / image write-back?) and whether those loads need a 512 KB download window.
  DRAW LOOK-AHEAD STAGE 2 SIZING 12-20 ~10:10 (user said build it; I SIZED FIRST, NOT BUILT). Same-session
  toggle of the walk-only look-ahead (file C:/Dev/kyty_drawprewalk_on, ab_after6.ps1, absplit5.py, boot pw1):
  on: draw-stage materialize 329 -> 234 ms / 2 s (walk 161 -> 75), 47k of 93k stage lookups used (50%), 0
  bailed; BUT GPU-thread CPU per item (stage lookup or dispatch) 9.08/9.71 us off vs 9.30/9.08 on = NO NET
  GAIN: the scan (ScanDrawWindow: state copies, register packets run twice, GetGraphicsPrograms twice, job
  queue) costs ~95 ms / 2 s, about what the walks save (~2 us per job). Stage 2 adds at most buffers 78 +
  samplers 48 + images 21 + build 14 = 161 ms / 2 s x 50% coverage = ~80 ms, minus hand-off (swap results,
  copy scratch, replay + verify heap acquires, previous-layout fix-up, ~0.5 us/job = ~25 ms) = ~55 ms / 2 s =
  ~2.7% of the thread, for a cross-thread refactor of MaterializeResources. => NOT WORTH IT AS DESIGNED.
  What it would need (audit done, for the record): Scratch(plan) override per thread (Walked* read the plan's
  scratch); per-thread selector_keys/material_keys (the only other mutable plan state, ShaderIR.h:789-791);
  worker read function (ReadShaderGuestMemory returns false off the GPU thread for GPU-range addresses ->
  check the walker's lock-free dirty table, TryReadBacking, else bail); image heap PEEK under a mutex +
  replay/verify of the Acquire on the GPU thread (55k heap acquires per 98k draw lookups, Acquire refreshes
  per draw and is GPU-thread only); sampler group lookup-only under a lock (groups are append-only); the
  three previous-specialization blocks (empty buffer keeps layout, layout memory apply/learn) moved to a
  GPU-thread post-pass. To make ANY look-ahead pay, the scan itself must get cheaper first (not measured in
  parts yet: ScanState copies per window, 10k windows / 2 s; duplicate key building per stage).
  Round 2 of that A/B hit a 1315 ms/s 'thread cpu' outlier (respawn/hitch) - ignore single rounds.
  GPU-SIDE DESCRIPTOR SIZING 12-20 ~10:35 (diag committed ed386edc, "[diag] walker waits by reader 2s"; boots rd1,
  rd2). ALL walker waits are in PLAIN COMPUTE programs, ~once per frame each, at fixed addresses. Gameplay,
  per 2 s (~22 frames), total 145 ms = 7.2% of the GPU thread:
    0x43dae8792ebde7af flat+desc4: 22 waits 70 ms (3.2 ms each); value DIFFERS from the unsynchronized one in
      12 of 22 (e.g. 0xc28bf100 -> 0x8c6122f4); tiny walker (2027 B code, 4 loads) = HALF of all waits.
    0x4aeaa757f8135f95 condition: 46 waits 29 ms; differs 0 of 46.
    0x0f28200e45df66db flat+desc4: 33 waits 15 ms (1199 pending loads); differs 5.
    0x087a0e817346a95d condition: 22 waits 15 ms; differs 15 (0x41 -> 0x51: small counts).
    0xcb9ae72eee6f8215 flat+desc4: 22 waits 5 ms; differs 18 (0xc77 -> 0xc70).
    0xf733f4ddd4c445cc flat+desc4: 22 waits 4.8 ms; differs 0.   0xd18adac417c5bda2: 22 waits 2.9 ms; differs 0.
  => (a) three readers never differ (37 ms / 2 s = 1.8%): per-READER speculation with a later check would be
  right every time seen (the 12-16 "blind speculation ruled out" was over all readers together);
  (b) four readers really change (105 ms = 5.2%): need the value on the GPU (phase C) - start with 0x43da
  alone: dump it (KYTY_DIAG_DUMP_HASH), log its 4 loaded dwords per frame, see what the V# selects.
  Ceiling of the whole item: ~72 ms/s of waiting; the census (~170 ms/s) stays the larger sync point.
  KNOWN FILL VALUES 12-20 ~11:10 (user: "work on resolving descriptors on the GPU"). COMMITTED 7d6332a2 (local).
  0x43da's waited-for bytes = buffer 2's V# (W, 18432 B, stride 4) at struct+0x90 in per-frame memory (two
  alternating addresses 0x118723e5b0 / 0x11872451b0), written by a DMA_DATA FILL WITH AN IMMEDIATE (4 bytes;
  ~1250-1400 such fills / 2 s run on the GPU because the page is GPU-marked; BufferCache::FillBuffer). The
  value is in the packet -> BufferCache::m_known_dwords (fills <= 64 B; dropped by ObtainBuffer(is_written)
  over them and at every m_gpu_modified_ranges.Subtract), KnownGpuDword(), walker slow load uses it. Off +
  check mode: file C:/Dev/kyty_knownfills_off (818 compared, 0 different). Picture on/off/on correct
  (known_on1/off/on2_1107xx.png). Diags: KYTY_DIAG_READER=<hex,...>, "[diag] gpu-timeline copies 2s",
  "[diag] known fill values 2s", "[diag] walker known fills 2s", reader list "written by: shader / mirrorable
  copy / other copy / clean fill / other fill".
  RESULT: 0x43da no longer waits (was 22x 66-70 ms / 2 s) BUT THE WAIT MOVED to the next reader in the frame:
  0xcb9ae72e 4 -> 84 ms / 2 s. Slow-load waits in all: on 152/134 ms vs off 137/139 ms per 2 s = unchanged.
  The wait is the GPU backlog; whoever syncs first after it pays (~3.5 ms per frame). Same-session A/B, 2
  rounds: fps 12.56/11.76 on vs 11.30/11.13 off, thread waiting 267/275 vs 307/292 ms/s (2 rounds = weak).
  CHAIN per frame (all plain compute): 0x43da (fill, FIXED) -> 0xcb9ae72e (reads a COUNT a shader wrote,
  0xc77 -> 0xc70, flat+desc4) -> 0x4aea (condition, shader-written, never differs, 2 per frame) -> 0x087a
  (condition, differs) -> 0x0f28 (shader + small DMA copies "other copy" ~15 B each, 866-979 / 2 s) -> 0xf733
  (was listed fill-written, still waits 25x 7 ms with the path on: check why) -> 0xd18a.
  => total gain needs EVERY one of them off the CPU: next = 0xcb9ae72e: which dword of which V# is the count
  (size field? then bind the buffer at its full extent and give the shader the count by GPU copy), then the
  two condition readers. Also unexplored: DMA copies of ~15 bytes with a CPU-valid source could be mirrored
  like the fills (0 qualified with my strict test: src or dst had pending GPU bytes).
  USER 12-20 ~11:20: "do it for all shaders, but can we generalize that?" -> looking for ONE mechanism.
  THE SIX REMAINING READERS (boot rd5, KYTY_DIAG_READER), all on guest queue q1 (compute):
    0xcb9ae72e: V# built in shader code: base from user data, stride 16, NUM ELEMENTS = load [0x11871ed400]
      (GPU-computed count, changes every frame, 0xbb3..0xd38) of a RW buffer -> binding size needs it.
    0xd18adac4: reads counter block 0x118c5f0000+0x30 (0x43da's RW atomic buffer 4), value 0x42100..0x54100.
    0x4aeaa757 / 0x087a0e81: CONDITION on a field (+0x1c) of a 64-byte record in a 12.4 MB scalar buffer
      0x119765b900 that shaders write sparsely (whole binding marked); 0x4aea's value never differs, 0x087a's
      does (0x41/0x43 -> 0x51 = flag bits a shader set).
    0xf733f4dd: pointer at per-frame struct+0x60 (0x118723e580), same pattern as 0x43da's fill BUT NOT answered
      by the known-fill table (still syncs) - reason not found yet (entry dropped? fill > 64 B? copy?).
    0x0f28200e: ~1300 pending loads / 2 s over many addresses, few wait; values equal the unsynchronized ones.
  => one GPU-driven chain: counters/flags/pointers a compute shader writes, the next dispatch's descriptors use.
  RULED OUT 12-20 ~11:30: "COMPUTE QUEUE FIRST" (GuestGpu picks runnable compute submissions before graphics;
  boot cf1, 3 rounds): walker waits 5.3-6.5 ms/frame either way, fps 12.5/11.3/11.2 off vs 11.5/11.4/11.5 on.
  The backlog in front of the chain is graphics work ALREADY submitted to the one host queue. Code removed.
  Per frame now: census wait 13-19 ms, walker waits ~6 ms, all waits 21-27 ms of ~88 ms.
  TOOLING LESSON 12-20: a boot (qw1, first try) ran the OLD binary because I chained build + boot and the
  build had failed. build_main.ps1 now exits with the build's code; use kyty_tools/build_bench.ps1 -Tag x
  (boots only after a successful build) or run build_main.ps1 alone and read "exit 0" first.
  QUEUE YIELD (built 12-20 ~11:55, COMMITTED 427ce7af as OPT-IN, file C:/Dev/kyty_queueyield_on; default boot yield3 clean):
  SIZING (boot qw1, "[diag] gpu waits by guest queue 2s"): waits while processing GRAPHICS submissions 393 ms /
  2 s (= census, split material dispatches are on q0), 275 ms of it while the compute queue had a ready
  submission; while processing COMPUTE 138 ms (= the walker chain), 125 ms of it with graphics ready.
  => ~400 ms / 2 s (20% of the thread) of waiting looked overlappable.
  MECHANISM: CommandProcessor::DispatchDirect/Indirect arm (SrtWalkerArmYield(QueueYieldPossible())); pipeline
  cache allows it around FindModule<false> of a plain compute program; walker slow load on pending bytes (not
  pointer-use sites) -> BufferCache::YieldFlush (flush, tick) -> walk abandoned (loads return 0),
  MaterializeResources/FindModule/GetProgram return nothing quietly, dispatch skipped, YieldAfterDispatch ->
  SuspendPm4 + Pm4Execution::m_wake_tick -> GuestGpu::ThreadRun: Submission::wake_tick, SubmissionReady(),
  the packet runs again when the tick is done; if nothing else can run the thread waits for the tick.
  RESULT v1 (yield on every pending load; boot yield1, 3 rounds): NO GAIN, slightly slower: fps 10.56/10.90/
  10.81 on vs 12.23/11.13/11.03 off. 250-310 yields / 2 s, 66 ended with nothing else runnable (37 ms).
  The long wait (0xcb9ae72e, 21x ~3.4 ms) did NOT yield: with yields on, the graphics queue is not ready at
  that moment ("compute waits: other ready 2 ms of 120") - the many short yields let q0 run ahead until it is
  empty or blocked on a guest wait. Picture correct, 0 errors.
  v2 (yield only behind a real backlog: YieldFlush false when the tick before the open command buffer is
  done; boot yield2, heavier scene 8.4 fps, 3 rounds): fps 8.36/7.24/8.41 on vs 8.77/8.52/8.08 off = NO GAIN.
  WHY (frame breakdown per state): waiting 339-393 ms/s on vs 407-453 off, but IDLE 97-168 ms/s on vs 18-20
  off -> the same time comes back as an idle GPU thread: heartbeats show "q0=41 blocked q1=29" = the graphics
  queue is blocked on a GUEST wait for the compute queue's work, so it cannot use the time; and what q0 does
  record meanwhile goes onto the ONE host queue ahead of q1's next writer. The sizing's "other queue ready"
  only looked at the front submission at wait start. => RULED OUT as a win with one host queue. Made OPT-IN
  (file C:/Dev/kyty_queueyield_on), kept as the base for per-queue host queues. Do not re-propose "overlap
  the other queue's CPU work with this queue's GPU wait" without a second host queue.
  ALSO SEEN: census wait is the dominant wait: 12-19 ms/frame in the usual scene, 37-48 ms/frame in the heavy
  one (GPU 79 ms/frame) - it is on the graphics queue (q0).
  GPU TIME BY KIND 12-20 ~12:55 (boot gput, file C:/Dev/kyty_gpu_timers_on for 40 s, 10.5 fps with timers;
  GPU busy ~635 ms/s): split passes 1..N 60-76 ms/s (150-186 per 2 s, ~0.8 ms each), split pass 0 9-11,
  material ("other linked") passes 28 ms/s in 14k per 2 s, OTHER COMPUTE 195-210 ms/s in ~40k dispatches per
  2 s (~1900 per frame, ~10 us each): 0xfb3ca6c727da6121 alone 105-107 ms/s in ~8100 per 2 s (26 us each),
  then 0x21b4 9, 0x343f 8, 0x4ee8 8, 0x0f28 6 (8100x). Draws are not timed (0). => the split material passes
  are NO LONGER half of the GPU work (~13%); a third of GPU busy time is small compute dispatches.
  EVERY direct/indirect compute dispatch is fenced: ShaderWriteHazardBarrier (ALL_COMMANDS -> compute, global
  memory barrier) before a writing one and ShaderAccessBarrier (compute -> ALL_COMMANDS) after every one
  (renderCompute.cpp) -> dispatches run one at a time. Already in the split passes: per-workgroup early
  return by fingerprint (split_fingerprint == 2) - do not re-propose.
  PRIOR ART, SAME LICENSE: PaN1C27 fork commit 4ec7d365 "replace per-dispatch global barriers with PM4
  compute sync" (fetched as refs/remotes/pan1c27/main; 573 lines, 13 files): batches compute dispatches,
  barrier only at the guest's CsPartialFlush / sync packets, on address writes, shared memory reuse, an
  indirect-args overlap with a written range, and a flush barrier before non-compute work.
  RULED OUT 12-20 ~13:05 (boot nobar, throwaway switch C:/Dev/kyty_nobarrier_test = no barriers around DIRECT
  dispatches, GPU timers on, with/without/with): other compute 167 / 163 / 192 ms/s, ~10 us per dispatch in
  all three, 0xfb3c 26 us each in all three -> the per-dispatch barriers are NOT what costs (the timer pair
  sits inside them and shows the dispatch's own run time). The switch is still in the working tree
  (uncommitted, remove). 0x0f28 runs 1.5 us per dispatch, so launch overhead is small; 0xfb3c's 26 us is its
  own work -> dump it (KYTY_DIAG_DUMP_HASH works on a normal boot: modules are emitted every boot) + RGA
  (C:/Dev/RDTS/RadeonDeveloperToolSuite-2026-10-02-1872/rga.exe).
  0xfb3c ANATOMY 12-20 ~13:10: INDIRECT dispatch with THREAD COUNTS (52, 1, 1) = ONE wave (so the nobar test,
  direct dispatches only, did not cover it). Dump via kyty_tools/dump_title.ps1 -Hashes <hex> (title boot
  WITHOUT --shader-cache; cached modules show spirv=0 and dump nothing): 4393 lines of SPIR-V, RGA: ISA 18 KB,
  42 VGPRs, LDS 512 B; 16 loops of which 12 are compare-exchange loops = DS_MIN_F32/DS_MAX_F32 on LDS
  (EmitSharedFloatAtomic -> EmitAtomicUpdate -> EmitDsFloatAtomicReplacement, spirvEmitterMemory.cpp) =
  a bounding box over the wave's lanes; the retry count is ~records in lane order (not N), so that loop is
  not obviously the cost - NOT changed.
  Every thread-count indirect dispatch = RecordThreadDimsConversion (helper compute dispatch + ALL_COMMANDS
  barrier before it) + the dispatch + barriers: the GPU runs a one-wave shader with nothing beside it.
  BUILT (testing, boot tdims1): thread counts guest memory holds (no GPU-dirty bytes, not hot) -> group
  counts on the CPU, inline thread counts (address 0, the shader already supports it), DIRECT dispatch; off
  with file C:/Dev/kyty_threaddims_cpu_off; "[diag] thread-count dispatches 2s".
  IDEA NOT BUILT: for DS float min/max when all lanes address one slot: reduce in the wave first, one CAS.
  RESULT tdims1 (on / off / on, GPU timers on): ~20.5k thread-count dispatches per 2 s (~950 per frame!);
  7.7k (37%) have CPU-readable counts -> direct; 12.8k still converted on the GPU. cpu 67.7 / 71.0 / 67.4
  ms/frame, GPU busy 57.1 / 59.9 / 52.3 ms/frame (noisy), fps 10.67 / 10.53 / 10.80. 0xfb3c still 26 us per
  dispatch = its own run time even when direct (one wave running its loops with the rest of the GPU idle).
  Picture correct (tdims_on_132023.png). Next build (tdims2): counts from the known-fill table too +
  "[diag] between compute dispatches 2s" (packet opcodes and event types between two dispatches) to see
  whether the guest syncs between them (needed to judge barrier batching a la PaN1C27 4ec7d365).
  COMMITTED cd6c44cc (local): direct dispatch for CPU-readable thread counts (+ counts from known fills: 0 hits).
  BETWEEN COMPUTE DISPATCHES (boot tdims2, per 2 s): 22k "direct after 76" + 21.4k "indirect after 76" (only
  SET_SH_REG between them = NO guest sync), ~5k "direct after 46 58 76 events 7" + 0.5k indirect likewise
  (EVENT_WRITE CS_PARTIAL_FLUSH + ACQUIRE_MEM = the guest's own sync), rest small. => the guest runs batches
  of ~8-9 dispatches without sync; we fence EVERY dispatch (full drain each: a compute -> anything barrier
  is a CS partial flush on AMD). 0xd5009f68 and 0xfb3c both run ~8100x per 2 s (pairs per object: 0xd500
  writes the struct incl. the thread counts 0xfb3c is dispatched with -> those counts are genuinely
  GPU-written; 13k of 21k thread-count dispatches still go through the GPU conversion helper).
  NEXT (the main GPU lever found today, not built): barriers only where needed, a la PaN1C27 4ec7d365 (same
  license, port with attribution): plain compute dispatches of one command buffer form a batch without
  barriers; sync barrier (compute -> compute|indirect) at the guest's CS_PARTIAL_FLUSH / ACQUIRE_MEM, when a
  dispatch reads or writes a range the batch wrote (or writes one it read), on address writes / shared
  memory, when indirect args overlap a batch-written range; flush barrier (compute -> ALL_COMMANDS) before
  any other recorded work and at submit (hook CommandScheduler::Current()/Submit with an "inside a plain
  dispatch" scope flag); split/linked dispatches keep their barriers. The GPU thread-count helper is a
  drain per dispatch by itself (helper write -> indirect read) - needs its own answer (a direct dispatch
  with a safe upper bound of groups + the shader's own thread masking, if that masking is by global thread
  id; unverified). Expected: other compute ~190 ms/s of ~630 GPU busy could shrink severalfold.
  COMPUTE BATCH BUILT 12-20 ~13:40 (user: "build the barrier change, then the second queue"; COMMITTED eeae3468,
  default ON; off: file C:/Dev/kyty_computebatch_off). Timer-free A/B (boot batch2, 3 rounds): fps 11.46/11.46/
  11.70 on vs 11.30/11.13/11.16 off (+3%), GPU busy 52.1/54.1/51.4 vs 54.6/57.2/54.9 ms/frame (-5.5%): shaderResourceBarrier.cpp ComputeBatch (ranges
  read/written, ComputeBatchDispatch / Sync / Close, ComputeBatchScope), render.h CommandBuffer::Handle()
  closes an open batch unless in scope (g_compute_batch_close_due), BeginRendering and Submit close it,
  guest CsPartialFlush -> ComputeBatchSync; renderCompute.cpp ComputeBatchAccesses (plain programs only: no
  function code / split, no images, image heap, GDS, address writes, LDS storage, shared memory, ray query;
  uses_dma = reads anything; indirect only when the counts were worked out on the CPU).
  RESULT batch1 (on / off / on, GPU timers on): 30.6k dispatches per 2 s in 3.1k batches (9.9 each) BUT
  11.3k conflict barriers + 4.0-4.3k guest-sync barriers inside -> ~1.65 dispatches per barrier. GPU busy
  55.5 / 60.5 / 56.2 ms per frame (-8%), fps 10.62 / 10.37 / 10.58, per-dispatch timer values unchanged
  (0xfb3c 26 us), 0 errors, picture correct (batch_on_135023.png). The batches are closed ~3.1k times per
  2 s, mostly by the ~2300 command-buffer submits per second (one per guest submission + periodic).
  WHY NOT MORE: the guest order is writer, reader, writer, reader (0xd500(k) writes the struct 0xfb3c(k)
  reads) -> a barrier between every pair; a Vulkan barrier is global. NEXT IDEA (not built): defer the
  batch's dispatches and replay them by dependency level ("waves": all writers, ONE barrier, all readers)
  - needs each batched dispatch captured as a replayable record (pipeline, descriptor sets, push constants,
  counts) instead of recorded on the spot; cf. PegasusVI's frame graph (idea only). Would let n one-wave
  shaders run side by side: 0xfb3c ~100 ms/s -> a fraction.
  REPLAY BY LEVEL - RULED OUT, DANGEROUS (2026-12-20 ~14:15; user: "build the replay-by-level step"): built
  (batched dispatches captured as records via CommitBindings(capture), levels from range dependencies,
  replay at batch close with one barrier between levels; switch C:/Dev/kyty_computedefer_off). Test boot
  defer1: fine through title and menus, then "vkQueueSubmit failed: ErrorDeviceLost, tick=489167" during the
  LEVEL LOAD (14:16) and THE WHOLE PC FROZE - the user had to HARD REBOOT (Kernel-Power 41, no display-driver
  event logged). And it promised little: 23.6-25.1k dispatches per 2 s replayed in 13.3-14.1k levels = 1.8
  dispatches per level, the same as the barriers before - the dependency chains are long (every dispatch
  of the chain touches shared ranges, e.g. the atomic counter blocks). Cause of the hang not found (an
  untracked dependency or a recorder that does not go through CommandBuffer::Handle(); reordering turns a
  missed case from a missing barrier into wrong inputs, and garbage counts hang this GPU - see the 0x7827
  history). REVERTED from the working tree; diff kept at kyty_tools/patches/
  replay_by_level_2026-12-20_HANGS_GPU.diff, binary exe/defer1_HANGS_GPU.exe (do not run), log
  bench_log_defer1_devicelost.txt. The installed emulator was rebuilt from HEAD eeae3468 (14:23).
  DO NOT re-propose reordering GPU work. LESSON: a GPU hang here can take the whole machine down; for any
  change that alters WHAT the GPU executes (not just barriers), say so before the boot and prefer a title-
  only boot first.
  SECOND HOST QUEUE - SIZING + DESIGN (2026-12-20 ~14:40; user: "start on the second queue"). Diag 6841391b
  "[diag] gpu busy by guest queue 2s" (boot q2size, unchanged GPU behaviour): GPU busy 611 ms/s = graphics
  queue 336 ms/s (~1160 command buffers/s) + COMPUTE QUEUE 275 ms/s (~930 buffers/s) = 45% of GPU busy time is
  the guest compute queue's work, serialized behind/among graphics. On the console the two run side by side.
  => potential: GPU wall time per frame up to ~-45% (63 -> ~35-45 ms) IF the compute work can overlap; that
  also shortens the census wait (graphics backlog no longer holds compute buffers). This is the largest GPU
  lever found. Card: queue family 0 (graphics|compute|transfer|sparse) has 8 queues, family 1 (compute|
  transfer|sparse) 8 -> a second queue of family 0 needs no ownership transfers.
  FACTS: command buffers are homogeneous per guest queue (BufferFlush after every guest submission).
  Single-timeline users: bufferCache.cpp (22 CurrentTick, 19 Wait/IsFree), commandScheduler, renderCompute,
  renderContext, resolveCache, descriptorHeap, imageHeap, streamBuffer, rayTracing, occlusionQueries,
  textureCache, swapchain.
  DESIGN (staged, each stage behind a switch, title-only boot first, tell the user before each risky boot):
   Stage 1 = plumbing, fully serialized: second vk queue; command buffers recorded for guest queue 1 are
    submitted to it; one logical tick sequence stays; two timeline semaphores (one per host queue) inside
    MasterSemaphore, IsFree(T)/Wait(T) = both queues done with all their ticks <= T; EVERY buffer waits for
    the previous tick of the other queue (semaphore wait in vkQueueSubmit) -> same order as today, no gain,
    validates submit/wait/fence code. Other users of graphics.queue: side copies (bufferCache 1510),
    sparse binds (streamBuffer 276/323), clock probe (commandScheduler 146), swapchain present.
   Stage 2 = relax for the safest class only: a compute-queue buffer made ONLY of "batchable" plain
    dispatches (exact read/write ranges known: ComputeBatchAccesses) need not wait for unfinished graphics
    ticks whose registered modifications (written bindings via ObtainBuffer(is_written), uploads, copies,
    fills) do not intersect its ranges; any binder (ObtainBuffer) of a range an unfinished compute buffer
    wrote waits for it; shaders with device-address reads wait for all; structural buffer-cache changes
    (create/merge/delete, BDA page table), downloads, readbacks, labels, present = full join of both queues.
    Needs a registry: unfinished tick -> owner + modified ranges.
   Stage 3 = widen (images by last-touch tick, graphics-side independence).
  RISK: every missed dependency is a race -> wrong inputs -> possible GPU hang -> the whole PC can freeze
  (see REPLAY BY LEVEL).
  STAGE 1 BUILT 12-20 ~14:50 (user: "build and boot stage 1"; opt-in file C:/Dev/kyty_queue2_on; COMMITTED
  8d4706e8; gameplay test queue2game clean: 0 errors, 0 stuck, picture correct, fps neutral within noise): GraphicContext::compute_queue (queue 1 of the family, device created with 2
  queues), CommandScheduler::Submit routes buffers recorded while a guest compute queue is processed
  (DiagCurrentGuestQueue() > 0, GPU thread only) to it; a buffer that follows one on the other queue waits
  for tick - 1 on the ONE timeline semaphore (ticks still complete in order). Simpler than planned: no
  second timeline needed while everything is chained.
  BUG FOUND + FIXED: the "last queue" flag was a function static, but Submit runs for MORE THAN ONE
  scheduler/timeline (a second tick sequence ~2.3k showed up in the submit ring) -> the main one skipped
  a wait -> tick N+1 signalled before N -> GPU thread stuck forever in MasterSemaphore::Wait (emulator
  hang, PC fine). Now CommandScheduler::m_last_on_compute. Diags added: "[diag] STUCK waiting for host tick"
  (+ "last submissions" ring), heartbeat prints host ticks submitted/done, "[diag] host queues 2s".
  STAGE 2 NEEDS (not built): completion out of tick order -> the single timeline semaphore no longer works
  (a lower value cannot be signalled after a higher one): one timeline semaphore per host queue + a map
  tick -> queue so IsFree(T)/Wait(T) mean "both queues finished everything <= T"; then the registry of
  unfinished ticks' modified ranges and the per-buffer decision "this compute buffer need not wait".
  STAGE 2 SIZING (2026-12-20 ~16:00; user: "build stage 2"; MEASURE-ONLY bookkeeping COMMITTED 0839d9bb; no
  ordering changed): g_cb_plain_watch / CommandBufferHook (render.h Handle()), CommandBufferPlainScope,
  NoteCacheModification registry, "[diag] queue2 sizing 2s", reasons with file C:/Dev/kyty_queue2_reasons
  (boots q2size2/3/4, ab_after18.ps1). RESULT: of ~1870 compute command buffers per 2 s NONE holds only
  batched dispatches + uploads. Sets of other work per buffer: 39.4% label write (RELEASE_MEM 0x49) only;
  21.1% only "after a batched dispatch" (StampWrites -> readback record of what it wrote); 10.4% only
  thread-count conversion on the GPU; 6.7% after-batched + dispatch preparation; 5.0% label + dispatch not
  batchable; 4.6% dispatch preparation only; 2.9% guest wait (0x93); rest mixes with DMA copies.
  Containing each kind: label write 50%, after batched 30%, GPU count conversion 17%, dispatch preparation
  15%, not batchable 10%, DMA 4%, guest wait 3%.
  => stage 2 "safest class only" yields NOTHING. To overlap anything, label writes and the post-dispatch
  readback records must be proven independent of pending graphics work first (then 62% of the buffers
  qualify; + preparation 73%; + GPU count conversion 86%) - and those are the operations tied to
  completion order (deferred operations by tick, readback publish sequence, honest labels). Not built.
  NOT MEASURED: which of those buffers carry the 275 ms/s of GPU time (label-only buffers carry ~none).
  CORRECTION (2026-12-20 ~16:25): the "NONE holds plain work" result above was MY WATCH'S BUG:
  CommandBuffer::End() took the handle through Handle(), so every buffer counted as "other work" (and the
  "label write only 39%" / "after a batched dispatch 21%" sets were that artifact). Fixed (End() uses m_buffer).
  CORRECTED SIZING (boots q2time2/q2time3, ~2150 compute buffers per 2 s): 1118 with other work (52%), 666
  WITHOUT ANY DISPATCH (31%; ~600 of them record NOTHING: the guest submission is a lone RELEASE_MEM 0x49
  label write), 162 plain but reading anywhere, 162 plain with no graphics work pending, 40 plain +
  independent (1.9%), 0 overlapping. => stage 2 for plain buffers = ~2% of the buffers. Not worth building.
  GPU time by kind of compute buffer (ms/s of ~244): recording nothing 82 (34%, 608 buffers/2 s); batched
  dispatches only 44; + GPU thread-count conversion 29; + dispatch preparation 23; + label write (real:
  RecordReadback/RecordLazyScan copies) 12 + 10; rest small.
  *** PER-SUBMISSION COST (new, boot q2time3): a compute buffer that records NOTHING takes 183-310 us
  (avg ~250) between its begin (eNone) and end (eAllCommands) stamps; 99% begin after the buffer before
  them ended, GPU idle ~140-160 us before. Buffers WITH work average 257 us (graphics, 1350/s) and 285 us
  (compute, 1080/s). So "GPU busy ~600 ms/s" is mostly ~2400 submissions/s x ~250 us, NOT rendering work.
  Frame check: ~208 buffers/frame x ~400 us (250 + 150 gap) = 83 ms = the frame time at 11.6 fps.
  OPEN: is the 250 us real occupancy, a wake-up latency of an idle GPU, or the latency of the end-of-pipe
  stamp? Switch C:/Dev/kyty_endstamp_top (end stamp with eNone) answers the stamp part.
  CONSEQUENCE: fewer submissions is the lever (matches PegasusVI's coalescing note; "GPU cost per
  submission unmeasured" is now measured). STEP 1 BUILT (opt-in C:/Dev/kyty_skipempty_on, exe skip1):
  CommandBuffer::m_recorded (set in Handle()), CommandScheduler::FlushIfRecorded() at the end of a guest
  submission (CommandProcessor::BufferFlush) skips the submit when nothing was recorded and no operation
  waits for the open tick; ReleaseMem's label/interrupt operations use DeferLabelOperation -> tagged with
  tick-1 while the open buffer holds nothing. "[diag] end-of-submission flushes 2s". Test: ab_after19.ps1.
  RESULTS 2026-12-20 ~17:15 (COMMITTED 1aa9f61b, local): SKIP EMPTY SUBMISSIONS now DEFAULT ON (off: file
  C:/Dev/kyty_skipempty_off). Gameplay same-session A/B 4 rounds: off 11.25/11.24/11.27/10.56 fps, on
  12.66/11.67/11.23/12.85 (noisy, 0..+20%; GPU ms/frame lower 4 of 4; buffers/frame 203-218 -> 131-148);
  title 17.3/17.4 -> 17.6/17.9 (buffers 151 -> 94/frame). 0 errors, 0 stuck, picture unchanged.
  "250 us PER SUBMISSION" IS NOT A REMOVABLE COST: removing 38% of the title's submissions left "GPU busy
  ms/s" unchanged (685 -> 687); the end-stamp experiment (both stamps eNone) still shows ~300 us in an
  empty buffer. Do not size anything from "empty buffer = 250 us".
  GPU CLOCK CHECK (ab_after20.ps1; gpuclock set 1900 for 25 s, restored 2850): 11.05 fps -> 9.95 (-10%) for
  -33% clock; GPU ms/frame 57 -> 70; waiting 280 -> 361 ms/s. => GPU speed is NOT the main limit (user
  guessed so: GPU usage far from 100%); it matters through the round-trip waits only.
  CPU TIME BY GUEST QUEUE ("[diag] gpu thread by guest queue 2s", boot cpuq1, gameplay): thread 970 ms/s on
  the CPU (waits spin, so they count): graphics 697 ms/s (469 working + 228 waiting, ~700 submissions/s),
  compute 252 ms/s (187 + 65, ~570/s), outside submissions 20. => thread split ceiling ~+39% (970/697) if
  the queues were independent; yield test (427ce7af) says graphics often waits for compute results.
  SECOND QUEUE PARKED (stage 1 opt-in stays; stage 2 = ~2% of buffers, not built). PROPOSED NEXT (asked
  user 17:15): offline two-thread replay of a per-submission trace (queue, duration, wait part, blocked on
  the other queue's progress) to get the REAL gain of a thread split before building it; if < ~20% go back
  to the graphics queue's own CPU work (~41 ms/frame).
  THREAD-SPLIT SIZING BY TRACE REPLAY (2026-12-20 ~17:50; user: "measure, then start the split if it gains";
  diag COMMITTED a5c838f2): trace = file C:/Dev/kyty_trace_on -> C:/Dev/kyty_trace_queues.txt (S per Process()
  call, K commands, L label issued, D deferred op ran, W written, R every wait_reg_mem incl. passed ones);
  tools kyty_tools/replay_sim.py (+ replay_two_threads.py, replay_overlap.py), traces trace_queues_1/2.txt,
  ab_after22.ps1. FACTS from 42 s of gameplay (~10.3 fps):
  * The guest enqueues a whole frame's submissions in a burst right after the previous frame ends (queue
    latency grows 0 -> ~75 ms over the frame); the GPU thread then works ~85 ms through ~100 real
    submissions. The guest is never the limit.
  * graphics 702 ms/s (212-292 waiting for the GPU; 11 calls/s wait >= 10 ms = 194 ms/s, the census),
    compute 242 ms/s (51-58 waiting), commands 19-21 ms/s. Compute work is in a few 4-12 ms submissions/frame.
  * Queues are tightly coupled: of 50.4k wait_reg_mem that pass at once in 42 s, 12.3k (~290/s, ~26/frame)
    were satisfied by a label the OTHER queue wrote; compute also blocks ~1100x on labels not written by a
    traced packet. ~20,000 deferred label operations per second (issue -> tick done: median 0.83 ms).
  * REPLAY: two fully independent threads (one per guest queue): +27% (+31% before the passed-wait
    dependencies were traced). ONE thread, graphics first, compute inside graphics' GPU waits: +3.5%
    (greedy in recorded order: +2.7%). => a split with ONE renderer lock (released in GPU waits) is worth
    only that few %: nearly all of both queues' work is inside the shared caches (buffer/texture/pipeline,
    one command buffer). The +27% needs CONCURRENT caches + two recorders = multi-week, GPU-order risk.
    NOT STARTED; asked the user. Do not re-propose "one thread overlaps compute with graphics waits" or a
    big-lock split: sized at +3-4%.
  * ALSO SEEN (not new, see readback redesign 12-16): "[diag] readback 2s" = ~1.6 GB copied GPU->staging and
    ~1.3 GB published per 2 s (~550 batches/s). Restricting it was tried (phase 3 / 3b: slower). Any new
    idea there needs its own sizing first.
  *** DIAG BUG FOUND + FIXED 2026-12-20 ~18:15 (uncommitted at the time of writing): the per-buffer frame
  diag (DiagFrameCollect) read a slot's stamps BEFORE the buffer had run: until the buffer's reset command
  executes, the slot still reports the stamps of the buffer that used it 4096 submissions earlier. TOTAL "GPU
  busy ms/s" stayed right (delayed ~1.7 s); EVERY PER-BUFFER ATTRIBUTION WAS RANDOM: "GPU busy by guest queue
  336 vs 275 ms/s (45% compute)", "GPU time of compute buffers by what they hold", "an empty buffer spans
  250 us". ALL WRONG - do not use them. Fix: a slot is read only when its host tick is done (f.tick/f.master).
  (The per-dispatch GPU timers in renderCompute.cpp use a host reset: "GPU TIME BY KIND" is unaffected.)
  CORRECTED (boot waitlat3, heavier scene 8.5 fps, GPU busy ~740 ms/s): graphics-queue buffers 540-552 ms/s
  (74%), compute 190 ms/s (26%); empty buffers 0 us.
  WAIT ANATOMY ("[diag] wait anatomy 2s", same boot): waits 430-447 ms/s in ~140 waits/s: GPU still on work
  QUEUED IN FRONT of the awaited buffer 356-381 ms/s (84%), on the awaited buffer 38-43 (9%), from its end
  stamp to the wait's return 27-35 ms/s (median 170-360 us per wait; within the clock offset's error, so
  the wake-up path is NOT a lever). => the waits are GPU backlog = GPU throughput. With the clock test
  (-33% clock -> -10% fps) this says: fps sensitivity to GPU cost = the wait share (25-45% of the thread).
  PROFILE BY GUEST QUEUE (sampler_only.exe SAMPLER_ONLY=ProcessGraphicsQueue / ProcessComputeQueue, wrappers
  in GuestGpu; kyty_tools/profile_queue.ps1, profile_gq_graphics.txt / _compute.txt), graphics queue = 100%:
  RunSplitPasses 45.8% (SplitCensusRead 28.1% = the wait, DispatchIndirectPass 10.4%), DrawAuto 38.5%
  (PrepareDrawRenderState 25.1%: GetGraphicsPrograms 23.6% = PS 16.7 + VS 6.2; ExecutePreparedDraw 14.9%:
  RebindBuffers 5.5, PrepareBindings 4.2, CommitBindings 2.9), MaterializeResources 28.2% in all (self 6.9,
  walker JIT 11.3), MasterSemaphore::Wait 31%, ProcessCommands inside waits 7.6%, SubmitPeriodically 3.9%,
  NtProtectVirtualMemory 3.2%. Compute queue (small sample): RebindBuffers->ObtainBuffer 25%,
  NtProtectVirtualMemory 10.6%, DiagNoteGpuWrite 6.9%, StampWrites 6.1%, ProcessCommands 15%.
  NEXT (running, boot rp1): "[diag] render passes 2s" = render passes begun per draw request and who ends
  the open pass (never measured before) - the GPU needs 55-80 ms for a frame, far above what this card
  should need, so how we drive it (pass restarts, barriers) is the suspect.
  COMMITTED b6cd453b (local, 2026-12-20 ~19:10): the frame-diag fix, wait anatomy, per-queue profile frames,
  render-pass + image-transition diags, and two OPT-IN changes (below).
  RENDER PASS RESTARTS - MEASURED, NOT THE COST (do not re-propose): the game changes render state only
  ~2-4x/frame, we begin ~350-400 passes/frame for ~2000-2300 draws. Enders per 2 s: Image::Transit 4.4-6.8k,
  CommandBuffer::End ~500-750, DispatchDirectPass ~600-730, ClearImage 360-500, DownloadBufferMemory ~300,
  RecordReadback ~200. Transitions ~17k/s in all; the ones ending passes: R32G32Uint 1664x936 storage image
  General->General access 60->60 (the "repeated write" rule: a written image gets a barrier before every
  further use) 4.2k of 18k per 2 s, R32Uint 208x117 L16 ~700, main depth D32S8 1664x936 flipping between
  DepthAttachmentStencilReadOnly / DepthStencilReadOnly / DepthReadOnlyStencilAttachment ~500 (layout chosen
  per draw from its write enables, depth_attachment_layout()).
  BUILT + TESTED, both OPT-IN: C:/Dev/kyty_depthlayout_on (depth_attachment_layout_stable: writable unless
  sampled) and C:/Dev/kyty_storagepass_on (Image::Transit: no barrier for an unchanged storage image while a
  pass is open and no pass ended since the image's last check: m_pass_serial vs g_render_pass_ends).
  RESULT: title passes begun 11.0k -> 3.3k per 2 s, 35k barriers left out, GPU 41 -> 39 ms/frame, fps
  14.2 -> 14.5/13.0; GAMEPLAY 3 rounds both together: passes 8.4k -> 4.7k per 2 s, 8k barriers left out, fps
  10.22/11.29/10.18 off vs 10.49/10.00/10.70 on, GPU 53.6 vs 54.0 ms/frame = NO CHANGE. Picture correct,
  0 errors. => pass restarts / these barriers are cheap on this GPU+driver. Left opt-in.
  NOTE: the kinds diag ("image transitions" with file C:/Dev/kyty_diag_transitions) costs a formatted key per
  transition (title 18 -> 11 fps): never leave it on for timing.
  STILL TRUE (checked again 12-20 evening, do not re-propose): "trust the guest's sync, drop the conflict
  barriers between compute dispatches" is NOT safe - 0xd500 writes on the GPU the thread counts 0xfb3c is
  dispatched with, with no guest sync between them, so the console orders them implicitly; and the nobar
  test showed the barriers are not the cost anyway (each tiny dispatch's own run time is).
  GPU TIME STILL UNEXPLAINED: draws. Compute kinds are timed (~260-350 ms/s of ~580); the draws' ~230-320
  ms/s have never been split (the draw timer needs host query reset, which follows the occlusion-query
  config and would change device features = full driver pipeline recompile). CANDIDATE NEXT: time draws by
  pixel shader with pairs reset IN THE BUFFER before each render pass begins (no feature change).
  GPU TIME, FULL SPLIT (2026-12-20 ~19:20, boot drawt1, timers on, ~10 fps, GPU busy ~590 ms/s; COMMITTED
  65989bab): the draw timer now works without host query reset (DiagGpuDrawTimerArm resets 64 pairs in the
  buffer before each render pass; "[diag] draws by pixel shader"). Per second: DRAWS 128 ms (39k timed draws
  per 2 s, 6.5 us each, ~300 pixel shaders, NO dominant one: top 5 ms/s; costliest per draw 0x7abd 315 us x
  15, 0xe0e3 131 us x 72), OTHER COMPUTE 172 ms (33k dispatches per 2 s), SPLIT PASSES 1..N 104 ms (197 per
  2 s, ~1.05 ms each), material passes 23, split pass 0 11 => 438 timed; ~150 ms/s untimed (copies, uploads,
  ~0.8 GB/s readback copies, clears, barriers, timer overhead).
  => draws are only ~22% of the GPU's time. Compute is ~53%.
  THE OUTLIER: 0xfb3ca6c727da6121 = 86 ms/s (6.6k dispatches per 2 s x 26.1 us) = HALF of "other compute"
  and ~15% of ALL GPU time; every other small dispatch costs 0.6-10 us (0xd500 0.6, 0x0f28 1.4, 0x4aea 3.5,
  0x21b4 7.7, 0x2c54 9.7). It is one wave of 52 threads. SPIR-V (scratchpad rga_fb3c/fb3c.spvasm, 4393
  lines, ISA 18 KB): 4 guest loops (lines 800, 929, 1445, 2297; the 4th has an OpAtomicISub + memory barrier
  and an OpAtomicLoad of a 64-bit Device-scope value inside) + 12 compare-exchange loops (LDS float min/max,
  each with an OpMemoryBarrier per iteration), 21 OpGroupNonUniformAny. WHICH loop eats the 26 us is NOT
  KNOWN (needs per-loop iteration counts on the GPU, e.g. a translator diag that counts loop headers for
  one program hash). PROPOSED NEXT (asked user ~19:25): find and cut that.
  0xfb3c: "REDUCE THE WAVE FIRST" BUILT AND RULED OUT (2026-12-20 ~19:45; user said go after the shader):
  EmitDsFloatAtomicWaveReduce (subgroup AllEqual on the slot index + all values ordinary -> UMin/UMax of the
  order key, one elected lane does the compare-exchange; exact by argument, old signaling NaN and NaN /
  denormal sources left to the per-lane loop). Title + gameplay clean, picture correct, but 0xfb3c 28.3 us
  per dispatch vs 26.1 before = NO GAIN (slightly worse). REVERTED, never committed; patch kept:
  kyty_tools/patches/ds_float_wave_reduce_2026-12-20_no_gain.diff. Installed exe rebuilt from HEAD 65989bab.
  WHY (read the SPIR-V again): guest loop 4 (fb3c.spvasm lines 2297-3483) is a work loop: each iteration
  takes the next item with an OpAtomicISub on a storage buffer, loads a 64-bit entry, and updates SIX LDS
  min/max slots whose index is per lane (24 * a per-item id + component), so the lanes mostly address
  DIFFERENT slots: no contention to remove, the fast path is not taken. The 26 us is iterations x a body of
  ~1200 SPIR-V lines with dependent buffer atomics/loads = a lone wave bound by memory latency; the other
  six compare-exchange sequences (3765-4183) are a tail after the loop. NOT measured: the iteration count.
  REMAINING IDEAS FOR IT (small, not built): skip the compare-exchange when the rule keeps the old value;
  hoist the source's classification out of the retry loop. Expect at most ~20-30% of its time.
  THE STRUCTURAL READING (not a new measurement): ~170-180 ms/s of "GPU busy" is this kind of tiny serial
  compute during which the GPU is almost idle; the console runs it on the compute queue BESIDE the graphics
  work. Here one host queue lines it up with everything else. Only real overlap of compute-queue buffers
  with graphics buffers (second host queue stage 2) removes that - parked: sizing said 2% of compute
  buffers are plain + independent under the safe rule; 52% hold other work whose independence would have
  to be proven (GPU count conversion, downloads, readback copies).
  OVERLAP M1 RESULTS (2026-12-20 ~20:30, measure-only, file C:/Dev/kyty_overlap_measure, boots ovm2/ovm3/
  behind1; UNCOMMITTED at the time of writing; tools kyty_tools/overlap_report.py, ab_after28.ps1):
  registry in shaderResourceBarrier.cpp (OverlapNoteBuffer/Anywhere/ReadsEverything/Image/Shared/
  ImmediateLabel, OverlapSizing): flat arrays, 64 KiB blocks + 16 MiB superblocks below 2^37 (the first
  version with unordered_map and 4096-block loops ran at 2 fps - useless). Hooks: RebindBuffers (every bound
  range + has_address_writes), ObtainBuffer, NoteCacheModification (writes), RecordReadback, RecordLazyScan
  (reads everything written), DownloadBufferMemory, CopyBuffer/FillBuffer, Image::GetBarriers, dispatches
  (shared: split or linked dispatch, GDS, image heap, shared memory buffer). RULE ADOPTED: a shader READING
  by address is NOT a conflict (console argument: what the game submits to one queue without waiting for
  the other is independent; labels are honest) - with the strict rule nearly everything depended on "the
  other queue reads by address". Immediate (dishonest) end-of-pipe labels on the graphics queue: 0 per 2 s.
  PER 2 s: graphics buffers 1862: nothing pending on the compute queue 69%, shared 12%, independent 6% (+1%
  older only), dependent on the newest 12% (ranges the compute queue wrote 129, images 61, write-tracking
  scan 43); 82% of graphics buffers hold undeclared recorders (draw paths are not declared yet).
  compute buffers 1622: nothing pending 56%, shared 27% (split or linked dispatch 351, GDS 72, image heap
  24), independent 6%, dependent on the newest 9% (large ranges graphics reads 55+15, write-tracking scan
  44, images 24, outside the tracked space 24), undeclared recorder 1% (opcode 58).
  TIME AT STAKE ("[diag] behind the other queue 2s"): graphics buffers stood ready behind compute work
  92 ms/s, compute buffers behind graphics work 137 ms/s (~110 buffers/s each) = ~230 ms/s upper bound;
  waits 265 ms/s of which GPU on work queued in front 198. About a third of the pending cases qualify now.
  M2 CODE WRITTEN (same working tree): MasterSemaphore two lanes (EnableSecondLane, BeginSubmit(lane),
  LastPendingTick, Refresh = min over lanes, Wait on both lanes), Submit: files C:/Dev/kyty_queue2_on +
  C:/Dev/kyty_queue2_lanes -> a buffer waits for the other lane's newest pending tick (same order as stage
  1). Test script ab_after29.ps1. NEXT: M3 = compute buffers (then graphics) use the computed dependency.
  OVERLAP M2 + M3(compute) BUILT, TESTED, COMMITTED 1baa8558 (local, 2026-12-20 ~21:15), ALL OPT-IN:
  files C:/Dev/kyty_queue2_on + kyty_queue2_lanes (two timelines, order unchanged) + kyty_queue2_overlap
  (compute buffers wait for their computed dependency; first 4 s after the switch appears keep full order).
  BUG FOUND BY THE TITLE TEST (fixed): MasterSemaphore::Wait in two-lane mode returned at once for a tick
  whose buffer was not submitted yet (the priority thread waits for the OPEN buffer's tick) -> labels reached
  the game early, the game stopped flipping (no GPU problem). Now it waits on a condition variable until the
  tick has been given out (BeginSubmit notifies).
  RESULTS: M2 title 17.3 vs 17.3-17.7 fps, gameplay clean (0 errors, 0 stuck). M3 title: ~1000 of ~1900
  compute buffers per 2 s wait for less than the newest graphics buffer, GPU 58 -> 54 ms/frame, fps equal,
  picture correct. M3 GAMEPLAY: 0 errors, picture correct, fps 11.32/11.28 off vs 11.00/9.67 on (second
  on-round had a hitch) = NO GAIN YET; only 88-163 compute buffers per 2 s wait for less; "behind the
  other queue": compute behind graphics 140/156 -> 114/136 ms/s, graphics behind compute ~100 unchanged.
  NEXT (running: boot ovcat1 = "[diag] behind the other queue, ... by overlap category"): which reason holds
  the remaining ~130 + ~100 ms/s: shared (split or linked dispatch ~350 buffers per 2 s, GDS ~70), real
  dependencies (large ranges graphics reads, write-tracking scan, images), or the graphics direction
  (graphics buffers are never declared: draw paths would have to be). Then open up the biggest one.
  OVERLAP: WHERE THE QUEUEING TIME SITS (2026-12-20 ~21:30, boots ovcat1/ovcat2, kyty_tools/
  overlap_categories.py; tracking now block-exact up to 16 MiB + a per-buffer repeat memo; HEAD 114994ad):
  COMPUTE buffers behind graphics 156 ms/s: 112 ms/s (71%) in only ~10 buffers/s = "a large range the other
  queue reads" = the compute buffer writes a range inside a >16 MiB range a pending graphics draw has BOUND
  FOR READING (a heap binding; block-exact tracking did not change it: 114 -> 112); independent 12;
  outside the tracked space (>= 2^37) 10; write-tracking scan 10; image heap 8; GDS 2.
  GRAPHICS buffers behind compute 107 ms/s: 83 ms/s (77%) in ~34 buffers/s "independent by tracking but
  undeclared" (draw recorders are not declared); image heap 9; scan 6; split or linked dispatch 4; images 3.
  !!! HOLE FOUND BY REASONING in the committed opt-in overlap (1baa8558, file kyty_queue2_overlap) - DO NOT
  TRUST IT YET: a compute shader that reads BY ADDRESS relies on uploads (CPU-written pages copied into the
  cache buffers) that a PENDING graphics buffer recorded (its own BDA sync then finds the pages clean and
  records nothing). The rule "reading by address is no conflict" lets it run before that upload = stale
  data. The console argument covers guest-level accesses (shader vs shader), NOT the emulator's own data
  movement. CORRECT MODEL: (a) shader accesses, bound or by address: no cross-queue conflict (guest's
  business; labels honest; frames serialized by honest completion); (b) EMULATOR data movement must be
  ordered: uploads (emulator writes) before any other-lane reader of those pages incl. by-address readers;
  merge / readback / download copies (emulator reads) after other-lane writers of the range incl.
  by-address writers; image layout state; shared internals.
  NEXT STEPS (in order): 1. close the hole: track each lane's newest pending upload; a by-address reader
  depends on the other lane's (measure how much independence that costs). 2. If it costs most of it:
  re-upload in the reader's own buffer instead of waiting (pages whose last upload is pending on the other
  lane), which makes uploads lane-independent. 3. Treat bound read ranges as guest-level (model (a)): the
  112 ms/s category goes away without finer tracking. 4. Declare the draw recorders so graphics buffers may
  skip waits (83 ms/s). Each step: measure-only first, then title, then gameplay.
  OVERLAP MODEL 2 (COMMITTED f68d4420, local, 2026-12-20 ~21:45; HEAD f68d4420): the hole is closed. Registry
  kinds per block: shader_write, copy_write (uploads, WriteDataBuffer, a merge's new buffer), copy_read
  (merge's old buffers, readback, download). Shader accesses (bound or by address) never conflict with each
  other across queues; copies are ordered against the other queue's shader writes / copies; a shader read
  (also by address) follows copy writes; a shader write follows copy reads + the write-tracking scan.
  MEASURED (boot ovmod2): compute behind graphics 159 ms/s -> 131 ms/s of it in INDEPENDENT buffers (scan 9,
  images 7, image heap 5, GDS 5); graphics behind compute 100 ms/s -> 80 "independent, undeclared".
  REAL OVERLAP WITH MODEL 2 (files kyty_queue2_on + _lanes + _overlap; exe ovmod2): title clean, fps equal;
  gameplay clean, picture correct, ~170-186 of ~350 compute buffers with graphics pending wait for less;
  compute-behind-graphics 162 -> 87 ms/s (round 1), 109 -> 124 (round 2, noise); FPS UNCHANGED within
  noise (10.70/12.00 off, 11.08/10.29 on), waits unchanged. WHY: the thread's long waits are on GRAPHICS
  buffers, which still wait behind every compute buffer.
  NEXT = T2, the graphics direction (running: boot ovrec1 lists the undeclared recorders in graphics
  buffers, "[diag] overlap: undeclared recorders in graphics buffers", files kyty_overlap_measure +
  kyty_queue2_reasons, ab_after31.ps1): review each recorder for anything the queues share, declare it
  (CommandBufferPlainScope) or mark it shared (OverlapNoteShared), then let lane 0 use OverlapDependency
  too. A/B needs more rounds (noise +-1 fps in this scene): use 6 x 12-16 s.
  T2 DESIGN (graphics buffers may skip waits; 2026-12-20 ~22:05). Undeclared recorders in graphics buffers
  per 2 s (boot ovrec1): AcquireRenderTargets 94k, ExecutePreparedDraw 46k, CommitBindings 46k,
  ImageHeap::Commit 38.5k, BeginRendering 19k, EndRendering 8k, an inlined texture-cache template 4.5k,
  CommandBuffer::Begin 1.7k, TileManager::Record 1.3k, Image::Download + DownloadImageMemory 665,
  Image::Upload 655, SplitCensusRecord 66, Presenter::Frame::CopyFrom 23, FaultManager::ProcessFaultBuffer
  22, Swapchain::RecordPresentCommands 7, Buffer::CopyFrom 6.
  PLAN: declare (CommandBufferPlainScope) the draw path (AcquireRenderTargets, ExecutePreparedDraw,
  CommitBindings, CommandBuffer::Begin/BeginRendering/EndRendering, ImageHeap::Commit); their effects are
  tracked ranges + images. IMAGE HEAP: images used through the heap are not transited per use -> a heap
  user follows the other lane's newest IMAGE TRANSITION, and a transition follows the other lane's newest
  heap use (two ticks per lane). Mark SHARED (full order): presentation (Presenter, Swapchain), the fault
  buffer, the census; decide TileManager::Record / Image::Download / Image::Upload after reading them
  (shared at first). IMMEDIATE LABELS per lane: a label of lane L written at once sets a floor the OTHER
  lane's later buffers wait for (so far only graphics labels were counted: 0). Then lane 0 calls
  OverlapDependency too (requires g_cb.plain for graphics buffers). Measure-only first (categories), then
  title, then gameplay with 6 x 12-16 s rounds.
  OVERLAP, BOTH DIRECTIONS: BUILT, CLEAN, NO FPS GAIN (2026-12-20 ~23:05; HEAD 2c74bf34, all opt-in:
  kyty_queue2_on + kyty_queue2_lanes + kyty_queue2_overlap). T2 done as designed: draw path + image
  readbacks (DownloadImageMemory) declared, image heap rules (heap_use / heap_update / image_transition),
  label floors per lane (0 immediate labels on either queue), shader write no longer follows the other
  queue's write-tracking scan (RecordLazyScan only copies), OverlapDependency(lane, newest) for both lanes.
  Measure-only: graphics behind compute 100 ms/s -> 81 independent; compute behind graphics 133 -> 106
  independent. REAL (exe ovt2c/side1): title clean, ~half of the buffers on both lanes wait for less;
  GAMEPLAY 5 rounds x 16 s (ab_after32.ps1): fps off 11.31/11.06/10.56/10.69/8.80(hitch) vs on
  10.69/11.25/11.00/11.06/11.00 = NOTHING; waiting 267 vs 272 ms/s; "behind" graphics 98 -> 93, compute
  143 -> 112. Picture correct, 0 errors, no device loss.
  WHY ("[diag] side by side 2s", boot side1): with overlap on, buffers of the two queues are both between
  their begin and end stamps for only 28-36 ms/s (~70 pairs per 2 s); with it off 0. So the eligible ~190
  ms/s does not turn into concurrent execution. HYPOTHESIS (NOT verified): two queues of family 0 are two
  logical queues on ONE engine of this driver (time-sliced / in turn), so relaxing waits buys little; real
  side-by-side execution needs the GPU's separate compute engine = queue family 1 (compute|transfer|sparse).
  WHAT THAT STAGE WOULD NEED: a command pool + queue of family 1 for the compute lane; buffers and images
  usable from both families (VK_SHARING_MODE_CONCURRENT at creation, or ownership transfers); no graphics
  stages or attachment layouts in what is recorded for that queue (Image::Transit uses eAllGraphics; images
  in attachment layouts cannot be transitioned there) -> per-buffer routing: only compute-family-safe
  buffers go to family 1. FIRST a cheap check that family 1 really runs beside family 0 (two dummy long
  dispatches, stamps). Asked the user ~23:10 whether to go on with that stage.
  KEEP IN MIND: everything is opt-in and off; the default path is unchanged; the tracking model 2 and the
  two-lane completion tracking are the reusable base either way.
  *** QUEUE CONCURRENCY PROBE (2026-12-20 ~23:30; user: "check if the current queues really don't run
  concurrently, if not check the compute queue, if that is concurrent do the split into the compute queue").
  KYTY_QUEUE_PROBE=1 (env, at start-up; commandScheduler.cpp QueueConcurrencyProbe, shader
  shaders/gpu_queue_probe.comp = ONE compute invocation looping 4.2M times = 40 ms; device now also creates
  one queue of the compute-only family: GraphicContext::async_queue / async_family). RESULT (boot probe1):
    alone: 40.3 / 40.4 / 40.4 ms (queue 0 main family, queue 1 main family, compute-only family's queue)
    queue 0 + queue 1 of the MAIN family at once: 80.7 ms = IN TURN (exactly the sum)
    main family + COMPUTE-ONLY family at once: 42.6 ms = CONCURRENT
  => the hypothesis holds: two queues of family 0 share one engine; family 1 (compute|transfer|sparse) runs
  beside it. The overlap built so far (two family-0 queues) cannot pay; the compute lane has to move to
  the compute-only family's queue.
  PLAN FOR THAT STAGE (mine): (C1) buffers and images usable from both families: VK_SHARING_MODE_CONCURRENT
  {queue_family, async_family} at creation (decided once at start-up); (C2) a second command pool of
  async_family; the open command buffer's family is chosen at its FIRST recorder (the guest queue is not
  known at BeginCommand): keep a parked buffer of each family, swap on first use; DiagFrameBegin on the
  chosen one; (C3) a compute-only queue takes no graphics work: no render passes, no blits/resolves/
  attachment clears, no barriers with graphics stages, no attachment layouts in image barriers -> only
  buffers made of known compute/transfer-safe recorders go there (allow-list scopes like the plain watch);
  when an unsafe recorder comes up in an async buffer: submit what is recorded and go on in a main-family
  buffer; (C4) a guest queue's stream stays ordered across lanes: a buffer waits for that guest queue's
  previous buffer when it was on the other lane; (C5) barriers recorded into async buffers must not carry
  graphics stage bits (sanitize at the dispatch path's barrier helpers). Title first, warn before gameplay.
  *** COMPUTE LANE ON THE COMPUTE-ONLY QUEUE: BUILT, WORKS, NO FPS GAIN (2026-12-20/21 ~00:00; HEAD be5e9e04,
  ALL OPT-IN). Switches: C:/Dev/kyty_asyncqueue_on (START-UP: buffers created VK_SHARING_MODE_CONCURRENT for
  both families + a command pool of async_family) + C:/Dev/kyty_asyncqueue_route (run-time: routing) +
  C:/Dev/kyty_queue2_overlap (relaxed ordering). Scripts ab_after33..36.ps1 (the start-up file must exist
  before the boot; bench_exe -After takes a script path WITHOUT arguments - a path with arguments is
  silently not run).
  HOW: CommandScheduler::SelectDispatchLane(safe) in DispatchDirectPass/IndirectPass before anything of the
  dispatch is bound or recorded (safe = guest compute queue, no images, no image heap, not linked, not a
  split pass); SelectLane submits what is recorded, ends the unrecorded buffer and begins one from the other
  family's pool; CommandBuffer::Handle() first use -> OnFirstUse (a buffer no dispatch chose the lane for
  records for the main family); RequireMainLane at Image::GetBarriers and BeginRendering; a guest queue's
  own stream stays ordered across lanes (m_stream_tick / m_stream_lane); the overlap tracking's lane is the
  host lane (SetOverlapHostLane); ShaderWriteBarrier without graphics stages on async buffers.
  RESULTS: title, routing only (full order): clean, fps equal, ~350 buffers/s on the compute-only queue.
  Title + overlap (guest-limited forest title): clean, but 14.57 -> 13.34 fps (-8%), thread idle up.
  GAMEPLAY + overlap, 5 rounds x 16 s (exe async1): 0 errors, no device loss, picture correct;
  fps 9.93 off vs 9.54 on (-4%). The mechanism does what it should: buffers of the two queues run side by
  side 215 ms/s (0 before), compute buffers behind graphics 224 -> 23 ms/s, graphics behind compute
  85 -> 64 ms/s; ~410 compute-lane buffers/s, ~280 lane changes/s (100/s with a submit), 17/s "needed the
  main queue". BUT THE WAITS DO NOT MOVE: 349 vs 352 ms/s (GPU on work in front 273 vs 277); waits by guest
  queue: graphics 288 ms/s, compute 57-65 ms/s.
  => CONCLUSION: the thread waits for the GRAPHICS queue's own GPU work (census behind G-buffer draws and
  material passes, all on the main queue, inherently in order). Compute work standing in front of it was
  never more than ~85-100 ms/s and removing it does not shorten those waits. The second-queue / overlap /
  compute-queue line of work is DONE and does not pay; do not re-propose it. What is left on the GPU side is
  the graphics lane's own time in front of the census: draws 128 ms/s, split passes 104, material 34,
  untimed ~150 (copies incl. ~0.8 GB/s readback).
  GPU TIME FULLY ACCOUNTED (2026-12-21 ~00:15, boot gpurec1, timers on, 9 fps with timers, GPU busy 559 ms/s;
  HEAD 175244fd): new "[diag] gpu time by recorder" (DiagGpuScope RAII in commandScheduler.h, kind 5 of the GPU
  timer; not inside render passes, outermost scope counts). ms/s: other compute 160, draws 118, split passes
  1..N 108, material 21, split pass 0 11 = 418; RECORDERS 130: buffer downloads 76.5 (1512 calls per 2 s,
  ~100 us each - UPPER BOUND: a download submits and waits, the end stamp lands in the NEXT buffer, so the
  GPU's idle time until that buffer starts is included), readback copies 23 (784 batches per 2 s, ~1.5 GB
  per 2 s), thread-count conversion 9.6 (10.6k per 2 s), uploads 9.1, image uploads 3.5, image downloads
  3.2, dma fills 0.9, write-tracking scan 0.7, dma copies 0.5, clears 0.1; NOT TIMED 12.
  => no hidden block: the "untimed ~150" was synchronous buffer downloads (the known walker / fault round
  trips seen from the GPU side) + bulk readback copies. Same boot, flush causes per 2 s: game WRITE faults
  128x 78 ms (16-20 MB), walker flat+desc4 on 0xf54c 17-19x 47-49 ms, walker condition 63-66x 32-34 ms,
  game read faults ~35x 14 ms. Waits by guest queue: graphics 115-124 waits 430-470 ms per 2 s, compute
  230-260 waits 110 ms per 2 s.
  USER asked 12-21 ~00:05 whether a THREAD SPLIT would cut the wall-clock wait: answer given = not the
  graphics waits themselves (GPU time, ~20 ms/frame), but it takes the compute queue's ~22 ms/frame off the
  critical path (replay +27% before lock contention); the GPU-side precondition (compute lane on the
  compute-only queue + ordering rules) now exists.
  GAME WRITE FAULTS MEASURED (2026-12-21 ~00:45, boots wfault1/2, file C:/Dev/kyty_diag_writefaults,
  "[diag] game write faults 2s", ab_after37.ps1; HEAD 7d05cf1e). Question (user said yes): does the game
  overwrite what a write-fault download brings, so the download could be skipped? ANSWER: NO.
  Per 2 s in gameplay: ~720 write-fault windows (512 KB each, ~360/s); 622 (86%) BRING NOTHING NEW into guest
  memory (the window is only MARKED GPU-written; "all clean" by the write-tracking bits or identical data);
  ~98 bring something: ~1 MB of bytes really changed (2% of their windows); of those bytes ~49% are changed
  again by the game within 150 ms; only ~6 of 98 downloads are overwritten completely (>=99%), 47 of 98
  not at all (<1%). (First version of the diag compared whole windows by the GPU-modified MARKS: 395 MB per
  2 s "downloaded", 20% changed - misleading, marks are not data.)
  COST: the ones that really download and flush: flush causes "game-write-fault 128x 64-78 ms per 2 s" =
  ~32-39 ms/s of GPU-thread wait; the all-clean ones are a fault + a sync round trip each. "write track 2s":
  ~1800 windows (1600-1640 all clean), fault handling 3300-3550 faults = 530-840 ms per 2 s ON THE FAULTING
  (game) THREADS - the game is not the frame-rate limit, so that part does not show as fps.
  => Skipping write-fault downloads because "the game overwrites it anyway" is RULED OUT. What is real: 86%
  of write faults exist only because the GPU-written marking is coarse; worth at most ~3-5% of the thread.
  Title tests (ab_after16.ps1 on/off rounds): clean after the fix, ~2800 buffers per 2 s on the compute queue,
  fps 21.95/22.12 on vs 22.39/22.44 off (-1.5% = the cross-queue waits), picture correct.
  WHAT IS LEFT AS A GENERAL ANSWER for shader-computed values the walker needs: (1) the console's structure =
  the guest compute queue on its own HOST queue (results come back without the graphics backlog in front) -
  a large redesign of the single-tick CommandScheduler; (2) per-use rules: count used as a V#'s element
  count -> bind a known upper extent + pass the count by GPU copy; condition -> activate both sides.
  GAME'S COMMAND STREAMS (heartbeat lines): two guest queues in use, q0 graphics (16-35 submissions queued)
  and q1 compute (4-20), decoded by ONE GuestGpu thread -> the natural split for a second decode thread.
- USER 12-20 ~10:30: "look into https://github.com/HellzYeahh/PegasusVI, if anything in it can help us".
  REVIEWED (shallow clone in the scratchpad, v2.8.0, commit 106e7e4): GPL-3.0-or-later -> IDEAS ONLY, no code.
  Same family as vodka (built on "VIctory"): Rust, Xbox Series title -> D3D12 on Windows; ~260k lines in
  crates/pegasus-gpu. The title is D3D12-native and records on 8 threads itself, so most of it (frame graph,
  list replay workers, RT, DLSS, HDR, input) does NOT transfer. Ideas that map onto our problems:
  (1) copyback.rs "No read waits for a copy": CPU reads of GPU-written data get the newest LANDED copy (mirror
      refilled by a copy behind every writing submission), never a wait - justified where the console title
      itself reads a frame late without a fence. Ours: game read faults / walker loads wait. Applies only
      where the reader tolerates the previous frame's value (see the 7 waiting compute shaders, 12-20).
  (2) pegasus_submit.rs: queue Wait/Execute/Signal on one dedicated submit thread + hybrid waiter (short
      user-mode wait, MWAITX/UMWAIT, ~80 us hot window, then condvar): they measured 10-35 us kernel wake
      jitter per submission. Ours: MasterSemaphore::Wait = vkWaitSemaphores in 20 us slices on the GPU thread
      (driver makes an event per wait, ~4% of thread samples), submit ~3.7% of the thread, ~2250 submits/s.
  (3) pegasus_coalesce.rs: merges ~190-215 small command lists per frame into fewer submissions ("list start
      GPU overhead, inter-list bubbles"). Ours: ~200 submissions per frame (periodic submit every 48 draws
      measured +10% vs none on 12-18; the interval itself was never swept; GPU cost per submission unmeasured).
  (4) watch.rs: GetWriteWatch(WRITE_WATCH_FLAG_RESET) dirty journal for heaps instead of page-protection
      faults (only for VirtualAlloc'd MEM_WRITE_WATCH memory, not mapped section views - our guest RAM is a
      section view, so it would need the allocation path changed; they use read-only guards for views too).
  (5) writers.rs / wcheap: classify buffers by OWNER from title events (GPU-owned from creation: "never
      refreshed from, asked about, snapshotted or compared with guest memory") instead of tracking after the
      fact. Ours is all inferred (tracker bits, ranges).
  Not useful for us: warm pipeline manifest (we have the pipeline cache files), SIMD descriptor fast paths.
- LICENSE FACTS (checked 12-20, user said "we can also switch to GPL to use external code"): KytyPS5 IS ALREADY
  GPL - README: "GNU General Public License version 2 (GPL-2.0-only)"; original Kyty parts MIT. vodka and
  PegasusVI are GPL-3.0-or-later = NOT combinable with GPL-2.0-only code (standard FSF compatibility reading;
  not legal advice), and a fork cannot relicense upstream's GPL-2.0-only code. So their code stays off limits
  (ideas only) regardless of the user's willingness; it is also Rust + D3D12 + title-specific. COMPATIBLE and
  usable with attribution: GPL-2.0-or-later / MIT / BSD / Apache-2... (shadPS4 is GPL-2.0-or-later; other
  KytyPS5 forks are the same license). User is open to license changes in principle - ask before any.
- USER QUESTIONS 12-20 ~10:40 answered in chat: (1) Vulkan -> DirectX: no (costs are not API-specific; the
  recompiler emits SPIR-V and leans on buffer device addresses, which D3D12 shaders lack; full renderer +
  emitter rewrite); (2) "8 threads": in PegasusVI the TITLE records on 8 threads and the layer forwards each;
  the PS5 title hands us finished command buffers that one GPU thread decodes in order; parallel decoding
  needs independent chunks + thread-safe caches (look-ahead scan showed splitting costs what it saves) ->
  worth one measurement: how many command buffers per frame the game submits and how they depend on each other.
  STOPPING PROCESSES: a standalone Stop-Process of my leftover emulator was DENIED by the permission classifier
  (user then allowed that one command). Use bench_exe.ps1 / scripts that end their own emulator; never leave
  one running; the bash-escaped powershell stop silently fails - do not use it.
TRIED / RULED OUT LOG (check before proposing; append as results come in):
- Split passes, one function per pass: OURS, bdb591ec (2026-12-10). SplitGroup default 1. Don't re-propose.
- Address-independent pass SPIR-V (link constants): done in bdb591ec. Verified 2026-12-14: same material at
  another address -> same spirv.
- Pass-0 instability: kept-alive unlinkable lanes compared address LITERALS -> fixed 2026-12-14 (lanes die).
- Rounding specialization counts: RULED OUT (whole per-resource list varies; design note already says so).
  Real paths per design note: stop baking buffer-20 stride; material images via bindless image heap.
- Frozen cinematic: GPU queue stalls RULED OUT, readback >64x64 RULED OUT, audio-call errors RULED OUT;
  CONFIRMED audio/video desync from low fps (KYTY_AUDIO_SPEED=0.2 plays through).
- Driver cache works; slow compiles = new (function, specialization) only (A/B verified with tagged cs lines).
- Exec-liveness pass: no help for material shaders (genuine merges). Memo of materialization: never hits.
- Background compile: KYTY_ASYNC_PASS_COMPILE=1, KEPT but OFF by default (user decision 2026-12-15). Consequences
  noted in pipelineCache.h + startup message: incomplete/nondeterministic rendering, skipped passes leave outputs
  unwritten; it plays the cinematic further, so it reaches the 14k-image draw (OOM) - not a corruption cause.
- OOM during load: same-address eviction alone RULED OUT as the fix (counters: 1600 checks above pressure,
  same_address=0; growth is new textures at new addresses; 1322 dup images were made before pressure).
  Real cause: GC age rule (80-160 ticks) frees nothing while loading (all images carry the current tick).
  Fix under test: pressure eviction from the LRU at image creation (FindImage path, 16 per insert), skipping
  heap-pinned/bound/GPU-modified/buffer-modified images and the 64 most recently found/created (serial ring).
  RESULT: freed only 126 (same-address candidates kept as "bound" 2264x). Memory breakdown at OOM
  ([diag] texture cache memory): PRT textures RULED OUT (none live). Render targets (tile 0x1B) 1356 imgs/6.0 GB,
  textures (4KB tiles) 1873/3.1 GB, depth 0.6 GB; buffers ~9 GB more (24.9 tracked vs 15.8 images).
  Culprit: dynamic-resolution render-target size variants (1322 imgs on 139 addresses) that stay flagged
  binding.is_bound/is_target. Found 2026-12-15: ResolveOverlap merge (textureCache.cpp ~1099) copies is_target
  onto the merged image without the executor's m_bound_images, so ResetBindings never clears it (leaked flag).
  Fix under test: per-draw bind epoch (Image::bind_epoch, TextureCache::m_bind_epoch advanced by ResetBindings,
  IsBoundNow); diag reports "stale bound flag" GB. RESULT: stale flag 0.00 GB -> leak theory RULED OUT
  (epoch code harmless, keep or drop). Real: ONE draw/dispatch binds 12.7 GB (current epoch): all 1359 RT
  variants (6 GB) + textures growing 4.4->7.4 GB inside that draw. On PS5 these descriptors alias the same
  memory (DRS sizes of one allocation) and cost nothing; we create a separate VkImage per variant/candidate.
  Likely the dense indirect image-candidate path (materialization resolves+binds every table candidate).
  OPEN, needs a design decision (alias variants into shared memory / resolve only used candidates / heap).
  User chose: test assumption, then option 1 (alias RT variants into shared memory, VMA vmaCreateAliasingImage2,
  key = guest address); option 3 (material images on image heap) kept for LATER (fixes compile churn, NOT memory:
  heap pins all referenced images too; supersedes dense image-candidate path; split passes stay).
  Test 2026-12-15: NO program binds >=64 image slots -> "one dispatch binds all variants" RULED OUT; option 1
  NOT built. Bound 9.4->12.7 GB grew within one bind epoch across 1024 creations; draws/dispatches all call
  ResetBindings. "[diag] reset after N binds" (>=200 binds) logged NOTHING; bound 14.3 GB at OOM -> few hundred
  big images could do it. Next (proposed, awaiting user): log resets by BYTES (>1 GB) with program; or pause
  memory work. Don't repeat count-threshold logging.
  Bytes-based (>1 GB per reset) with async: NOTHING logged, yet 11 GB bound at OOM -> binds accumulate with no
  ResetBindings before the crash (some non-draw path binds without resetting; not found by reading code).
  Saved logs: every SYNC run peaked ~12.5-13.7 GB / ~3.9k images, no OOM; EVERY async run OOMs (17-22 GB,
  5-6k images); 2 OOMs happened before async existed (17:58, 20:34, logs not kept). Async turns a rare OOM
  into a certain one. Proposed next (awaiting user): log caller return address when an unreset stretch
  passes 1000 binds, resolve with PDB.
  FOUND 2026-12-15 (stack via CaptureStackBackTrace + scratchpad\sampler\sym.exe): 1000..8000 binds all in ONE
  PrepareBindings: CpOpDrawIndirect -> DrawIndirectMulti -> DrawAuto -> ExecutePreparedDraw -> PrepareBindings
  -> BindImage. A GRAPHICS draw (multi-draw indirect in the cinematic) whose stage has thousands of image
  slots; each slot creates its image -> OOM mid-loop (why the post-loop ">=64 slots" log never printed).
  User: crash always a few seconds into the cinematic at a similar spot (= first time this draw runs).
  Running: "[diag] program X stage S binds N image slots (M on the heap)" logged BEFORE the loop.
  RESULT: VS 0x311b7ad8a3a9382c, 14385 image slots (3 on heap). It appears in NO sync run (7 saved logs,
  incl. slowaudio which got further, to "PRESENT DAY"); first seen after 301 async-skipped dispatches.
  (Earlier conclusion "OOM is an async side effect" was WRONG: 2026-12-15 a SYNC run with KYTY_AUDIO_SPEED=0.2
  hit the same VS 0x311b7ad8a3a9382c, 12359 slots, OOM; no tracking-recovery skips in that run.)
  CURRENT EXPLANATION: a real draw further into the first cinematic binds 12-14k image slots (dense image
  candidates, ~3 on the heap). Runs freezing at the desync point (Logan close-up) never reach it; async runs
  (faster, no compile stalls) and slowed-audio runs do -> "crash a few seconds into the cinematic". Fix path:
  the cinematic. For profiling, use sync runs WITHOUT audio slowdown (they freeze before this draw).
  CORRECTION: option 3 (image heap) does NOT reduce memory (heap pins every referenced image) - "proper fix
  is option 3" was wrong. Pass-0 change RULED OUT as cause (2026-12-15: sync + KYTY_AUDIO_SPEED=0.2 +
  KYTY_SPLIT_KEEP_UNLINKABLE=1 -> same VS, 13109 slots, OOM; env confirmed applied). Only the 21:14 slowaudio
  run (build ~170) passed the spot without the VS ever compiling; unexplained (nondeterminism or a change
  between build 170 and 187: evictions, tracking recovery, bind epochs). If the 13k-slot table is real
  (bindless-style VS), the fix needs creating only images actually sampled (GPU feedback) - large. Pass-0
  change stays ON (user's condition for turning it off was not met).
- Resource-tracking "dword 0 is not a valid runtime value": now recoverable for material programs (blamed
  function left out / pass skipped). Testing.
- Depth-target "rediscovery replaced a bound image" (descriptors.cpp:928): OPEN, not investigated.
- FRAMERATE at TITLE (2026-12-15, sync, 9 fps, GPU 3D ~69%): GPU thread waits ~60% in MasterSemaphore::Wait
  via BufferCache::DownloadBufferMemory (CPU/GPU serialization): 31% WriteData CP packets storing into
  GPU-modified buffer memory (fault -> download), 28% DispatchIndirect USE_THREAD_DIMENSIONS reading args with
  ReadGuestMemory (GPU-written args -> download). Fix 1 (testing): WriteData to GPU-modified regions uses
  BufferCache::FillBuffer per dword (GPU timeline, no fault). Next: thread-dimension indirect dispatch on GPU.
  Sampler: SAMPLER_FOCUS=<func> env prints 9-frame caller paths.
  Fix 1 RESULT: WriteData-fault waits gone from profile (31% -> ~1%), but same-scene A/B (run-time flag file
  C:\Dev\kyty_writedata_cpu) showed NO fps change (2.0-2.2 both). Title fps varies by scene/time: 9 fps at frame
  3214 vs 2 fps at frames 1300-2000 (rooftop). At 2 fps GPU is ~60% busy => ~300 ms GPU work per frame: the
  ceiling is GPU cost, not only sync. Suspect: split material passes run the whole caller per pass (design note).
  Measuring: renderCompute.cpp timestamp queries "[diag] gpu compute time: material passes X ms/s, other Y".
  RESULTS: material passes ~300-350 ms/s GPU at the title (half of all GPU work). Per-pass histogram: ~55% of
  passes are empty and cost ~nothing (<0.02 ms) -> GPU-side empty-pass skipping RULED OUT. Per-dispatch
  pass times: every pass of a dispatch costs the same (~1.2-1.5 ms, 34 passes ~45-50 ms) -> the repeated
  CALLER dominates. Pre-call code (to pc 0x2470, ~21% of caller) has NO stores/atomics/LDS/barriers; the
  target index (v11+v13) comes from loads inside loops (slice 313 instr) -> copying the slice ruled out.
  BUILT 2026-12-15 (testing): per-workgroup target fingerprint. Pass 0 atomically ORs bit((low>>8)&63)
  into an 8-byte word per workgroup at its chain's first target test; later passes return at entry if
  their bit is clear. Buffer 1 MiB (SplitFingerprintWorkgroups=1<<17) in RenderContext, address via two
  appended link constants set in pipelineCache use_link_constants; cleared before pass 0 (renderCompute).
  KYTY_SPLIT_FINGERPRINT=0 disables; flag file C:\Dev\kyty_fingerprint_off = run-time off for A/B.
  An earlier abandoned partial attempt is saved in scratchpad 154027167877\abandoned_fingerprint_attempt.patch.
  First A/B: no effect. Cause: the entry check read its 3 user-data regs via EmitGetUserData, which returns 0
  for regs not in program.info.user_data_registers (only IR GetUserData uses register them) -> address 0 ->
  never skips. Fix: entry_ir ReferenceU32(GetUserData(reg)) for target/address regs in Translate.cpp.
  NOTE SPIR-V opcode numbers: OpAtomicOr = 241 (242 is AtomicXor), OpAtomicLoad = 227.
  RESULT after fix (same-session A/B at title, 3 rounds): material pass GPU 226-232 ms/s ON vs 469-484 OFF
  (-52%), fps ~3.0 vs ~1.9 (+55%). Measured with 199 async builds still pending. Rendering not yet checked
  against OFF; skipped workgroups had no lane of the pass's target, so output should be identical.
- AFTER FINGERPRINT (title, 3 fps, GPU 3D 44%): both busy threads ~50% waiting. Sync downloads (bufferCache.cpp
  diag, per-page last-write tick): ~1,700/s whose writer was already submitted (~0.13 ms each, ~250 ms/s) and
  ~20/s whose writer is in the current command buffer (~5.5 ms each, ~100 ms/s, unavoidable). Reads already
  use 512 KiB windows (upstream 1d5c8787). Next: which regions are read (ping-pong vs many windows).
  Measured: 97% read faults; rooftop scene ~820 1 MB regions each ~1x/frame, 8-fps scene 24 regions 5-6x/frame
  (ping-pong); only ~7% of downloaded bytes actually changed (142.6 MB copied vs 9.7 MB changed per 2 s) ->
  GPU-modified marking is coarse (whole writable bindings). ~83% of downloads have their writer already
  submitted yet flush+wait the current CB (~0.75 ms each).
  BUILT (testing): side-copy downloads in BufferCache::DownloadBufferMemory: if every page's last GPU write
  tick (g_diag_page_tick, set at the single m_gpu_modified_ranges.Add) < current tick, copy in a one-off
  command buffer (own pool/fence, leading ALL_COMMANDS barrier) instead of flushing. Unknown pages -> old path.
  Flag file C:\Dev\kyty_sidecopy_off = run-time off for A/B.
  SIDE-COPY A/B (same session, 3 rounds): fps on 3.2/2.0/3.2 vs off 2.7/2.7/2.3 (noisy, small gain).
  Per download ~0.12 ms side vs ~0.27 ms flushed, but total download wait barely changed (~635 vs ~673 ms/2s)
  because more frames -> more downloads. Kept ON. The remaining cost is the download COUNT ->
  next: attribute downloads to the marking program (g_diag_page_marker, "[diag] sync downloads by marking
  program"); whole written bindings are marked at ObtainBuffer (bufferCache.cpp is_written -> Add).
  Attribution: title scenes vary. Light scene: two small CS (0xfb3ca6c727da6121, 0x0f28200e45df66db) bind
  64-byte written buffers at thousands of addresses. Heavy scene (1 fps, GPU 10-20%): CS 0xe91b367da1c4d456
  binds a 2.8 GB WRITABLE buffer every dispatch -> whole range GPU-modified -> ~245 MB/s downloaded, 0.1% changed,
  GPU thread ~30% waiting. Read faults hit "exact" ranges (whole binding), so byte-precise marking can't help.
  Also: DiagNoteGpuWrite's per-page map inserted 700k pages/dispatch for that binding (CPU hog) -> now large
  marks list (>1 MB ranges).
  BUILT (build207, testing) WRITE TRACKING: ResourceSpecialization::Buffer/BufferResource.track_writes
  (written, non-indirect, >=16 MB, below 1 TB coverage; KYTY_WRITE_TRACK=0 compiles without); Bindings.
  write_track_dword (bitmap BDA + per-binding guest base); RecordTrackedWrite atomicOr per store/atomic
  (spirvEmitterMemoryHelpers.cpp; calls in StoreWord/StoreSubword/atomics/atomic64/append/trinity);
  BufferCache m_write_track (32 MB Stream bitmap), m_tracked_ranges; sync DownloadBufferMemory waits for the
  newest large mark over the 128 KB-aligned window (if < current tick), skips tracked pages without bit, clears
  bits. Run-time off: C:\Dev\kyty_writetrack_off. A/B script scratchpad 154027167877\ab_writetrack.ps1.
  build208 (fixed Buffer::Invalidate assert for Stream memory). A/B in a LIGHT 8-fps title scene: on
  8.0/8.3/8.0 vs off 8.3/8.5/8.2 fps; ~97% of tracked pages skipped, but the download COUNT barely changed
  (~870 flushed per 2 s either way: those come from the small 64-byte writers, not the big binding), and
  the atomics cost ~+35 ms/s of other compute. The heavy 2.8 GB scene (random title scene) was NOT showing,
  so the benefit there is still unmeasured. Next: A/B again when a heavy scene shows; consider recording
  only once per wave (subgroup-uniform page) to cut the atomic cost.
  build209 (wave-combined atomics via AllEqual/BitwiseOr/Elect): heavy scene -> ErrorDeviceLost, then a run
  with 7.6 s download waits + buffer-alloc failure: per-store atomics stalled the GPU (bitmap IS device-local,
  flags 0x7, so not PCIe). build210 added "atomic only if bits missing" (OpAtomicLoad first): heavy scene
  stable. Heavy A/B (1-2 fps): on 1.3/1.5/1.5 vs off 2.0/1.8/1.8 fps; side copies 540 vs 5700 per 2 s,
  download wait ~125 vs ~760 ms, 477k pages skipped vs 600 kept -- yet fps LOWER. ~1900 read faults/s
  (each a protection fault + SendCommandSync) regardless. build211 times the per-window Wait(newest) and
  total fault handling. Likely real fix: don't protect the whole 2.8 GB at bind; mark/protect only written
  pages after the dispatch completes (needs ordering vs guest GPU-completion signals -> risky).
  build211 timing (4-6 fps scene): writer wait 0 ms; fault 1.64 ms each with tracking vs 0.87 ms without ->
  cause was per-page reads/RMW of the bitmap through uncached ReBAR mapping. build212 copies the window's
  words locally once: SAME-SESSION A/B on 8.0/8.8/7.8 vs off 5.5/5.7/5.8 fps (+45%); fault 0.17 ms each
  (1.5 s vs 5.8 s of fault handling per 2 s); side copies 380 vs 5500. WRITE TRACKING = KEEP ON.
  Visual correctness not yet checked by the user (user away at the time).
- COMMITTED 2558814b (local, NOT pushed) 2026-12-15: all work incl. write tracking + diags. Untracked left out:
  _diag_screens/, aqtinstall.log, ir/passes/ExecLiveness.* (unreferenced, not ours).
- RULED OUT: "protect only written pages after the dispatch completes". ReleaseMem writes guest labels
  IMMEDIATELY when the CP processes them (graphicsRun.cpp; signals deliberately not held), so protection
  must exist from bind time.
- BUILT (build214, testing): wide windows. ReadMemory settles TrackedWindowSize = 32 MB (instead of 512 KB)
  when the fault is in tracked memory and the newest large mark over it is already submitted. Run-time off:
  C:\Dev\kyty_widewindow_off; A/B script scratchpad 154027167877\ab_widewindow.ps1.
  Result (light 8-fps scene): no effect (8.2/8.0/8.0 vs 8.3/8.5/8.3; only ~45 of 1200 faults/2 s tracked).
  Heavy scene not yet A/B'd. One run crashed at startup: side copy vkQueueSubmit failed (cause unknown,
  now EXIT prints vk result + copies). Didn't repeat on rerun.
- Found: ~610 downloads/2 s "writer submitted" still flushed (~760 ms) because the side-copy check
  rejected windows with pages missing from g_diag_page_tick. build216: missing page -> compare
  g_page_tick_cleared (tick of the last map clear). Testing with ab_sidecopy.ps1.
  build216 run: ErrorDeviceLost after ~50 s in a HEAVY scene with 569 wide windows/2 s (2nd device loss
  since wide windows; the heavy scene was stable 6 rounds before them). build217: wide windows now
  OPT-IN (C:\Dev\kyty_widewindow_on). Unconfirmed theory: 32 MB unprotect drops protection that the
  texture cache / image heap rely on.
  build217 (wide off): STABLE through a full run in a heavy-ish 7-fps scene (6.4k tracked windows/2 s).
  Side-copy A/B: on 6.8/7.5/7.7 vs off 7.3/7.2/6.7 fps (noise level); "writer submitted" flushes 15 vs 336,
  but side copies now ~0.8 ms each (wait for all earlier submitted GPU work), total download wait ~820 vs
  ~930 ms/2 s. Remaining: "writer in current" flushes ~170-200/2 s (~300-440 ms).
- COMMITTED f6b4ba3c (local): side-copy unwritten-page fix + wide windows opt-in.
- GPU HANG PATTERN with write tracking: 5 of the last 9 runs ended in a near-hang (seconds-long "writer in
  current" waits: 7.6 s, 17 s) then ErrorDeviceLost or a vmaCreateBuffer failure (streamBuffer.cpp:90).
  None in the pre-tracking runs. Startup (flips=0) or heavy scenes. Checked: no binding path leaves the
  bitmap address unset (shader_data built in descriptors.cpp RebindBuffers; push data copies it).
  Testing baseline: stability_runs.sh (scratchpad 154027167877) with KYTY_WRITE_TRACK=0, 3 boots x 180 s.
  Baseline result: 3/3 clean (max "writer in current" ~0.6 s). -> tracking causes the hangs.
  BUG FOUND: ObtainBuffer marked the whole tracked binding as tracked even over bytes an UNTRACKED writer
  (e.g. 64-byte small writers inside the 2.8 GB range) dirtied earlier -> those bytes skipped as clean ->
  stale CPU reads (likely GPU-generated args) -> garbage work -> multi-second GPU stalls. build218 keeps
  such bytes untracked ("untracked kept" in write-track diag). Testing: stability_runs.sh trackfix 3.
  User: measure GPU usage too, not only fps (ab_generic.ps1 records GPU 3D/compute % + CPU %).
  User: "if it crashes again, track the cause and fix if feasible" (standing).
  trackfix (build218) 3 boots: 2 clean heavy runs (untracked kept ~250k/2 s -> the overlap is constant),
  1 device loss at startup right after a burst of 1513 tracked windows. 2nd gap: no Vulkan host-read
  dependency for the bitmap -> CPU may read VRAM before GPU L2 writes the bits back -> missed downloads.
  build219: CommandScheduler::RequestHostReadBarrier() (set by tracked ObtainBuffer) records
  ALL_COMMANDS/shader+memory write -> HOST/HOST_READ barrier before End() in Submit. Testing: barrier x4.
  barrier x4 result: 4/4 NO crash (3 heavy ~9000 tracked windows/2 s). But "writer in current" waits
  ~1.1-1.2 s per 2 s in heavy scenes (no-track baseline max 0.6 s) -> barrier cost? A/B next (ab_generic).
  Then the A/B boot itself lost the device at startup (16.6 s stall). Run-time-off boots (tracking compiled
  in, flag present; shaders still have record code, CPU filtering off): 1 of 4 lost the device -> not only
  CPU filtering. Caveat: no-track baseline 3/3 clean is weak evidence at ~25% crash rate.
  3rd gap fixed (build220): CPU cleared bits by storing to the ReBAR mapping; the GPU L2 may keep the old word
  with the bit set -> shader sees bit set, doesn't set it -> missed download. Now vkCmdUpdateBuffer in the
  current CB (+ transfer->shader/host barrier).
  build220 also: VK_EXT_device_fault enabled + "[diag] device fault" report on ErrorDeviceLost
  (commandScheduler.cpp DiagReportDeviceFault). Testing: stability_runs.sh gpuclear 4.
  gpuclear: boot 1 lost the device (seen first by side-copy submit -> no report printed), boot 2 clean heavy.
  build221 (built, NOT yet run; user rebooting the PC): fault report also on side-copy submit/wait,
  MasterSemaphore::Wait and buffer-creation failure. Next: rerun stability_runs.sh gpuclear 4 after reboot,
  read "[diag] device fault" lines (driver reports VK_EXT_device_fault enabled).
- OTHER REPOS (checked 2026-12-15): upstream KytyPS5 main unchanged since d3e32515 (12-04). Upstream issue
  #1975 (closed 12-15): Wolverine in game ~30 fps (12-41) on 9800X3D + RTX 5090 with a Senaxx build.
  Senaxx/KytyPS5 branch wolverine-old (fork of old upstream, 179 ahead/1125 behind) + main (pushed 11-17),
  AGENTS.md notes: title ~3 fps, fight 5-20 fps on 3080 Ti; "tracked page faults dominate" CPU; the
  2.7 GB heap buffer at 0x1210000000 (KYTY_HOST_BUFFER_MB puts it in system RAM: 2-5 -> 5-7 fps).
  df053d75 = SAME write-bitmap idea (KYTY_WRITE_BITMAP=1, off by default, 32 MiB host-coherent bitmap,
  untracked bytes stay untracked, 4 MiB region in-flight check). 6632a241 = draw-prep scanner thread ahead
  of the GPU thread. a0c18eb1 = AMD hang on unbound sparse page read via SMEM (zero page; our BDA table is
  not sparse -> n/a). 86151b72 = Ziva wave64-halves LDS race -> TORN CHARACTER MESHES (likely our parked
  Logan arms/face issue; fix: OpControlBarrier(Subgroup) around LDS in halves modules).
  AnyPS5 (boykopovar/AnyPS5) = porting/relink tool, AGC issues (#6099 Wolverine storage cache).
  SharpEmu #1027 Wolverine: crashes on boot.
- reboot_track (build221, fresh reboot): runs 1-2 clean (run 2 heavy, 6104 tracked windows/2 s), run 3 HUNG at
  startup (17.2 s stall, only 11 tracked windows) -> device lost. VK_EXT_device_fault: "Device lost detected;
  0 addresses, 0 vendor entries" -> a GPU hang/timeout, not a page fault. Tracking barely active at the time:
  cause may not be tracking. Next: baseline KYTY_WRITE_TRACK=0 after a reboot (driver may be degraded now).
- GPU CLOCK (user 2026-12-15): the AMD driver resets tuning after a crash to >3 GHz max; this card is only
  stable at 2850 MHz max (user setting). So crash counts after the first device loss of a session are
  suspect (ran at the unstable default clock). Tool: scratchpad 154027167877\gpuclock\gpuclock.exe
  (`get` / `set 2850`, ADLX SDK subset in scratchpad\adlx_sdk, commit 58f816d5, MIT). stability_runs.sh
  sets 2850 before every boot (refuses to start otherwise) and logs the clock after. User OK'd it.
  Next test: stability_runs.sh clock_track 4 (tracking on), then port the scanner thread (noted below).
  clock_track result: runs 1-2 clean at 2850 MHz, run 3 hung at startup at 2850 MHz (7 s stall) -> then
  "buffer creation failed: ErrorOutOfDeviceMemory, size 0x14f2340000" (89 GB!) -> exit; driver reset the
  clock to 3035 afterwards (gpuclock set 2850 restored it). So hangs happen at the stable clock too.
  build222: GPU breadcrumbs (KYTY_BREADCRUMBS=1, VK_AMD_buffer_marker, commandScheduler.cpp
  DiagBreadcrumb*): top/bottom-of-pipe markers around every guest dispatch (shader hash, split id<<32|pass)
  and draw (vs/gs addr, ps addr); report lists started-not-finished work on device loss / buffer failure.
  Running: stability_runs.sh crumbs 4.
  HANG CAUGHT (crumbs run 1, 2026-12-16): the one unfinished GPU work = dispatch of CS 0xdd48b00e5fff6527
  (addr 0x909973b00, not a split pass) with 823 x 434298 x 24622 groups -> runs until TDR. Garbage size.
  Likely source: CommandProcessor::DispatchIndirect with USE_THREAD_DIMENSIONS reads the args on the CPU
  (ReadGuestMemory -> TryReadBufferBacking -> BufferCache::ReadMemory -> tracking filter) and issues a
  direct dispatch -> a stale read gives garbage. build223: guard skips dispatches > 2^26 groups (2^34
  threads) with "[diag] SKIPPED absurd dispatch"; indirect path logs CPU-read args, DiagDescribe state
  (gpu-modified/dirty/tracked/bit/ticks) and DiagReadGpuBuffer (copy+wait) -> "STALE CPU READ" if differ.
  PROVEN (guard run 2): many "STALE CPU READ": thread-dims indirect args read on the CPU were garbage while
  the GPU buffer held (500,1,1) etc.; state: page NOT gpu-modified, not tracked, no large mark, page tick
  older -> a GPU write the buffer cache never registered. NOT write tracking. Suspect: shaders with
  has_address_writes (device-address/BDA stores): host only CacheDmaBases (FindBuffer on base pages), never
  marks those writes GPU-modified. Guard had a 64-bit overflow (fixed: double product). build224: ring of
  recent address-writing dispatches; "address writer ... base" lines printed next to a stale read.
  Possible fix idea: protect/mark the buffer(s) at address bases as GPU-modified+tracked and record BDA
  stores in the write bitmap (address known exactly).
  build224 result: "no recent address writer" near any stale address -> BDA theory ruled out. Atomics do
  count as written (ResourceTracking Merge). CP CopyBuffer/FillBuffer GPU paths mark via ObtainBuffer.
  build225 (binding ring in descriptors.cpp DiagBindingsNear): NEW run showed absurd args where the GPU
  buffer ALSO holds the garbage (not stale), no recent binding covers the address, page tick 2 ticks old
  (a Fill/Copy?), and "async pass compile: 1 dispatches skipped" just before -> suspect
  KYTY_ASYNC_PASS_COMPILE skipping a writer (outputs unwritten) + guard skips cascading garbage.
  Testing: synccompile (no async compile) 3 boots, START_TIMEOUT=1800.
  synccompile result: run 1 clean, run 2 STALE reads again (GPU (373,1,1) vs CPU garbage) -> not async
  compile. Writer region bound WRITTEN by CS 0x74a3cd02e412613d (spirv 0 = maybe the dispatch-as-fill
  path) at tick 64244, page later "not gpu-modified" at 64284 -> something unmarked it without the GPU
  data reaching the CPU. Then device lost on dispatch 0xaae65b964bcdbac2 (34, 3633, 2130) threads (below
  guard limit). SUSPECT: my side copy -- page tick is taken at BIND time (ObtainBuffer); if a flush
  happens between bind and the dispatch recording, "writer submitted" is wrong -> side copy reads before
  the writer runs -> unmarks. Same flaw would affect tracking's "settled" check (large marks).
  Testing: nosidecopy 3 boots (flag kyty_sidecopy_off). If clean -> stamp marks at recording time.
  RESULT: side copy OFF -> 3/3 clean, 0 absurd, 0 stale (tracking on). CAUSE OF THE HANGS = MY SIDE COPY.
  build226 FIX: side copy opt-in (C:\Dev\kyty_sidecopy_on); BufferCache::StampWrites() re-marks writes
  at recording time (after dispatch/dispatchIndirect/draw recording, FillBuffer, CopyBuffer) -> side copy
  and tracking "settled" checks see the real tick; absurd-dispatch guard + evidence now opt-in
  (KYTY_DIAG_DISPATCH_GUARD=1). Testing: stability_runs.sh fixed 4 (sync compile, guard diag on).
  RESULT build226: 4/4 clean (2 heavy, ~10k tracked windows/2 s), 0 absurd, 0 stale, max flush wait
  0.64 s, clock stayed 2850. With nosidecopy: 7/7 clean in a row. NOT committed yet (needs user OK).
  Next: commit (ask), then port Senaxx scanner thread (6632a241); tracking perf A/B with GPU usage pending.
- COMMITTED 2aff37e8 (local): hang fix (StampWrites, side copy opt-in), tracking hardening, diags.
- TRACKING A/B after the fix (HEAVY 1-fps scene, same session, 2850 MHz): on 3.0/3.2/3.0 vs off
  1.2/1.3/1.3 fps (~+140%); fault handling ~2.0 s vs ~10-12 s per 2 s (summed over threads); emulator GPU
  compute ~365 vs ~110-175 ms/s; CPU 16% vs 10% of all cores. Windows GPU % read 0 because Get-Counter
  paths are localized on this German Windows -> ab_generic.ps1 now uses WMI
  Win32_PerfFormattedData_GPUPerformanceCounters_GPUEngine (English names). Next: port scanner thread.
- PROFILE (title, 7 fps, build226): GPU thread 52% CPU: 46% MasterSemaphore::Wait (readbacks), 37%
  DispatchIndirect thread-dims path (ReadGuestMemory -> download -> wait), 19% MaterializeResources/WalkSrt
  (what Senaxx's scanner thread would offload). Game thread 27% fault waits. USER chose: GPU-side
  thread-dims indirect dispatches FIRST, scanner port after.
- BUILT build228 (uncommitted): thread-dims indirect dispatch on the GPU: shaders/gpu_dispatch_threads.comp
  (BDA push constants, ceil(threads/size)) via add_gpu_blit_shader; RenderExecutor::RecordThreadDimsConversion
  (4096-slot ring, barriers before/after) -> vkCmdDispatchIndirect; dispatch_thread_dword region now 5 dwords
  (3 values + device address; shader loads from memory when the address != 0; uses_dispatch_threads forces
  physical addressing); SrtRuntime.indirect_thread_dimensions converts counts in materialization;
  BindSharedMemory converts too. Off: KYTY_GPU_THREAD_DIMS=0 or file C:\Dev\kyty_gputhreaddims_off.
  Testing: stability_runs.sh gputhreads 3, then same-session A/B with ab_generic.ps1.
  RESULT: 3/3 clean, max flush wait 0.3 s; A/B 8.2/8.2/8.0 vs 7.7/7.2/7.2 fps (+~10%); "writer in current"
  flushes 155 -> 83 /2 s. COMMITTED eb50373b (local). Remaining big wait: ~450 "writer submitted"
  flushes/2 s (~0.75 s) -> side copy retest (now safe with StampWrites) via flag kyty_sidecopy_on.
  GPU % readout: formatted WMI also 0 -> ab_generic.ps1 now computes from two raw readings
  (Win32_PerfRawData_GPUPerformanceCounters_GPUEngine RunningTime/Timestamp_Sys100NS deltas).
  Then: port the scanner thread.
- SIDE COPY retest (with StampWrites): 4.8/4.8/4.7 vs 4.7/5.0/4.8 fps -> no gain, 0 stale. STAYS OFF.
- GPU % readout (WMI raw + formatted) reads 0 for the emulator; USER: likely defunct after a crash,
  a reboot fixes it. Until then use the emulator's own "[diag] gpu compute time".

=== PLAN (decided by user 2026-12-16; follow this order, don't go in circles) ===
1. NOW: REDESIGN "honest completion + background readback" (user: don't measure first).
   Why: GPU thread ~46% waiting on GPU for readbacks, game thread ~27% on faults; the GPU is never full.
   Root cause: ReleaseMem writes guest labels immediately (graphicsRun.cpp write_label), long before the
   GPU finishes, so every CPU read of GPU data must fault -> flush -> wait -> download.
   Design: (a) after each submission completes, download the GPU-written data it produced in the
   background (write-tracking bitmap = only written pages of tracked ranges; untracked written ranges
   whole), publish to guest memory and unmark those pages -- only pages whose last write mark (stamped
   tick) is <= the completed tick; (b) write ReleaseMem labels only once their submission completed and
   its readback is published (like real HW; interrupts are already deferred); (c) page protection stays
   as the safety net for early reads. Behind a switch, old path kept.
   Open issues to design: which thread publishes (buffer cache is GPU-thread-only today; deferred
   ops vs priority ops), label bytes that are themselves GPU-dirty, games polling labels.
   DESIGN DOC: C:\Dev\KytyPS5\docs\readback-redesign.md (uncommitted). Decisions: publish on the GPU
   thread (priority op at completion -> GuestGpu::SendCommand -> publish + labels + interrupts);
   WaitRegMem reads through an overlay of queued labels (single host queue keeps GPU-side order);
   per-write sequence numbers so writes after a label in the same CB aren't published stale;
   switch KYTY_HONEST_LABELS. Phase 3 (tracked ranges) later: bitmap-driven copy, no bind protection.
   BUILT build229 (uncommitted): BufferCache::RecordReadback/PublishReadback (64 MB Download staging ring,
   ranges <= 4 MB, untracked only, write seq via NoteWriteSeq/NewestWriteSeq, "[diag] readback 2s");
   ReleaseMem (data_sel 1-3, label not GPU-modified) -> RecordReadback + overlay g_queued_labels ->
   priority op -> GuestGpu::SendCommand -> Publish, write label, TriggerInterrupt; WaitRegMem reads
   ReadLabel(addr) through the overlay. Env only (no run-time toggle: a late deferred label could overwrite
   a newer immediate one) -> A/B across boots. Smoke test running.
   Later: run-time flag C:\Dev\kyty_honestlabels_off made safe (a label at a queued address queues behind).
   A/B: 4.0/3.8/3.8 vs 3.7/3.5/3.7 fps; flush waits 0.6-0.7 s -> 40 ms; faults still ~13k/2 s (tracked heap).
   COMMITTED 21131bff (local): phases 1+2 + docs/readback-redesign.md.
   USER idea noted: copy cost just shifts -> copy only what the CPU reads (learn regions from faults),
   leave known readback regions unprotected, GPU writes into imported host memory (VK_EXT_external_memory_host).
   PHASE 3 BUILT (build231, uncommitted): tracked bindings bound like reads (SynchronizeBuffer is_written=false
   -> pages write-protected only, readable); not added to m_gpu_modified_ranges; collector shader
   shaders/gpu_tracked_collect.comp (one thread per bitmap word, copies set pages to a staging slot, lists,
   clears bits); BufferCache::RecordTrackedCollect at each honest label (16 slots x 1024 pages), published in
   the label command (PublishTrackedCollect); DownloadTrackedNow on emulator reads (ReadMemory) and game
   writes (InvalidateMemory, via SendCommandSync; MayBeTracked = 2 MiB coarse atomic map) after
   PublishPendingCollects. Switch KYTY_TRACKED_READBACK=0 / file C:\Dev\kyty_trackedreadback_off.
   PHASE 3 A/B: fps 4.0/3.7/4.0 vs 3.2/3.8/3.7; faults ~95 vs ~11.9k/2 s; BUT GPU writes ~300k heap pages/2 s,
   collector copies ~35k, 250-290k OVERFLOW (pages left unpublished -> stale risk) -> copying everything
   does not scale. Made OPT-IN (KYTY_TRACKED_READBACK=1 / file C:\Dev\kyty_trackedreadback_on), build232.
   NEXT = PHASE 3b "copy only what the CPU reads": tracked pages protected by default; a fault marks the
   page as read -> stays readable, collector copies only read-marked written pages (second bitmap filter).
   USER concern (2026-12-16): read set grows to everything as scenes change -> marks MUST EXPIRE: clear all
   read marks every ~1 s and re-protect (Windows has no user-mode read/accessed bit, so re-faulting is the
   only way to learn), plus a size cap (oldest expire first); collector overflow -> re-protect those pages
   (fault fallback, never stale). Worst case = phase 3 copy volume.
   Decide 3b from "[diag] read set 2s" (build232): distinct faulted pages per 2 s, overlap with previous
   2 s, ever-growing total. Pages = lower bound (512 KB fault windows hide neighbours), windows = upper.
   COMMITTED 07505247 (local): phase 3 opt-in + read-set diag.
   READ SET at title (phase 3 off, 3 min): ~11.8k tracked faults/2 s on only ~1,670 distinct pages (6.5 MB)
   in ~1,580 different 512 KB windows -> the same pages fault ~7x/2 s (about once per frame); ~89% of the
   pages are also in the previous 2 s; total since boot grows ~65 pages/2 s (55 MB after ~4 min).
   Pages are ~1 per window = scattered reads (true set between 6.5 MB and the windows' 790 MB, the window
   hides neighbours). Gameplay scenes not measured (needs user input).
   PHASE 3b BUILT (build235, UNCOMMITTED, opt-in same switch): RegionManager m_hot bits; tracked written
   binds use ForEachUploadRange(skip_hot) -> hot pages stay readable; read fault on tracked page -> MarkHot
   (cap 4096); collector = list of hot pages in bound ranges (one workgroup/page, copies if bit set);
   publish skips GPU-/CPU-dirty; hot pages kept out of m_gpu_modified_ranges (AddGpuModifiedExceptHot) --
   keeping them in caused EXIT "CPU dirty state conflicts with GPU dirty state" (PublishReadback 16 KB
   release check); renderCompute indirect-args zero-skip now also checks IsHot (phase 3 had that hole);
   memory.cpp ReadGuestMemory/TryReadBufferBacking route hot pages through ReadMemory; expiry 10 s after
   PublishPendingCollects (forcing downloads of expired pages cost ~1,800 flushed downloads per expiry).
   FINDING: hot pages are ~never GPU-written (4 pages published per 2 s): the 12k faults are on pages a
   heap binding only MARKS as written ("all clean" windows, ~0.07 ms each).
   A/B (title, same session): 3b ON 7.5/7.5/7.3 fps vs OFF 9.0/8.5/9.0 -> SLOWER. Faults 3.2k vs 9.3k/2 s,
   but fault time 890 vs 680-770 ms, flushes "writer in current" 540-790 (500 ms) vs ~75 (65 ms), pages
   kept per window ~8 vs ~0.2, GPU 3D 21% vs 24%. Cause of the extra flushes NOT yet known (hypothesis:
   game thread runs ahead and its remaining faults land on pages written by the unsubmitted CB) -> WRONG, see below.
   FLUSH DIAG (build238, uncommitted): "[diag] flush causes 2s" (site|submitted/current/unknown|newest small
   writer program) + "[diag] flush stack 2s" (dbghelp-resolved stacks of untagged GPU-thread reads);
   BufferCache::DiagReadSite tags (image heap, shader scalar reads, vertex attribs, cp indirect args).
   RESULT: 3b's extra flushes are NOT game-thread faults. They are SRT-WALKER LOADS (JIT walker code on the
   GPU thread during draw prep; runtimeLinker.cpp KytyExceptionHandler -> SrtWalkerLoadLength ->
   TryReadBufferBacking -> ReadMemory) faulting on GPU-dirty pages; each downloads a 512 KB window that
   contains pages of small writers 0x0f28200e45df66db (current CB, ~8-15 ms per flush, ~300 ms/2 s),
   0xd5009f68789143e6, 0xfb3ca6c727da6121, 0xa19405f3da6f63be (~800 walker flushes/2 s with 3b vs ~0 off).
   Likely why only with 3b: off, the game's cheap read faults clean those windows first (side effect).
   Baseline too: costliest per event = GPU-thread read of data written in the unsubmitted CB
   (0xfb3c... ~8x/2 s, ~11 ms each).
   RULED OUT (2026-12-16, build239, code removed): clipping fault windows to leave neighbour pages written
   in the open CB protected. A/B 3b off: 4.0/3.8/3.7 vs 3.8/3.8/4.0 (only ~22 windows clipped/2 s; the ~32
   open-CB flushes all need the requested bytes). 3b on: 7.2/7.0/7.2 vs 7.0/7.3/7.5; 33-55k pages left
   protected/2 s but the walker reads them right after ("submitted|0xfb3c" 400 -> 800-900): the SRT walker
   GENUINELY reads GPU-written descriptors (0xfb3c..., 0x0f28...) -> real CPU<-GPU dependency in draw prep,
   not false sharing. Only fixes: GPU-side descriptor handling, or reading them without a flush (e.g.
   readback after the writer's submission completes / side copy), or the walker deferring the draw.
   COMMITTED b1679758 (local): phase 3b opt-in + flush diagnostics.
   SCANNER PORT (2026-12-16): fetched Senaxx 6632a241 (git fetch by SHA, no remote added); cherry-pick -n
   conflicts in 6 files and 15 of 16 symbols it builds on are missing in our tree (HasGpuDirtyBytesShared,
   FindGpuCleanBacking/TryReadGpuCleanBacking, CanServeCleanRead, SetGpuReadDelegate, ProgramCache,
   DescribeGraphicsStages, SrtGpuFill, Pm4Execution constant_execution, ...). Merge base 72e4989b: ours
   +1146 commits, theirs +171 -> NOT a port, a reimplementation on our ResourcePlan/WalkSrt/
   MaterializeResources architecture (pipelineCache.cpp FindModule -> MaterializeResources -> WalkSrt).
   Cherry-pick reset (git reset --merge). Note: the scanner leaves GPU-written descriptor slots to the GPU
   thread, so it would NOT remove the walker flushes found above. Asked user how to proceed.
   USER asked how to fix the flushes / redesign: explained (CPU reads descriptors at record time, GPU-driven
   writes force flush+wait; fixes by use: shader-only -> GPU copy (Senaxx SrtGpuFill, compute only, 2.8 ms/
   frame), buffer desc -> BDA lookup, pointer/image/specialization -> GPU-side resolution = big redesign;
   speculation with conditional rendering = user decision). User chose: classification diagnostic.
   WALKER LOAD CLASSIFICATION (build242, uncommitted): SrtWalker.cpp ClassifyLoads at JIT compile
   (load site code offset -> uses: flat / desc4 / desc8 / condition / host-value / pointer), exception
   handler SrtWalkerNoteFault -> flush cause site "walker:<uses>".
   RESULT (title, 8-9 fps scene, 3b on ~= off): ALL walker flushes are FLAT (shader-only values):
   walker:flat|current|0x5df2cda7e3bf2dea 18x/2 s ~85 ms (~4.7 ms each, ~1 per frame),
   walker:flat|current|0xd18adac417c5bda2 18x ~12 ms, walker:flat+desc4|current|0xf733f4ddd4c445cc 18x 4 ms.
   No pointer/image/condition/host-value walker flushes. Rest = game-read-fault on 0xa19405f3da6f63be
   (submitted ~190x 60-78 ms + current ~20x 44 ms), game writes ~14 ms. Scene differed from the 3b runs
   (there 0x0f28/0xd500/0xfb3c walker flushes ~800/2 s; their class not measured).
   => GPU copy of flat slots (SrtGpuFill-style, for draws AND dispatches) would remove all walker flushes.
   SRT GPU COPY BUILT (build243, uncommitted): ClassifyLoads marks identity flat loads (UseFlat only, +
   flat offsets; UseFlatDerived excluded); handler: SrtGpuCopyCandidate (GPU-dirty, protected) +
   SrtWalkerDeferToGpu -> load completes as 0, (flat dword, address) -> snapshot.gpu_fills
   (MaterializeResources only); descriptors.cpp RebindBuffers -> BufferCache::CopyGpuDwords after the flat
   upload. Switch file C:/Dev/kyty_srtgpucopy_off. "[diag] srt gpu copy 2s". Smoke test running.
   USER DIRECTION (2026-12-16): "work towards getting closer to the real machine"; asked whether missing
   unified memory plays into it (yes: root cause of protection/upload/download/flush). Direction noted:
   (1) completion-time visibility (honest labels, done), (2) shared memory for CPU<->GPU shared buffers
   (import guest RAM via VK_EXT_external_memory_host so GPU writes land in guest memory; Senaxx data point:
   heap in system RAM 2-5 -> 5-7 fps), (3) readable-until-published for writes the game reads early
   (0xa194... game-read-fault waits), (4) GPU-side descriptor resolution.
   SRT GPU COPY RESULTS: smoke clean (100-120 dwords/2 s copied, no pure walker:flat flushes left). A/B (4 fps
   title variant): 4.0/3.5/4.0 vs 3.8/3.7/3.8; open-CB flushes 16-18 (35 ms) vs 31-35 (45-50 ms) -> small.
   Title scene varies a lot between boots (4 / 7 / 9 fps variants) -> walker flush mix varies.
   HOST IMPORT TEST (scratchpad/hostimport): VK_EXT_external_memory_host imports a view of a SEC_COMMIT
   section (like guest RAM) on 7900 XTX driver 26.11.2, 4 KiB alignment; GPU write visible via the second
   view even while it is PAGE_NOACCESS; CPU write -> GPU OK; PCIe ~25-28 GB/s. Machine has 31 GB RAM.
   DESIGN DOC written: C:/Dev/KytyPS5/docs/shared-memory.md (uncommitted): phase A = KYTY_SHARED_HEAP=1 imports
   the largest tracked buffer (2.7 GB heap) whole, no uploads/downloads/read protection; B learned placement;
   C GPU-side descriptor resolution. Open: overlapping imports, pinned-memory budget, derived caches signal.
   COMMITTED 467f6303 (local): SRT GPU copy + walker classification + docs/shared-memory.md.
   PHASE A1 BUILT (build244, uncommitted, boot switch KYTY_SHARED_HEAP=1 / C:/Dev/kyty_sharedheap_on):
   buffers >= 1 GiB with one contiguous backing run are created on imported guest RAM (Buffer import ctor,
   streamBuffer.cpp; memory type 3 = host visible|coherent|cached); no upload copies; DownloadBufferMemory for
   shared = wait for newest writer tick only; readback skips shared; host-read barrier on shared writes.
   Read protection KEPT (the SRT walker needs it: without it it would read stale GPU-written descriptors at
   record time -> A2 = separate protected emulator view, not built). Import of 0x1210000000 size 0xab000000
   (2.67 GB) WORKS despite maxMemoryAllocationSize 2 GB. Smoke clean.
   BOOT A/B (ab_boot.sh, 3 pairs): ON 7.8 / 3.2 / 3.5 fps vs OFF 11.7 / 11.0 / 8.7 -> WHOLE HEAP IN SHARED
   MEMORY IS SLOWER (material passes 194-291 vs 153-176 ms/s GPU time: heap traffic over PCIe ~27 GB/s).
   RULED OUT: whole-heap placement. Idea for phase B: heap as a SPARSE buffer with mixed residency (CPU-shared
   pages bound to imported host memory, the rest VRAM) -- feasibility (sparse bind of imported memory) untested.
   COMMITTED c5a1eb3e (local): phase A1 opt-in.
   SPARSE MIXED-RESIDENCY TEST (scratchpad/hostimport/sparsemix.cpp) WORKS on 7900 XTX: sparse buffer
   (SPARSE_BINDING|SPARSE_RESIDENCY + external HOST_ALLOCATION handle type) has memoryTypeBits 0xf incl.
   importable host types 1 and 3; vkQueueBindSparse binds [0,64M) VRAM + [64M,128M) imported guest RAM +
   rest VRAM in ONE buffer; GPU fill lands in guest RAM only under the shared part (guest view protected
   meanwhile), CPU write -> GPU round trip OK; granularity 64 KiB (alignment 0x10000); bandwidth VRAM part
   ~300 GB/s, shared part ~26-28 GB/s. => phase B possible: heap as sparse buffer, CPU-shared 64 KiB granules
   on guest RAM, rest VRAM. Still needs A2 (emulator view) to drop the game's read protection.
   A2 REPLACED by a cheaper idea (user chose "start with the walker"): WALKER SOFTWARE CHECK (build245,
   uncommitted): JIT emits before each guest load a test of the tracker's GPU-dirty bit (MemoryTracker
   RegionTable + GpuDirtyWordsOffset published by BufferCache ctor via SrtWalkerSetDirtyTable; region =
   addr>>22, bit (addr>>12)&1023; addr>>44 != 0 -> direct); set -> shared stub -> SrtWalkerSlowLoad (same
   logic as KytyExceptionHandler: GPU copy deferral / TryReadBufferBacking / plain load). Runtime switch
   C:/Dev/kyty_walkercheck_off; "[diag] walker check 2s". Exception path kept as fallback.
   RESULT: ~105k walker loads/2 s hit GPU-dirty pages (almost all FALSE SHARING: page marked, bytes not
   GPU-written -> the handler never unprotects, so each was an EXCEPTION before). Same-session A/B: on
   9.3/9.2/9.2 vs off 9.0/8.8/8.8 fps (+4-5 %), GPU 3D ~24 % both, no errors. Next: commit (ask), then
   phase B (sparse heap, CPU-shared 64 KiB granules on guest RAM, drop their game-side protection).
   COMMITTED 35040acb (local): walker software check.
   PHASE B BUILT (build246, uncommitted; boot switch KYTY_SPARSE_HEAP=1 / C:/Dev/kyty_sparseheap_on):
   device sparseBinding+sparseResidencyBuffer enabled (graphics.sparse_buffer_enabled); Buffer SparseTag ctor
   (sparse buffer, VMA dedicated VRAM for all + whole-range host import, initial bind all VRAM, granule 64 KiB,
   BindGranulesShared rebinds to import at same offset); RegionManager m_unprotected (UpdateProtection<is_read>
   filters it; SetUnprotected releases read watches of GPU-dirty pages); BufferCache: uploads/downloads skip
   shared granules (download of only-shared = wait newest writer); readback skips; NoteHeapReadFault (game read
   faults, threshold 2, cap 8192 granules) -> MigrateSharedGranules at labels (<= every 250 ms: Wait idle,
   download GPU-dirty pages of the granule, rebind, SetUnprotected). "[diag] sparse heap 2s".
   SMOKE: clean; 2504 granules (156 MB) migrated early, then 0 game read faults on the heap; faults ~1.3k/2 s
   (was ~12k); BUT walker:flat+desc4|submitted|0xfb3c 166x 553 ms/2 s (walker syncs now pay downloads that the
   game's cheap faults used to pre-clean -- same effect as 3b). Boot A/B running (ab_boot.sh sparse 3).
   BOOT A/B: ON 4.8 / 7.7 / 3.3 vs OFF 9.0 / 9.2 / 3.8 fps -> SLOWER. Causes: shared granules cost GPU time
   (material passes 243 vs 155 ms/s with 152 MB shared) and walker flat+desc4 syncs with waits (0xfb3c
   submitted ~110x 400-550 ms/2 s; 0x0f28 current 16x 333 ms with only 66 granules shared).
   COMMITTED as opt-in restore point (see git log "phase B").
   PATTERN (3b, clipping, A1, B all hit it): removing the game's cheap read faults moves the sync cost onto the
   GPU thread's walker at a worse time. Root: the heap is marked GPU-written on every bind (coarse), so the
   walker at record time sees pending writers everywhere. Real fixes: walker must not need GPU data at record
   time (phase C, GPU-side resolution) or SPECULATE (use the current guest value, verify on GPU).
   SPECULATION DIAG (build247, "[diag] walker speculation 2s"): sparse OFF: ~230-260 walker loads/2 s of
   PENDING GPU writes, 89-91 % unsynced value equal, 22-29/2 s DIFFER (>1 per frame; use masks 3 flat+desc4,
   8 condition, 10 desc4+condition). Sparse ON: ~700/2 s, 97 % equal, ~20 differ. => blind speculation NOT
   viable (a wrong draw every frame), and the walker's whole wait cost here is only ~110 ms/2 s. RULED OUT.
   NEXT: the ~12k cheap game read faults/2 s (~1.3 s game-thread time): each does SendCommandSync to the GPU
   thread even when it only unprotects -> measure queue latency vs work; maybe a game-thread fast path.
   FAULT LATENCY (high-fault title variant, ~6.1k remote faults/2 s): 515-540 ms waiting for the GPU thread,
   of which 360-400 ms queued while the GPU thread sat in MasterSemaphore::Wait; handling only ~120 ms.
   (Low-fault variant exists: ~500 faults/2 s -- boot again to get the high one.)
   FAST FAULTS IN GPU WAITS: COMMITTED ff4d4f19. GuestGpu::SendCommandSyncFast (fast queue + full fallback,
   first wins), MasterSemaphore::Wait polls 50 us slices and calls the service on the GPU thread,
   BufferCache::TryFastReadFault (settled window, no write bits, all tracked, no recording; guard range of a
   sync download; GC blocks). Switch C:/Dev/kyty_waitfaults_off. A/B: 3.8/3.8/3.7 vs 3.5/3.7/3.3 fps; fault
   handling 1.18-1.28 vs 1.29-1.40 s/2 s; only ~2.5-3k of ~13k served fast (rejections ~10): waits end before
   the 50 us poll. NEXT: shorter slice, serve after each wait, safe points (walker slow load, ObtainBuffer).
   MORE SERVICE POINTS COMMITTED f891022a: 20 us slices + after each wait + packet boundaries + walker slow load +
   ObtainBuffer entry. A/B 4.7/5.0/5.0 vs 4.7/4.8/4.8; 6.8-9k of ~12k served fast; game wait 350-400 vs 820-920 ms.
   PAGE PROTECTION COST (diag "[diag] page protection 2s", pageManager Protect timing): ~134k VirtualProtect
   calls/2 s, 13.9 GB, ~400 ms (heap re-protected on every bind, unprotected by every fault).
   LAZY PROTECTION (build254, uncommitted, boot file C:/Dev/kyty_lazyprotect_on): tracked written bindings join
   m_lazy_ranges -> clean pages get m_unprotected (no read protection at bind; tracker GPU-dirty stays for the
   walker/emulator); at every honest label (and interrupt-only ReleaseMem) RecordLazyScan copies the write
   bitmap of the bound ranges (m_lazy_pending) to staging; PublishLazyScan (before the label/interrupt) protects
   written GPU-dirty unprotected pages (RegionManager::ProtectWritten); downloads/fast path RestoreLazy (clean ->
   unprotected again); LazyScanNow (sync) before immediate labels / GDS. First smoke crashed: recursive region
   spin lock (SetUnprotected inside ForEachDownloadRange callback) -> fixed by collecting first.
   SMOKE 2: clean; game faults ~850/2 s (was 11-13k), fault handling 0.47-0.53 s (was 1.1-1.3), protection
   2.2 GB / ~240 ms per 2 s (was 13.9 GB / 400 ms). Boot A/B running (ab_boot.sh lazy 3).
   USER PRIORITY (2026-12-16 evening): after the lazy A/B, TEST ENTERING THE FIRST GAMEPLAY OR AT LEAST THE
   CINEMATIC -- "we have to get to a playable point which all this didn't lead to". Tool: older scratchpad
   164533292168\play_continue.ps1 (title -> Cross x3 -> Saved Game 1 -> Continue -> screenshots every 2 min,
   kyty_input.ps1 J = Cross). Known blockers from 12-13/12-14 (check if still there): first level load needs long
   driver compiles (cached afterwards); frozen cabin cinematic = audio/video desync at low fps (diag
   KYTY_AUDIO_SPEED=0.2 gets past it); OOM (textures heap-pinned); "depth target rediscovery replaced a bound
   image" crash; "GetImageResource ... dword 0 is not a valid runtime value" (0x1a04c58a9fbc2052) at level load.
   USER GOAL (2026-12-16): 60 fps for all of it (title, cinematics, gameplay) -- after reaching a playable point,
   measure and optimize in GAMEPLAY scenes (title variants 4-11 fps are not representative).
   LAZY A/B: 10.0/10.8/10.0 vs 9.3/11.5/4.0 (lazy boots never hit the 13k-fault 4 fps variant) -> COMMITTED
   6c5b2110, ON by default (KYTY_LAZY_PROTECT=0 / C:/Dev/kyty_lazyprotect_off).
   GAMEPLAY ATTEMPT 1 (scratchpad play_test.ps1: title -> Cross x3 -> Continue, screenshot/min): title 176 s,
   Continue -> level load; crashed at minute 5: Buffer ctor ErrorOutOfDeviceMemory size 0x14f1764000 (90 GB!)
   = descriptors.cpp size>=1 GB ClampRangeSize(span_holes=true) (PPSA18026 rule) spans sparse holes. FIX
   (uncommitted): span holes only up to 8 GB, else contiguous clamp ("[diag] buffer ...: descriptor span").
   AUDIO PACING (uncommitted, libAudio2.cpp): emulated audio clock integrates real time * speed, speed =
   clamp(presented fps / 30, 0.05, 1) smoothed every 0.5 s (Graphics::PresentedFramesTotal in swapchain.cpp);
   KYTY_AUDIO_SPEED fixed value overrides; "[diag] audio pacing". For the frozen-cinematic audio desync.
   ATTEMPT 2 = GAMEPLAY REACHED (2026-12-16 ~17:00): ~30 min level load at 0 fps (driver compiles), then the jungle
   at the Leap Attack tutorial prompt at 3-4 fps for 10 min, no errors (save 1 resumes right at that prompt, the
   cabin cinematic is not on this path). L2 (Z) + Triangle (I) via scratchpad combo.ps1 -> prompt gone, Logan
   moves (fps 0 right after: new shaders). Audio pacing active (clock 0.12-0.15). Span cap did not trigger in
   attempt 2. COMMITTED acbb7e4b (span cap + audio pacing). Keys: J Cross, I Triangle, K Square, L Circle,
   Q L1, E R1, Z L2, C R2, WASD left stick, TFGH right stick.
   NEXT: 60 fps work measured in gameplay (3-4 fps now): profile GPU thread / game threads / GPU passes there.
   2026-12-17 60-FPS WORK: level load re-check: GPU IDLE + guest queues EMPTY during the load (not driver
   compiles!), game threads spin/fault, audio pacing showed 0 fps -> clock 0.05 (20x slow audio grains).
   Hypothesis: the "30 min load" = audio pacing slowing loads that wait on audio. FIX (uncommitted): no frame for
   2 s -> audio clock real time (libAudio2.cpp AudioLoadSeconds). Testing load time (play_gp2).
   NEW DIAG (uncommitted): "[diag] frame breakdown 2s" (commandScheduler.cpp): fps, GPU busy ms/s from timestamps
   around every command buffer (union), GPU thread working/waiting-on-GPU/idle ms/s. KYTY_DIAG_FRAME=0 off.
   LESSON: don't rebuild while sampling a running emulator: the PDB is replaced, symbols vanish (kyty_emulator!?).
   RESULT audio-load fix: title 80 s (was 186-191 s), level load < 3 min after Continue (was ~30 min). CONFIRMED.
   One run (gp3) crashed 3 min into the load: AK::AudioMgr (Wwise) guest write at 0x13 (list node next = -1,
   lock cmpxchg [rbx+0x14]) pc 0x90016dbea, log C:/Dev/kyty_play_audiomgr_crash1.txt. Earlier AudioMgr crashes
   (12-13) at other pcs after ~75 min. Watch whether it recurs; the next run (gp4) loaded fine.
   TOOLS moved to C:/Dev/kyty_tools (scratchpad 164533292168 lost kyty_input.ps1 on 12-17): play_test.ps1 (-AtTitle),
   kyty_input.ps1 (rewritten), start_title.ps1, combo.ps1, profile_now.ps1, sampler (SAMPLER_FOCUS=func prints
   callers AND callees 3 deep), gpuclock. NOTE: TaskStop of a play script kills the emulator too (process tree).
   GAMEPLAY PROFILE (jungle Leap Attack, 4.5 fps = 222 ms/frame, build with draw timer):
   GPU busy ~700 ms/s (~155 ms/frame): material passes ~260 ms/s, other compute ~165, draws ~180, rest ~95.
   One material dispatch per frame = 75 split passes: ~40 cost 0.9-2.0 ms each (flat = shared caller over the
   full grid dominates), ~35 cost 0.002 ms -> ~50 ms/frame. Split dispatch CPU ~9 ms each (module find 4.8 ms).
   GPU thread saturated (~920 ms/s working): ~27% MasterSemaphore::Wait from SrtWalkerSlowLoad->ReadMemory->
   DownloadBufferMemory (walker reads data a SUBMITTED dispatch wrote; ~75 flushes/s ~3.4 ms each; flush cause
   walker:flat+desc4|submitted|0xfb3ca6c727da6121), ~20% SynchronizeBuffer SELF time (ObtainBuffer<-RebindBuffers,
   mostly draws), ~17% GetCompute/GraphicsProgram (FindModule, MaterializeResources->WalkSrt JIT ~10%).
   Timestamp diags cost ~5% GPU-thread CPU (driver writeTimestamp).
   IDEAS (not started): (1) SynchronizeBuffer: suspect huge (GB) bound ranges walking all 4 MB regions per call ->
   measuring "[diag] buffer sync 2s" (size buckets). (2) Material-pass workgroup compaction: pass 0 records a
   per-workgroup pass mask at the call chain, compaction kernel builds per-pass workgroup lists, passes 1+ dispatch
   indirect with workgroup-id remap (big recompiler change, could save ~40 ms GPU/frame).
   gp5: DEVICE LOST at the title (log C:/Dev/kyty_play_devicelost_title_1217.txt). My draw timer did
   vkCmdResetQueryPool INSIDE render passes (illegal) and frame diag a host reset without hostQueryReset.
   FIXED: compute = cmd reset (outside rendering), draws timed only with host reset. DON'T enable hostQueryReset
   just for diags: changing device features INVALIDATES THE DRIVER PIPELINE CACHE (12 s/pass recompiles seen).
   Same applies to --occlusion-queries (enables hostQueryReset) -> recompile once if tried.
   IDEA to A/B later: --occlusion-queries (game uses them; off = always visible, more GPU work).
   CACHE LOST 12-17 (gp6 hostQueryReset run saved a 20 MB cache over the 966 MB one); rewarm took ~45 min
   (title ~15 min at frame 1032, level ~20 min). SAFETY NET built: a save < half of the loaded size first renames
   the old file to .bak. BACKUP copy: C:/Dev/kyty_cache_backup (347 MB bin + 60 MB shaders, 12-17 11:05).
   GAMEPLAY buffer sync (old build): read >=1G 25k/s = 138 ms/s, <256M 48k/s = 15 ms/s; written negligible.
   CPU-DIRTY SUMMARY (built, A/B running): MemoryTracker::m_cpu_summary bit per 4 MB region (set while the region
   has CPU-dirty pages; regions not created count dirty); ForEachUploadRange skips read bindings > 16 MB over clean
   regions. Off: file C:/Dev/kyty_cpusummary_off (run time).
   NEXT GPU ITEM (script ready, scratchpad fpindex.py, NOT applied): exact fingerprint bits. Current 64 buckets
   (address bits 8..13): 62 of 83 material functions share a bucket -> passes run on neighbours' workgroups.
   New: 256 bits/workgroup + 64K table key=(addr>>8)&0xFFFF -> bit, CPU registers pass targets (1..255);
   file C:/Dev/kyty_fpindex_off fills old buckets (same SPIR-V, run-time A/B). Changes pass SPIR-V -> rewarm.
   SAMPLER HASH: gp8 sat at 1.5 fps with 62% of the GPU thread in SamplerCache::GetSampler unordered_map find
   (old hash_combine left high-field differences out of the low bits -> 64 samplers in few buckets; severity
   depends on bucket history: gp4 1.5%, gp8 62%). FIXED with a mixing hash.
   CPU SUMMARY A/B (gameplay, same session, 2 rounds): ON 6.0/6.0 fps vs OFF 4.8/4.8; >=1G read syncs 4 vs
   ~350 ms per 2 s; GPU 69 vs 65%. COMMITTED a5b4dfcb (with audio-load fix, sampler hash, frame diag, cache .bak).
   Gameplay now 6-7 fps: GPU busy ~680 ms/s, GPU thread working ~850 (waiting on GPU ~250), idle ~150.
   gp9: boot crash before title, Render Thread null global read (pc 0x90382d471, rcx=deadbeef00000007), log
   C:/Dev/kyty_play_bootcrash_rendernull.txt; next boot fine -> startup race, watch for recurrence.
   AFTER THE LEAP (gp10, 12-17 11:45): EXIT "depth target rediscovery replaced a bound image" (log
   C:/Dev/kyty_play_depth_rediscovery.txt). FIX (uncommitted, build267): PrepareGraphicsBindings repeats
   target find + RebindImages up to 5 rounds instead of exiting; RebindImages uses try_get (freed slots).
   "[diag] target rediscovery replaced a bound image: binding it again". NOT YET TRIGGERED in a test.
   gp11 fight (kyty_tools/fight.ps1: leap + Square taps): OOM 1 round after the leap: SAME VS 0x311b7ad8a3a9382c
   binding 12613 image slots (dense candidates, 3 on heap); bound 0 -> 12.5 GB in one burst, 6014 images
   16.9 GB, VMA heap 1 22.9/22.9 GB (log C:/Dev/kyty_play_imageoom.txt). So the cinematic OOM draw also blocks
   gameplay right after the first leap. Fix path per earlier notes: create only images actually sampled (GPU
   feedback bitmap per dense candidate, placeholder until created) - large; awaiting user priority.
   USER (12-17 ~12:00): build the sampled-textures fix first (before fps work).
   DIAG "[diag] many candidates" (ResourceMaterialization): the 12k table = resource 2 and 5 of VS 0x311b,
   12628 candidates, byte_keys=1, no pointer table, image_heap available, mip_mode None, CLASS STORAGE (image
   loads) -> heap refused (Sampled only) -> dense path = one VkImage per candidate. Also seen: buffer resources
   with 65536 candidates (buffered pointer tables) - CPU cost, separate.
   STEP 1 (build269, testing): HeapReadable(): read-only image loads (not written/atomic, unfiltered) may use the
   heap (OpImageFetch on sampled view, also BC formats); heap kinds forced to Sampled class in
   ApplyResourceSpecialization. KYTY_HEAP_IMAGE_LOADS=0 = old. Hope: reuses existing sampled images.
   STEP 2 (designed, not built): lazy heap elements: Rebind leaves new elements null + lazy bit (bit 19, element
   < 2^16, kinds from bit 20) in slot words; shader on lazy bit atomically ORs a feedback bitmap (BDA, device
   local, copied to host after submit); CPU creates marked elements and clears their slot bits.
   STEP 2 BUILT (build270, uncommitted): lazy heap elements. IR::ImageHeapLazyBit (bit 19); heap mapping words
   now 5 {count, slots lo/hi, feedback lo/hi}; EmitImageHeapLazy atomically ORs a host-visible (Download) 8 KB
   bitmap; ImageHeap::WantsLazy = no image registered at the descriptor base; TakeFeedback once per GPU tick wakes
   marked elements (-> m_pending) and clears lazy bits in view slots. Off: file C:/Dev/kyty_heaplazy_off or
   KYTY_HEAP_LAZY=0. "[diag] image heap lazy 2s". RESULT: works - title fine, 12 fps, 1.6 GB images (14-16k of
   ~18k elements stay lazy). BUT the VS 0x311b table STILL went dense (12627 slots) -> OOM at fight round 3
   (log C:/Dev/kyty_play_lazy1.txt). Added "[diag] heap refused resource" (build271) to see why.
   REASON: written=1 - VS 0x311b loads AND stores images through the same 41405-row table (base 0x11e0007aa0,
   the same table the material heap reads); tracking merged them into one Storage resource (log kyty_play_lazy2).
   STEP 3 (build272, testing): ResourceTracking::AddImage splits table-selected images into read-only and write
   resources (KYTY_SPLIT_TABLE_IMAGE_RW=0 = merged); PrepareBindings binds a written candidate of a >1024-entry
   table only if an image exists at its base (else null; "N storage table candidates left null").
   kyty_tools/play_fight.ps1: gameplay = frame > 2000 and fps > 0 three times (3000 was too high).
   STEP 3 RESULT (pf5): VS table on heap, NO OOM (3.85 GB, ~1030 images at the leap). Transient smear before the
   leap (lazy zeros in VS-read per-object data -> fake motion blur), fine after. Then FREEZE ~1 s into the leap:
   5 game threads 100% in read faults (HandleFault->ReadMemory->SendCommandSyncFast), GPU idle, no submissions
   (log C:/Dev/kyty_play_leapfreeze1.txt). Suspect: write rule dropped stores to textures this VS creates first.
   STEP 4 (build273): written table candidates now created unless block-compressed (BC can't be storage) and
   missing; "[diag] fault watch 2s" (renderContext.cpp, own thread: read/write/write-back faults + top pages).
   RESULT pf6: NO freeze (no read-fault storm), memory 8.9 GB / 2405 images; exit = "depth target rediscovery
   replaced a bound image" after my 5-round retry -> ping-pong (depth target vs sampled image of same memory).
   build274: rediscovery diag describes depth/color targets and the replaced binding (testing pf7).
   pf7: depth 0x113ac60000 2560x1440 D32 + a STORAGE candidate of the VS table at the same address (R32F): the
   table names every texture incl. this draw's depth buffer -> ping-pong. FIX build275: table write candidates
   that are depth images / bound targets (TextureCache::IsDepthOrTargetAt) stay null.
   pf8 RESULT: 30 fight rounds, NO errors, 8.4 GB / 2322 images, next tutorial ("Shred") reached = playable past
   the first fight. But ~0.4 fps in combat: 75% GPU thread in MaterializeResources intern_candidate (linear
   std::find per row, 41k rows x 12k candidates; symbol shows as vector<pair>::emplace_back via code folding).
   FIX build276: hash-map interning (same ordinals). Testing pf9.
   pf9 RESULT: 30 rounds clean, combat 4-5 fps once warm (helicopter scene reached), 8 GB images. Interning
   75% -> ~16%. COMMITTED 58a3623b (lazy heap, heap image loads, RW split, write-candidate rules, rediscovery
   retry, hash interning, diags). Remaining combat GPU-thread items: graphics pipeline creation during warm-up
   (~35% transient), image write-back waits (~19%), materialization ~16%.
   NEXT (per user): back to fps work; fingerprint exact bits (scratchpad fpindex.py) still pending.
- OTHER REPOS (checked 2026-12-17): upstream KytyPS5 main still d3e32515 (12-04); our branch = d3e32515 + 31.
  Senaxx unchanged since 11-17. No fork commit mentions Wolverine. Notable forks (same base d3e32515):
  PaN1C27/KytyPS5 main (93 commits, to 12-15): "Eliminate steady-state VkImage allocs, fuse buffer sync,
  accelerate SRT invalidation (RW5b)", "proactive async readback for hot CPU-accessed ranges", "Avoid blocking
  GpuThread on off-thread texture and writeback waits", "hash-intern indirect tables", "speculate clean bounded
  indirect tables", "emulate single-wave64 compute as two wave32", "replace per-dispatch global barriers with PM4
  compute sync". batatinhafcbatatinha-pixel/KytyPS5: WIP GPU-side SRT (= our phase C idea), "60 fps at 720p" for
  two other titles. SonicBSV arena branch: fault/readback tracing, adaptive semaphore spin, narrowed readbacks.
  rgb-collective: Linux "neo direct" (drive amdgpu with guest commands). Xx-LiDAF-xX: submit batching/occlusion.
  AnyPS5 (boykopovar, other emulator): Wolverine presents 4K frames; open #6099 = SAME dynamic-resolution RT
  variant memory problem (one host image per DRS step, 4.8x guest memory); #25529 image-table reuse fix
  (per-draw re-resolve of 2.5-5.7k-entry tables). No fps numbers. SharpEmu: active, nothing Wolverine-specific.
- FINGERPRINT EXACT BITS: same-session A/B at the prompt: material passes 183-215 vs 318-323 ms/s, GPU-wait
  44 vs 135 ms/s, fps 3.8-4.0 vs 3.2-3.8. COMMITTED c5f49518. Prompt fps is now ~4 (was 6-7 in gp10 this
  morning): GPU thread CPU-bound - profile: material materialization ~46% (FindModule 37%), sampler lookups ~13%
  (still), a folded string-hash-set symbol under SrtReadCapture::Read ~7.6%, ImageHeap Acquire/UpdateProbe ~11%.
  TODO: find what grew since gp10 (lazy heap probes? sampler calls?).
- PaN1C27 fetched as refs/remotes/pan1c27/main (93 commits on d3e32515). Ported idea of dca79b19: WaitWriteBacks
  from other threads -> GPU thread only Flush()es, caller waits WaitPriorityOperations (file
  C:/Dev/kyty_wbwait_old = old). Plus download ring 64 -> 256 MiB (KYTY_DOWNLOAD_RING_MB) for the combat
  AcquireMem->WriteBackImages->MapDownload waits (~19%). Build279 testing (wb1). Other candidates in their tree:
  8e758777 (RW5b steady-state VkImage allocs / fused buffer sync / SRT invalidation), 887470ca async readback,
  4ec7d365 PM4 compute sync instead of per-dispatch barriers.
  wb1 (build279): combat ran through: first fight -> "R2+L Sprint" section -> Logan DIED (fight.ps1 only taps
  Square) -> checkpoint reload WORKED (jeep explosion respawn), no errors. Combat A/B unusable (compiles).
  WBWAIT A/B at the prompt (wb2): 4.8/4.7 vs 4.8/4.5 fps -> no effect there (write-back waits rare).
  Prompt fps 4.5-4.8 with the 256 MiB download ring vs 3.8-4.0 in the fpindex run -> ring64 boot to confirm.
  NOTE: low SPIR-V overlap between boots = random title scenes needing their own material passes after today's
  shader changes (same pass -> same spirv across runs, checked); warm-up fades as the cache fills. Not a leak.
  SAVE CHANGED: the game AUTOSAVED at the death checkpoint -> Continue on save 1 now resumes at the "R2+L Sprint"
  section (not the Leap Attack prompt). New test spot.
  ring64 boot -> FREEZE at frame 3575 in that section: "[diag] fault watch 2s": ~1.6M "read" faults per 2 s, ALL
  on page 0x900000000 (eboot code; fault watch counts Execute as read). Log C:/Dev/kyty_play_faultloop_900000000.txt.
  CAUSE: PageManager applies Read/ReadWrite/NoAccess via ProtectGuestHostMemory -> ProtectMappedUnlocked, which
  strips EXECUTE from code pages; program memory is MapGpuRange'd, so a buffer binding spanning it gets the pages
  watched -> code page non-executable -> guest faults forever; BufferCache::ReadMemory does nothing for pages not
  GPU-modified. (Likely also the earlier leap freeze.) FIX (build280): MappedRegion.executable (from the map
  mode); ProtectMappedUnlocked upgrades Read->ExecuteRead, ReadWrite/Write->ExecuteReadWrite for executable
  regions. Ring A/B still pending (needs a warm, steady spot in the sprint section).
  ex1 (build280): no fault storm; exit 6 min in: FindModule EXIT_IF(!MaterializeResources) after "[diag] shader
  resource tracking: 0x1a04c58a9fbc2052 pc 0x39b8 GetImageResource dword 5 is not a valid runtime value; not in a
  material function: dispatch skipped" (log C:/Dev/kyty_play_matfail1.txt). FIX: FindModule returns nullptr ->
  retranslate. ex2 (build281): 10+ min in the sprint section, no errors, renders fine, 2-3 fps.
  COMMITTED 98972f38 (exec-permission + FindModule) and 115a07ef (wbwait port + 256 MiB ring; ring unverified).
  NEXT: ring A/B in the sprint section; then PaN1C27 8e758777 (RW5b) / 887470ca (async readback) evaluation;
  find the GPU-thread CPU growth (prompt 6-7 fps in gp10 -> ~4-5 now).
- PaN1C27 REVIEW: 887470ca (async readback of hot CPU-faulted blocks) = our phase 1-2 background readback +
  phase 3/3b hot pages (3b RULED OUT slower) -> SKIP. 8e758777 RW5b: image pool (measure churn first), SRT
  invalidation fast paths + fused GPU-write sync (their code, not ours) -> skip; "avoid unconditional map
  construction" -> APPLIED to our intern map (std::optional). Also removed my per-call DiagManyCandidates
  (std::function heap alloc per materialization).
- STEADY SPRINT PROFILE (build281, 5 fps, GPU ~8% busy!): GPU thread 43% GetGraphicsPipeline->
  CreatePipelineInternal (driver) in STEADY STATE, 17% AcquireMem->WriteBackImages->MapDownload waits, 14%
  materialization. VS 0x311b binds 3534 images (12745 slots) per draw as STORAGE: all existing write candidates
  incl. 2169 render targets (7 GB). Probably churns pipelines + layout transitions. The pf5 "freeze after
  dropped writes" had the exec-permission fault signature -> dropping table writes deserves a retry.
  build282: file C:/Dev/kyty_tablewrite_null = null ALL write candidates of >1024-entry tables (A/B tw1).
  tw1: boot inputs dropped at a compiling title -> main menu ran a steady 9 fps (CPU-bound menu = possible bench).
  Sprint section: ~700 slow compiles = NEW material functions as the area plays out (126/128 shared passes give
  identical spirv across runs -> deterministic, real coverage). The A/B there is unusable: idle Logan gets killed,
  reloads + compiles -> ~0 fps in both modes. PS 0xb13fb3b0503c4b1b also binds ~3.5k images (13276 slots).
  NEED: a steady CPU-bound test spot (main menu 9 fps?) or a scripted path that keeps Logan alive.
  MENU: save-slot/menu title scene is GPU-bound (GPU ~76%) and does NOT draw the heavy 3.5k-image shaders; no
  title scene in earlier logs drew them (first heavy draw always at ~7 GB images = in the level). PAUSE MENU
  (Enter = Options): heavy draws stop (0 in 20 s). Photo mode attempt: inputs dropped, game resumed.
  In-gameplay A/B kyty_tablewrite_null: on 3.2/4.0 vs off 1.8/3.0 fps (noisy), no errors. Profiles per mode:
  CreatePipelineInternal 17-43% in BOTH modes -> pipeline churn is NOT from the write slots. build283 adds
  "[diag] graphics pipelines created 2s" (count, ms, top shader pairs + module ids, cache size).
  RESULT build283: VS 0x311b + PS b13f/3de1 got a NEW module every ~2 s (table streaming changes the per-candidate
  write specialization) -> 0.85-1.3 s driver pipeline build each = ~2 s per 2 s. FIX build284: written tables
  > 1024 rows not specialized (null image, stores dropped; KYTY_TABLE_WRITE_SPECIALIZE=1 = old) -> pipeline
  creation a few ms per 2 s, no errors. COMMITTED 905afc51 (+ lazy intern map, pipeline diag, tablewrite_null).
  OPEN BIG ISSUE: every boot compiles ~200-700 material passes again at the SAME sprint scene: all 233 slow compiles
  of the nowrite boot had never-seen SPIR-V; the 116 (program, function code) pairs seen in both boots had
  identical SPIR-V -> the new ones are material functions whose CODE HASH differs per boot (suspect: absolute
  addresses embedded in function code, i.e. passes not fully address-independent). This blocks testing (20-40
  min warm-up per boot). Morning boots to the Leap prompt compiled ~6 -> check whether that area simply had
  fewer such functions. NEXT: diff two code versions of one function across boots.
  RESOLVED (12-17 evening): dumped pass function code (_diag/fn, build285) in boots C and D; compare_fn.py
  (kyty_tools) pairs by body with own address words zeroed: D's slow compiles = 20 (C 125), NONE with a body C had;
  336 shared bodies: 293 same spirv, 43 other cached specialization variants. => NOT nondeterministic: new material
  functions as the area plays + MY SPIR-V-CHANGING BUILDS today each invalidated all passes. Warm-up converges.
  STEADY SPRINT (boot D, after the write-table fix): 4-4.5 fps (was 2-2.5); pipelines 2 ms/2 s. New top cost:
  ImageHeap::Acquire ~31% (UpdateProbe 28%): "[diag] image heap 2s": 60-70M change probes / 2 s, table bytes
  427 MB (morning: 1.1 MB), reread 16M words, changed 4M words per 2 s. Suspect a huge, CPU-rewritten buffer
  registered as a table via HeapReadable (image loads). build286 logs "[diag] image heap: large table".
  RESULT build286: large table 0x10196c5400, 406 MB, step 32, count 13,329,056, root class 1 (SAMPLED), not
  written, dimension 5 -> NOT from HeapReadable; pre-existing heap path, specific to the sprint area (Leap prompt
  had 1.1 MB of tables). CPU rewrites ~0.65-4M words per 2 s -> 10-70M change probes -> ~30% of GPU thread.
  IDEAS (not built): cap/trim the table to the probed range actually holding valid T#s; cheaper change detection
  (compare 8-dword entries, probe once per changed entry not per word x view); skip probing entries whose slot
  stays null; or not heap-manage >64 MB tables (dense would fail: 13M > 65536 candidates).
  CAUSE FOUND: ImageHeap::Refresh widened a view's changed ranges to ONE span after 4096 ranges -> scattered
  rewrites re-probed almost the whole 406 MB table per draw. FIX build287: ranges stay separate (joined when
  adjacent); file C:/Dev/kyty_heapranges_old = old. COMMITTED 25f3df6e. heaprng boot: the large table never
  appeared (1 table, 602 KB) -> fix NOT yet measured with it; steady 6 fps in the sprint section (best so far).
- OTHER PROJECTS 12-17 night: GTA VI Xbox ports: none boots (dump lacks the exe); ivall/xcl DMCA-blocked 12-03;
  omonkeyz/xbox-emulator BLOCKERS.md: (1) exec-masked VALU writes as if-branches -> 47.9k branches/40k phis;
  select() cut it 7x -> OUR translator already uses selects (ExecLiveness etc.; material phis are genuine
  merges per earlier notes) -> covered. (2) sync PSO creation + GPU-sync waits = same as ours. (3) wave64 LDS
  races need barriers (cf. Senaxx 86151b72, our parked Logan arms/face issue).
- WAVE64 LDS SYNC (12-17 night): ported Senaxx 86151b72 (EmitLdsLaneSync in spirvEmitterMemory.cpp, KYTY_LDS_LANE_SYNC=0
  off), COMMITTED f6bebf9b. NO-OP ON OUR GPU: halves mode (lane_count 2) only when host_subgroup_size == 32
  (NVIDIA); RX 7900 XTX runs guest wave64 as one 64-lane subgroup -> 0 shaders changed. Logan's arms still near-
  black in the cabin title scene (screens _diag_screens/ldssync_3/_11) -> the parked arms/face issue has ANOTHER
  cause (skin shading?); RULED OUT: wave64-halves LDS race.
- DEVICE LOST at idle title (12-17 22:3x, log C:/Dev/kyty_play_devicelost_title2.txt): GPU page fault at 0x436000 =
  0 + 4 MB + key*4 -> MY c5f49518 read the fingerprint bit table without checking the buffer address. FIXED
  d4614d3d (load only when address set).
- SKIN (Logan arms/face dark; cabin + bar title scenes): RULED OUT (12-17 night): fingerprint skipping (file
  kyty_fingerprint_off -> still dark), fpindex buckets, call table truncation (whole 360000-row table read),
  left-out material functions (none), heap format refusals (diag "[diag] image heap refused descriptors" with
  reason > 3 = 0 in the bar scene; refusals are other-dimension entries only), ResolveSelectorKeys failures
  (recovered by "selector fallback", not skipped). NEXT idea: RenderDoc capture of the title scene (installed in
  Program Files) to find the pass that writes the dark skin; or compare with NVIDIA/Senaxx screenshots.
- USER 12-17 ~23:15: back to fps work (skin parked). d4614d3d changed ALL pass SPIR-V -> ~1000 recompiles over
  3 boots (title ~20 min, sprint 5-15 s per pass). SPRINT CRASHES (load/sprint): (a) "BufferCache: invalid buffer
  discovery request" once (sp5; stack diag added, not seen again), (b) "storage buffer range is unsupported" twice:
  CS 0x3944fc78b5864fe9 binds a WRITTEN hole-spanning descriptor of 5.8 GB (acbb7e4b allowed spans <= 8 GB, RDNA3
  limit 4 GB). FIXED cf68f94f (cap at the device limit). Test run sp8 (play_sp8.txt).
  Title (bar scene) ran 9-10 fps at the save-slot menu on this build.
  sp8 (cf68f94f): NO crash, sprint section steady 5.5-6.5 fps (after ~15 min of warm-up compiles at 5-15 s each).
  GPU busy ~540 ms/s (material 100, other compute 210, draws ~230 untimed), GPU thread ~890 ms/s working.
  GPU THREAD PROFILE (profile_sprint8.txt): MaterializeResources 42% incl (FindModule), WalkSrt 25% = ALL in JIT
  walker code (not slow loads), SrtWalkerSlowLoad/downloads/Wait ~15-17%, sampler map ~4%.
  Flush causes: walker:flat+desc4|submitted|0xfb3c 446x/251 ms per 2 s (+current 117 ms); readback 810 MB/2 s;
  read faults on 0xfb3c bytes are genuine (627 exact) -> known CPU<-GPU dependency (phase C territory).
  SPLIT DISPATCH COST: 79 passes, 8-9 ms CPU each (program lookup 6-7 ms = ~80 us/pass, module find ~5 ms),
  ~21 split dispatches/s (~3/frame) -> ~180 ms/s GPU thread; their GPU time is tiny (<0.02 ms/pass).
  NEW DIAGS (uncommitted): "[diag] other compute by program" (renderCompute.cpp, per-hash GPU ms/s; first look:
  0x46a9dd4051711346 21 ms/s in 10 dispatches, 0xfb3c 16 ms/s in 3751) and "[diag] srt walks 2s" (SrtWalker.cpp,
  per-plan TSC time, code bytes, flat reads, loads/walk). Run sp10.
  sp10 SRT WALKS: ~62k walks/2 s = ~480 ms/2 s (~24% GPU thread), ~4.8k walks/frame (mostly draws), bulk
  ~4-5 us/walk (~15 loads, memory-latency bound); a few plans 0.2-5 ms/walk = GPU-sync slow loads.
  GPU PER PROGRAM: CS 0x46a9dd4051711346 ~150 ms/s in 18 dispatches (~8 ms each, once per frame; title up to
  33 ms). = GAME'S GPU FRAME PACER: 1 thread, loops on S_MEMREALTIME until min(t0+delay(buf0[2]),
  (B>0 && A<prev_t0+B) ? prev_t0+B : A); A = absolute deadline (buf0[0..1]), B = min interval (buf0[3]).
  CAUSE: guest reference clock (RELEASE_MEM data_sel 3 / COPY_DATA refclock = Sync::ReadReferenceClock =
  host TSC scaled to 100 MHz) and shader S_MEMREALTIME (host GPU device clock, ReadClockKHR Device scope) have
  different epochs: offset ~65k-124k s -> A always "future" -> spin full cap every frame.
  FIX BUILT (uncommitted): commandScheduler.cpp ClockSyncCalibrate (scheduler ctor: 8 one-time timestamp CBs
  bracketed by host clock, +-26 us) + ClockSync (timestamp at every CB begin, host clock at submit, lower
  bounds, max over 15x2 s windows, monotonic + 1 s gates; KYTY_CLOCK_SYNC=0 off); sync.cpp Read(Host)ReferenceClock
  + offset. First version without startup calibration -> clock jumped back 34 h after first samples ->
  DEVICE LOST at title (TDR, no fault address). With calibration: title fine, BUT pacer now paces at 60 Hz:
  ~58 dispatches/s x 16.7 ms at the title (overlaps other work: GPU busy 585 < its 970 ms/s). Effect on fps
  unknown -> gameplay A/B clock sync on (clkon) vs KYTY_CLOCK_SYNC=0 (clkoff).
  RESULT: reference clock moved to GPU epoch -> LEVEL LOAD STALLS (14+ min at frame ~2700, GPU thread idle):
  game's CPU code relates the reference clock to CPU time. RULED OUT: changing ReadReferenceClock's epoch.
  clkoff baseline (same build, KYTY_CLOCK_SYNC=0): load normal, sprint 5.5-6.0 fps, GPU busy ~620 ms/s, pacer
  ~100 ms/s = 16.7 ms spin per dispatch (its cap), once per frame. Log C:/Dev/kyty_play_clkoff.txt.
  NOW (build304): SHADER-SIDE offset: Bindings::clock_offset_dword (2 shader-data dwords when
  ShaderInfo::uses_realtime_clock), EmitReadRealtimeClock adds them, RebindBuffers fills Sync::ShaderClockOffset()
  (measured by ClockSyncCalibrate + ClockSync, now only from completed submissions); reference clock = CPU
  clock again. Serialize.h field lists extended (ShaderInfo S, Bindings h). Run clkshader.
  ALSO in this build: garbage buffer descriptors with unmapped base bound as null (TryClampRangeSize, both
  oversized and sentinel paths in FindBuffers) instead of fatal "invalid address"; stack diag in ClampRangeSize.
  RESULT clkshader: load normal; sprint 6.5-7.5 fps vs 5.5-6.0 (clkoff), GPU busy ~480 vs ~620 ms/s, pacer gone
  from per-program list, render OK, no errors. COMMITTED a5eb055c (local).
  NEXT CANDIDATES (12-18 ~03:20): GPU thread ~950 ms/s now = CPU-bound: SRT walks ~24% (4.8k walks/frame, memory
  latency), split dispatch program lookup ~180 ms/s (79 passes x ~80 us), walker GPU-sync flushes (0xfb3c, phase C
  territory). GPU: material ~120 ms/s, other compute ~110, draws ~250 (untimed).
- GUEST CRASH (find1 run, build305 = a5eb055 + FindModule diag, 3 min into the load): game pc 0x9001f4a80 writes
  through a garbage pointer from a pointer array (mov r8,[rsi+rdi]; mov word [r8+0xfc],2), address -1. Log
  C:/Dev/kyty_play_guestcrash_find1.txt. Same family as the intermittent AudioMgr crash; watch for recurrence.
- 12-18 ~04:40 (user: "continue improving fps"). RULED OUT, reverted (patch kyty_tools/eager_prefetch_experiments.patch):
  (a) split-pass PREFETCH repeating: "split lookups 2s" = 0 prefetches, 0 stalls in steady play (no-op);
  (b) FindModule cost: pass find 2s = ~11k linked lookups/2 s (incl. draws' PS with call tables), materialize
      ~25 us avg, module matching ~0 -> split cost = materialization + call-source refresh (re-reads each pass's
      ~900-word function to detect code changes, ~34 us/pass) + binding, no duplicate work;
  (c) EAGER SUBMIT after programs whose output the walker read in the CURRENT CB (0xfb3c current flush ~8 ms
      once/frame): learned 13 programs, ~4.5k extra submits/s, GPU-wait 140 -> 95 ms/s, but fps A/B no
      difference (6-8 both; compile stalls dominate). Not worth it.
  AudioMgr guest crash (pc 0x90016dbea, write 0x13) RECURRED in eager1 load (log kyty_play_audiomgr_crash2.txt);
  plus pc 0x9001f4a80 crash in find1 -> 2 guest crashes in ~8 boots tonight, both during the level load.
  COMPILE STALLS: each run ~47 slow (5-8 s) pass compiles, all SPIR-V new to saved logs, but many pass modules
  repeat across runs -> warm-up after d4614d3d/a5eb055c (both changed pass SPIR-V) converging slowly as runs
  explore different combos. AVOID casual pass-SPIR-V changes (each costs hours of warm-up).
  CALL REFRESH (diag, reverted): ~10.8k RefreshShaderSource calls/2 s: walk 3 ms, call sites ~44 ms (copy of the
  shared 70-entry table per pass, each TableEntry owns a vector -> allocations; fix: share entries via
  shared_ptr), code check ~55 ms (re-reads ~570 words per linked function every call; could cache per frame).
  Together ~50 ms/s (~5% GPU thread) -> small win, not done yet. Split dispatch now ~15 ms CPU (82 passes):
  module find ~8.6 ms (~100 us/pass materialization: walk ~1/3, rest allocations/specialization vectors/hash
  maps) = the larger block; needs restructuring (share dispatch-level materialization across passes).
- USER 12-18: "Do the restructuring". DEVICE LOST (TDR, no fault address) in mat1 load (a5eb055c + section diag),
  log C:/Dev/kyty_play_devicelost_mat1.txt; first in ~7 boots of a5eb055c. Suspects: shader clock offset, null-
  bound garbage buffers (a zero count/stride from null could loop forever). Runs now with KYTY_BREADCRUMBS=1.
  AudioMgr crash (pc 0x90016dbea) 3x tonight (eager1, mat4 + earlier crash2), all in level loads; crash1 (12-17)
  came with a5b4dfcb (real-time audio while frames stall). Hypothesis: many compile stalls in loads -> audio clock
  switching paced/real-time exposes a Wwise race. Not fixed.
  MATERIALIZATION SECTIONS (diag, uncommitted): FindModule<true> covers split passes AND draws' PS with call tables
  (~10k/2 s, mostly draws). Mixed per call ~39 us: walk 13, images 12 (0.9 indirect), samplers 12.5, buffers 0.4,
  build 0.7. Split dispatch: refresh almost all pass 0 (call-table parse 2.5-4.3 ms/dispatch), pass 0 find ~1.6 ms,
  passes 1..N find ~11-13 ms. Run mat5 separates passes vs draws.
- HANGS (12-18 midday): 3 TDRs in ~17 boots since a5eb055c (mat1, hang3944 = indirect fill CS 0x3944 whose thread
  counts come from CS 0x74a3cd02e412613d's 0x80-byte args blocks, h3 = indirect CS 0x78272daf629b667c). NONE of the
  hang logs has garbage-descriptor markers -> null-binding NOT the cause. Batch KYTY_CLOCK_SYNC=0 (shader clock
  offset off) x6 (stability.ps1, KYTY_AUDIO_SPEED=1): 6/6 clean (weak evidence, p~0.3 by chance). Suspect: a
  clock-reading shader turning elapsed time into work counts. Next run logs "[diag] clock reader" programs.
  STEADY pass materialization (nosync2, 7.5-8 fps): ~2200 passes/s, ~55 us each (~12% GPU thread), WALK ~44 us
  = 80%; indirect descriptors cheap in steady play (heap); at load indirect (dense sampler/image tables) = 81%.
  Resources per pass ~95% the caller's (buffers 101023/446, images 66514/5705, samplers 27877/5497 per 2 s).
  BUILT (uncommitted, build325): content-validated DENSE-TABLE MEMO in MaterializeIndirectDescriptor (samplers +
  images; key base/size/offset/stride/children/read_dwords/dword_count/normalize signature; replays candidates +
  mapping if the bulk-read words match; KYTY_DENSE_MEMO=0 / file kyty_densememo_off). Diag "big walker plans".
  RESULT memo1 (clock sync on): memo ~2900 hits/1 miss per 2 s (hits on FUNCTION tables across dispatches; caller's
  dense tables: none); fps A/B noisy (compile stalls), ~6.2 vs 6.0 -> small. Render OK. COMMITTED c4cd8f03.
  CLOCK READERS: only the pacer 0x46a9 reads S_MEMREALTIME (title + gameplay). So KYTY_CLOCK_SYNC=0's effect on hangs
  can only be the PER-CB TIMESTAMP QUERIES (reset+write at every CB begin; slot reuse while in flight possible when
  CB handles are reused) -> REPLACED (build326, uncommitted) by a tracker thread: ClockProbe (own pool, 1 query,
  fence) every 0.5 s, lower bounds, max over 60 samples (30 s); startup calibration unchanged. Drift measured
  ~15 ppm (+10.6 ms in 12 min). Batch clkthr x6 running (stability_clkthr.txt).
  WARM CACHE: nosync boots 2-6 had 0-2 slow compiles (boot 1: 54) -> stalls = new content only.
  RESULT clkthr batch (tracker thread, clock sync ON): 6/6 clean, 4-11 fps. COMMITTED ae77232f (hang fix).
  Tracker verified: offset rises ~2.5 ms/min in sub-ms steps (log every 60 s).
  WALK SPLIT (walk1): pass walk section = WalkSrt itself (~46 us/pass, ~300 dependent loads, ~150 ns each: data +
  dirty-table lookups, latency-bound); read-list copy ~0. Indirect descriptors per pass are FUNCTION-owned (caller's
  ~1.7 ms/2 s). Steady pass materialization ~110 ms/s. Restructuring options (not started, asked user):
  (1) materialize passes 1..N in parallel worker threads (needs GPU-thread-only paths made safe: image heap Acquire,
  BufferCache reads/downloads via SrtWalkerSlowLoad); (2) share the caller's walk across passes (caller srt_reads as
  a common prefix, suffix walker per pass) - big change. Each <= ~10% fps.
  USER chose option 1. BUILT + COMMITTED 600c9ffa: split-pass PRE-WALKS on worker threads (PrewalkPool, cores-3
  max 6; collect passes 1..N in prewalk mode, PrewalkSrt in worker mode; slow loads/faults -> bail -> GPU thread
  walks; runtimeLinker handler worker check). Result: ~1.0M pre-walks, 5 failed; split dispatch CPU median 22.6 vs
  32 ms (off) in a heavy scene; render identical on/off. fps A/B swamped by compile stalls. KYTY_SPLIT_PREWALK=0 /
  file kyty_prewalk_off. Stability batch pw x4 running.
  pw batch: 3 ok + 1 HANG (pw3: indirect CS 0x78272daf629b667c, same as h3) -> clock per-CB queries were not the
  whole cause; since tracker: 1/10 boots hang, before 3/17.
- 0x7827 HANG HUNT (12-18 afternoon, user OK): thread-dims indirect; args in the 2.7 GB heap (0x12xxxxxxxx), page
  not GPU-written -> CPU-written args. 6400 GPU readbacks of its args: all sane (64..368 threads). Buffer merge
  (ResolveOverlaps) defers deletion until the tick is free -> not a use-after-free. Hole-span (>8 GB, bound
  contiguous) events: no correlation with hangs (3 of 4 hang logs have none). NOW: opt-in GPU detector
  KYTY_DIAG_THREADS_GUARD=1 in gpu_dispatch_threads.comp (groups > 2^26 -> empty dispatch + report {threads, address,
  cs}) printed "[diag] ABSURD thread-dims dispatch"; batch "guard" x8 running (diag only, not a fix).
  RESULT guard batch: 8/8 clean, 0 absurd events, fps 1-15 (boot 8: 15 fps, boot 3: 11). Since the tracker fix:
  1 hang in 19 boots (pw3, 0x7827) vs 3/17 before. Remaining hang mechanism unknown (maybe not absurd dims).
  Diags committed (opt-in). Test env for batches: KYTY_AUDIO_SPEED=1 KYTY_BREADCRUMBS=1 (+guard).
   Diag "[diag] tracked collect 2s". Smoke test running.
2. LATER: port Senaxx draw-prep scanner thread (6632a241; ~19% of GPU thread = SRT walks; their +9-13%).
3. LATER: material-pass splitting cost on AMD (NVIDIA runs unsplit ~30 fps in game per #1975).
Rejected/done: side copy (no gain), wide windows (opt-in, suspected crashes), CPU thread-dims path
(replaced by GPU conversion eb50373b).
  USER: the absurd-dispatch guard is NOT a fix -- diagnostic only; fix the root cause, then remove the
  guard (or keep it strictly as opt-in diag), never commit it as the solution.
  NOTE: a crashed boot leaves start_title.ps1 waiting up to 600 s -> an old stability script can linger
  and watch the NEXT script's emulator. Check for leftover tasks before starting a new series.
- USER (2026-12-15): after the reboot_track stability test, report and FREE THE GPU; when told to
  continue, look into porting Senaxx's draw-prep scanner thread (6632a241).
- RENDERING (user report 2026-12-14, parked, don't act yet): in every press-X title scene with Logan his arms
  and face render wrong and sometimes flicker; in the palm-tree title scene the palm trees flicker in and out.
  Related to the earlier "dark skin / flicker on save-slot screen" report (memo build). Possible suspects when
  picked up: async pass compile (skips passes; only in KYTY_ASYNC_PASS_COMPILE runs), left-out unlinkable lanes
  (pass-0 change 2026-12-14), split-pass lane kills, image heap. Check against a sync, deterministic run first.
  User has NEVER seen these render correctly in this emulator, so it may never have been correct (likely
  predates the 2026-12-14 changes; don't assume a regression).

State 2026-12-12:
- Root cause of missing geometry: guest wave32 mesh shaders run 64 lanes wide on AMD, so subgroup votes mixed two guest
  waves and GS_ALLOC_REQ was skipped (0 primitives). Fix = "wave32 clusters" in backend/spirv (env KYTY_WAVE32_CLUSTERS, default on).
  UNCOMMITTED, together with diagnostics (mesh counters KYTY_DIAG_MESH_COUNT, probes, MS dumps, log rate limits).
- With the fix on, runs usually hit ErrorDeviceLost (Windows LiveKernelEvent 0x141 = GPU timeout/hang) ~1.5-3 min in;
  with it off, no crash. Once (run skip_mC) it did not crash and the title showed a rendered forest at 7 fps.
  NOT the material shaders: the crash runs never even compiled 0xcfd54afe3cfc3907, so "skip_mC fixed it" was luck.
  Guest s_barrier in the mesh shaders sits at top level (not divergent). Culprit dispatch/draw still unknown.
  KYTY_DIAG_SKIP_PASS=<addr>:<a-b> / :!<a-b> (uncommitted) skips / runs only split passes of one shader.
- The shader store _PipelineCache\PPSA03671.shaders is not keyed by emitter/env switches: delete it between A/B runs.
- A device-lost on 2026-12-10 left the GPU hung; Windows wrote a 0x141 watchdog dump every minute (31 GB in
  C:\Windows\LiveKernelReports\WATCHDOG) until reboot and filled the disk. Run script now refuses to start / reports when that happens.

SOLVED 2026-12-13 16:30: the device lost was guest wave32 PIXEL shaders (task draws' G-buffer PS) running in 64-lane
host subgroups -> ballot/waterfall loops never retire lanes 32-63 -> infinite loop -> later waves stall at exp -> TDR.
Fix: shaders.cpp requires requiredSubgroupSize=32 for wave32 PS (graphics.pixel_wave32_enabled, KYTY_PS_WAVE32=0 off;
subgroupSizeControl feature enabled for it). 5/5 ten-minute runs past the old crash point clean; title renders.
Committed as f3472d2b and pushed to fork gomork/KytyPS5 (branch wolverine-amd-fixes) on 2026-12-13.
2026-12-13 evening: reached in-game (first cutscene, Logan close-up) via title -> hold Cross 3 s (kyty_input -Keys J
-HoldMs 3000) -> Saved Game 1 -> Continue. Uncommitted fixes after f3472d2b: ShaderCalls.cpp leaves out table targets
that are not code (unknown family, unsupported opcode after full decode, EXP/VINTRP in compute; ShaderSource.stage),
descriptorHeap grows pools (x2 up to x64), StreamBuffer::Copy names its caller on overflow (64 MiB stream buffer
overflowed once during load, not reproduced), ShaderCFG prints 16 instructions before an unsupported one.
First level load: ~60 min of AMD driver compiles of material passes (up to ~65-90 s per pipeline); cached afterwards.
Committed fcb43e86 (load fixes) and pushed. Paused 2026-12-13 ~21:50 at user's request (needs the GPU).
Framerate work, UNCOMMITTED: per-pass materialization memo in pipelineCache.cpp (MaterializeMemo, KYTY_MATERIALIZE_MEMO=0
off), phase timing + memo hit/miss/reason counts on the [diag] split dispatch line, descriptors.cpp MIN_LOD fix for
write-only storage textures (+ no min_lod on storage views). In-level 78-134-pass material dispatch: ~0.9 s program
lookup = source refresh ~170 ms + materialize (images ~90, samplers ~30-660 ms). Memo misses are due to changing user
data (and some dispatch inputs), never memory/heap. Next: run to title, read "[diag] memo user data miss" lines (built
already) to see which dwords change, then key the memo on what materialization actually uses.
2026-12-14 (UNCOMMITTED, verified at title): BufferedTableVsharp caches the 5.76 MB call table per dispatch
(call_table_generation) + function->pointers index + replays captured read ranges (t_capture_ranges);
ShaderCalls SameLinkedEntries: split passes relink only when their own entries change. Split dispatch CPU
~0.9 s -> 10-18 ms. Memo (rekeyed on SRT walk output) never hits (per-object ring pointers) -> remove before commit.
Level is now bound by AMD driver compiles: ~1 new material pass per dispatch, 26-37 s each (caches DO persist).
Root cause of slow compiles (option "smaller modules", user chose to investigate): the caller shader needs 256 VGPRs +
107 SGPRs and spills (guest uses 144 VGPR/102 SGPR); RGA --livereg: ~200 VGPRs live through the whole shader because
EXEC is modelled as data (every VGPR write = select(exec,new,old) -> every guest reg live to the end). Removing ~1900
selects in the main loop -> 52 VGPRs, 0.7 s. Not the fix: bounds-check branches, AND-chain dedupe, undef phi inits,
opt flag, outermost-exec folding (only 21 selects outermost). Fix would be an exec-liveness pass (drop select when
inactive lanes never read the old value) or real control flow for divergent regions; alternative = async compile.
2026-12-14 later: wrote the exec-liveness pass (ir/passes/ExecLiveness.cpp, UNCOMMITTED, KYTY_EXEC_LIVENESS=0 off,
KYTY_DIAG_EXEC_LIVENESS=1 explains kept selects). BDD version blew memory/time; now DNF literal sets (AnyPS5-like),
fast (<0.25 s). Resolves 20-80% of selects in many shaders but only ~4% (229/5947) in the material shaders: their
selects are genuine if-then merges read afterwards by more lanes (missing leaves = v_cmp data compares), so no sound
liveness pass fixes their 256-VGPR compile time. Lessons: AND/OR refinement must be one-sided (guard = arg0);
weak BDD hash caused hours-long hangs; VEH may turn host stack overflow into a spinning thread.
ROOT CAUSE of the 25-35 s material-pass compiles (found 2026-12-14 via harness): spirvEmitterMemory.cpp
DefineIndirectBufferFormats -> "convert_indirect_buffer_format", a 78-format OpSwitch (1783 instr, 350 blocks) inlined
7x per material shader (BUFFER_LOAD_FORMAT on IndirectBuffer with runtime V# format). Driver ignores DontInline.
Pruning the switch to 12 formats: 34.7->8.5 s, 33.2->8.3 s, 24.1->6.2 s (VGPRs unchanged). Stub: 6.8 s.
COMMITTED and PUSHED to fork 2026-12-14: ef1bd53f decoder, d5c713e1 split-dispatch call-table sharing + relink
only on own entries, 6252df31 MIN_LOD. Memo/diag dropped; ExecLiveness.* untracked, not hooked up (backup in
scratchpad\wip_backup). User saw skin flicker dark/normal on the bar title scene with the memo build; cleaned build
renders the cinematic close-up correctly (memo is the likely cause, unproven).
Table-driven decoder details: table-driven decoder in spirvEmitterMemory.cpp DefineIndirectBufferFormats
(two Private uvec4[78] constant tables + branch-free NormalizeFormatComponentDynamic in spirvEmitterMemoryHelpers.cpp,
Builder::DefineGlobalVariable with initializer). Verified bit-identical vs old decoder on 1.31M inputs with
scratchpad\spvbench\spvinterp.py + compare_decoders.py. Material pass 34.7 s -> 7.5 s offline, 10-17 s in game;
title renders correctly. Backup of old file: scratchpad\spirvEmitterMemory_before_tables.cpp.
Register pressure (256 VGPR) is a separate issue: ~800 vector loads from resource emulation (BDA page-table loads
with nested ifs, flattened SRT), not EXEC; NonWritable decorations did not scalarize them.
Upstream refs: KytyPS5 #2795/#1295 (local select forwarding), #2119 async compile (compute excluded);
SharpEmu #1040 wraps VALU runs in if(EXEC); AnyPS5 MaskedSelectEliminator (GPL-2.0, same idea).
Tools: scratchpad\spvbench (offline driver compile timer + stats + ISA via VK_AMD_shader_info, layout.py),
scratchpad\rga (RGA 2.15, `rga -s vulkan -c gfx1100 --comp x.spv --livereg out`). Dumped modules: install\_diag\CS_*.spv.
2026-12-14 evening (UNCOMMITTED, paused at user's request to free the GPU): dense sampler path (bulk read + hash
interning), persistent check cache in ShaderCalls.cpp (source refresh 41-46 -> 2-4 ms per split dispatch), decoder
failures recorded (RecordDecodeFailure) instead of EXIT -> CS dispatch skipped / table entry left out, TTMP read as 0,
VMA image retry without budget, imageInfo.cpp logs format/tile/size on "no tiled layout" (seen once at level load).
Level now ~3 fps, CPU-bound (GPU 33%). Stack sampler (scratchpad\sampler\sampler.exe pid secs symdir tids) shows
GPU thread 48% in ImageHeap::UpdateProbe. Counters ([diag] image heap 2s, imageHeap.cpp) show the cause: ~500k
probes per 2 s from only ~10-25k changed words, because Refresh widens each view's changed_begin/end over all
scattered changed runs -> re-probes the whole span. NEXT: track changed runs (or probe per run) instead of one span.
Still open: "GetImageResource/GetSamplerResource dword 0 is not a valid runtime value" for 0x1a04c58a9fbc2052
(pc 0xab8c / 0xac44) at level load -> ends runs. start_title.ps1 now waits for frame>1250 only (title shows fps 0).
TaskStop on play_continue.ps1 also kills the emulator.
2026-12-14 late (UNCOMMITTED, paused for GPU): ImageHeap changed-runs fix done (probes 500k -> ~8k per 2 s, level
3 -> 5-7 fps). FROZEN CINEMATIC: cabin close-up (Logan) never advances in any run; frames render at 5-7 fps (GPU
queues hand off fine, "Switch To Async/Graphics Pipe" slots cleared by release_mem every ~0.2 s; earlier 22 s
stalls were intermittent). Without --readback-* / --sync-raw-image-buffers the game hangs before the title
(frame 1113, GPU idle) -> game logic reads GPU results on the CPU. Hypothesis under test: cinematic waits on a
GPU-written tiled image > 64x64 (SmallTiledReadbackTexels); env KYTY_TILED_READBACK_TEXELS (textureCache.cpp,
diag) raises it and logs "[diag] tiled GPU-written image not read back". Next run: KYTY_TILED_READBACK_TEXELS=262144.
Issue #2477 (RTX 4090) reports reaching gameplay. Other blockers: "depth target rediscovery replaced a bound
image" (descriptors.cpp:928) ended 2 of 3 runs; VRAM: ~all textures heap-pinned (heap_refs) so GC can't evict
-> one run hit 22 GB OOM. Tools: scratchpad\sampler\{sampler,dump,rip,peek}.exe; --printf-direction Console
also enables verbose HLE logs. Diag added in graphicsRun.cpp (wait release/slot writes), textureCache.cpp.
SOLVED 2026-12-14 21:13 (cause): frozen cabin cinematic = audio/video desync from low fps. Audio runs real time,
game sim slower; dialogue ends, cinematic waits forever. KYTY_AUDIO_SPEED=0.2 (libAudio2.cpp, diag: scales the
AudioOut2 clock, disables host pacing) -> cinematic plays past it to "PRESENT DAY". Real fix = frame rate.
Compile caching checked: driver cache works (seen SPIR-V compiles fast); every slow compile is a NEW pass module,
likely from varying specialization counts (images i22/i27, samplers s7/s72). Next agreed order: (1) bucket
specialization counts so modules repeat across runs, (2) fix OOM + depth-target crashes, (3) frame rate.
SplitGroup already defaults to 1 function per pass (don't re-propose "stable grouping").
2026-12-14 late, compile caching RESOLVED as far as caching goes: pass 0 used to link the lowest-address function
+ kept unlinkable lanes alive via address LITERALS -> new shader every run; now unlinkable lanes die
(ShaderCalls.cpp, KYTY_SPLIT_KEEP_UNLINKABLE=1 = old) -> 0 slow pass-0 compiles. Compile lines now carry
spirv/layout/pass ([diag] cs #...). Verified A/B: driver cache hits whenever spirv+layout repeat; material address
does NOT affect spirv; remaining slow compiles = new (function, resource specialization) combos. Specialization
= full list of the pass's materialized buffers/images/samplers with properties (counts AND per-resource fields
differ) -> rounding counts won't help. Next proposed: background (async) compile of split passes, skip pass
until ready. Resource-tracking error (GetImageResource dword 0, 0x1a04c58a9fbc2052 pc 0xafc4/0xab8c) ended run B.
Open: performance; performance (7 fps title; split material dispatches up to 175 passes at
~1.4 ms "module find" each); an AK::AudioMgr guest access violation after ~75 min in two runs.

Findings 2026-12-13:
- Crash needs clusters on for task-draw (indirect) mesh shaders (KYTY_WAVE32_CLUSTERS=2 = off for those: no crash in 2x75 min).
  Main suspect draw: MS 0x9439d0f68aa4828a @11d0134500. Its S_TRAP bounds checks never fire (probes).
- Crashes happen only in the first ~1-3 min; a run that gets past that stays stable (one ran 7 h with clusters fully
  on and showed the full forest title screen, 7 fps). NOT a cold-shader-store effect: a warm-store run crashed at 95 s.
  Cold-store run 2026-12-13 10:37 left the GPU hung (restart needed); other crashes recovered.
- Ruled out 2026-12-13: CPU reusing memory early (KYTY_DIAG_SYNC_SUBMIT=1, wait after every submit, still crashed);
  large meshlets (run alloc_9439 crashed with max 54 prims, 0x9439 = 98% of allocations); S_TRAP checks.
  Remaining: GPU-side fault/hang inside MS 0x9439 under clusters in early frames. Next idea: RGD hardware crash analysis
  to get the faulting instruction. Diag env added: KYTY_DIAG_MESH_ALLOC_HASH (per-shader alloc counters 7-9).
- 2026-12-13 afternoon: KYTY_DIAG_TASK_CULL=1 (task-draw mesh shaders run but cull all primitives) -> 3/3 runs stable
  (10 min each, incl. 128/256 meshlets). So the hang is downstream: raster/PS/render targets of the task draws.
  RGD crash 2 had PS waves of those draws stuck at exp mrt0/mrt1 right after exp mrtz (PSO 0x46e06e67b89c371d,
  0xd1b746c3a03357d7, 0x4fb59ce438f7a505). Code comment: KYTY_MESH_SUBGROUP_SIZE=32 also lost the device -> not the
  cluster code. RGD capture with KYTY_DIAG_DRAW_LABELS=1 now crashes amdvlk64.dll at startup; capture without labels works.
- KYTY_DIAG_TASK_NO_PS=1 (task draws without PS): 3/3 stable. KYTY_DIAG_TASK_ZERO_PARAMS=1 (task mesh params = 0):
  crashed at 100 s (GPU hung) -> not garbage interpolants. KYTY_DIAG_PS_TARGETS=1 logs PS/target setups: task draws are
  G-buffer (4-5 MRT, some z-export/kill), same targets and some same PS as direct mesh draws.
  Open idea: TDR from heavy fill (garbage/huge positions -> big triangles x heavy G-buffer PS); measure safely with
  TASK_CULL plus per-vertex position stats.
- FOUND 2026-12-13: task-draw mesh shaders output NaN/Inf positions for 0.73% of vertices (direct mesh draws: 0).
  PS5 discards primitives with NaN/Inf vertices; Vulkan undefined -> likely huge triangles -> TDR. Fix written
  (uncommitted): spirvEmitterMesh.cpp culls primitives with a NaN/Inf vertex via a workgroup bit mask;
  KYTY_MESH_CULL_INVALID_POSITION=0 disables. Position counters (words 48-55) print with KYTY_DIAG_MESH_COUNT=1;
  KYTY_DIAG_DUMP_MESH_SPV=1 writes _diag/MS_<hash>_<id>.spvasm.
  BUT the NaN culling did NOT stop the crash (fix_1 crashed at 95 s; 0 NaN in the crash window).
- KYTY_DIAG_NO_TASK=1 (CPU reads indirect records, no host task shader): still crashed (notask_2 at 85 s) -> not the
  AMD task-shader path. Crash windows are near-identical across runs (~5850 workgroups, ~159k prims, max alloc
  0x100076, 64 w<=0 vertices) -> one specific early frame; whether it hangs varies run to run.
- Old lead (weakened): crashing runs show mesh allocations of 128 verts/256 prims (m0 max 0x100080); the stable 7 h run never exceeded
  32/52 (0x34020). In MS 0x9439 m0 = verts|(prims<<12) from a meshlet descriptor dword (verts=bits17..23+1,
  prims=bits24..31+1), so 128/256 means a descriptor of ~0xFFFxxxxx: likely garbage/unsynced meshlet data -> wild
  index/vertex reads -> page fault (RGD crashes 1 and 3). MS 0x39c1d27be2b897f6 has the same 128/256 limits.
- Old run scripts blocked on `cmd /c start /b` (inherited stdout) until the emulator exited; env_round3.ps1 uses Start-Process.
- KYTY_DIAG_MESH_COUNT counters are also printed on ErrorDeviceLost (commandScheduler.cpp, uncommitted).

Scripts in the session scratchpad (may be gone): env_round2.ps1 (one run + screenshots), kyty_input.ps1 (keys, J = Cross).
