# 12-25: two-stream build, step T1: (a) the resolve thread gets a slot of per-thread state of its own, which frees
# role/recorder 1 for (b) lane 1 of the two execution lanes; (c) the recording stage replays two command streams (one
# recording thread each, queue submissions in the order they were made); (d) start-up switch KYTY_EXEC2_STREAMS=1|2
# or file C:/Dev/kyty_exec2streams_on (= 2: with reserved ticks): lane 1 records into a command buffer of its own.
import sys
root = 'C:/Dev/KytyPS5/src/'

def load(rel):
    data = open(root + rel, 'rb').read()
    return data.decode('utf-8').replace('\r\n', '\n'), b'\r\n' in data

def sub(text, rel, old, new, count=1):
    if text.count(old) != count:
        print('MISMATCH', rel, text.count(old), repr(old[:90])); sys.exit(1)
    return text.replace(old, new)

out = {}
SLOT = 'g_gpu_resolve_thread ? 2u : g_gpu_recorder'
R = 'graphics/host_gpu/renderer/'

# ---- (a) the resolve thread's own slot
rel = R + 'commandScheduler.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'thread_local uint32_t g_gpu_recorder = 0;\n',
        'thread_local uint32_t g_gpu_recorder = 0;\n'
        '// The resolve thread of the staged pipeline: it records nothing (role 0, recorder 0) and has a third set of what\n'
        '// belongs to "the draw a thread is working on" (bound registers, pipeline-cache lookup state, executor), so role\n'
        '// and recorder 1 are the second execution lane\'s.\n'
        'thread_local bool g_gpu_resolve_thread = false;\n')
# (c) the recording stage with two streams
t = sub(t, rel, '\tm_recording_thread = std::jthread([this] { RecordingThread(); });\n',
        '\tm_recording_thread = std::jthread([this] { RecordingThread(0); });\n')
t = sub(t, rel,
        '\tconst auto target = m_recorded_tick.load(std::memory_order_acquire);\n'
        '\tfor (auto done = m_submitted_tick.load(std::memory_order_acquire); done < target;\n'
        '\t     done = m_submitted_tick.load(std::memory_order_acquire)) {\n'
        '\t\tm_submitted_tick.wait(done, std::memory_order_acquire);\n'
        '\t}\n',
        '\tconst auto target = m_submit_seq.load(std::memory_order_acquire);\n'
        '\tfor (auto done = m_queued_seq.load(std::memory_order_acquire); done < target;\n'
        '\t     done = m_queued_seq.load(std::memory_order_acquire)) {\n'
        '\t\tm_queued_seq.wait(done, std::memory_order_acquire);\n'
        '\t}\n')
t = sub(t, rel,
        'void CommandScheduler::RecordingThread() {\n'
        '\n'
        '\tvk::CommandBuffer buffer       = nullptr;\n'
        '\tsize_t            buffer_index = 0;\n'
        '\tconst auto        acquire      = [this, &buffer, &buffer_index] {\n'
        '\t\tif (buffer == nullptr) {\n'
        '\t\t\tstd::tie(buffer, buffer_index) = m_command_pool.CommitDeferred();\n',
        '// One per recorder (two with a command stream per execution lane): each replays its recorder\'s stream into Vulkan\n'
        '// buffers of its own pool.\n'
        'void CommandScheduler::RecordingThread(uint32_t recorder) {\n'
        '\tauto& pool  = recorder != 0u ? *m_stream_pool : m_command_pool;\n'
        '\tauto& queue = recorder != 0u ? m_chunk_queue1 : m_chunk_queue;\n'
        '\tvk::CommandBuffer buffer       = nullptr;\n'
        '\tsize_t            buffer_index = 0;\n'
        '\tconst auto        acquire      = [&pool, &buffer, &buffer_index] {\n'
        '\t\tif (buffer == nullptr) {\n'
        '\t\t\tstd::tie(buffer, buffer_index) = pool.CommitDeferred();\n')
t = sub(t, rel,
        '\t\tauto chunk = m_chunk_queue.Pop();\n'
        '\t\tif (chunk == nullptr) break;\n'
        '\t\tCommandStream::Replay(*chunk, acquire, [&](const CommandStream::Entry& entry) {\n'
        '\t\t\tEXIT_IF(entry.kind != CommandStream::RecordKind::Submit);\n'
        '\t\t\tSubmitRecorded(buffer, buffer_index, *static_cast<const RecordedSubmit*>(entry.Payload()));\n'
        '\t\t});\n'
        '\t\tm_chunk_queue.Recycle(std::move(chunk));\n',
        '\t\tauto chunk = queue.Pop();\n'
        '\t\tif (chunk == nullptr) break;\n'
        '\t\tCommandStream::Replay(*chunk, acquire, [&](const CommandStream::Entry& entry) {\n'
        '\t\t\tEXIT_IF(entry.kind != CommandStream::RecordKind::Submit);\n'
        '\t\t\tSubmitRecorded(recorder, buffer, buffer_index, *static_cast<const RecordedSubmit*>(entry.Payload()));\n'
        '\t\t});\n'
        '\t\tqueue.Recycle(std::move(chunk));\n')
t = sub(t, rel,
        'void CommandScheduler::SubmitRecorded(vk::CommandBuffer& buffer, size_t buffer_index, const RecordedSubmit& recorded) {\n'
        '\tif (buffer != nullptr) {\n'
        '\t\tEXIT_NOT_IMPLEMENTED(buffer.end() != vk::Result::eSuccess);\n'
        '\t}\n',
        'void CommandScheduler::SubmitRecorded(uint32_t recorder, vk::CommandBuffer& buffer, size_t buffer_index,\n'
        '                                      const RecordedSubmit& recorded) {\n'
        '\t// Two streams: the queue gets the submissions in the order they were made (the scheduler makes them in the\n'
        '\t// order the GPU has to run them), whichever recording thread reaches its record first.\n'
        '\tfor (auto done = m_queued_seq.load(std::memory_order_acquire); done + 1u != recorded.seq;\n'
        '\t     done = m_queued_seq.load(std::memory_order_acquire)) {\n'
        '\t\tm_queued_seq.wait(done, std::memory_order_acquire);\n'
        '\t}\n'
        '\t// (A reserved tick that nothing was recorded with is signalled without ending the buffer being replayed.)\n'
        '\tconst bool with_buffer = buffer != nullptr && !recorded.signal_only;\n'
        '\tif (with_buffer) {\n'
        '\t\tEXIT_NOT_IMPLEMENTED(buffer.end() != vk::Result::eSuccess);\n'
        '\t}\n')
t = sub(t, rel,
        '\tsubmit_info.commandBufferCount   = buffer != nullptr ? 1u : 0u;\n'
        '\tsubmit_info.pCommandBuffers      = buffer != nullptr ? &buffer : nullptr;\n',
        '\tsubmit_info.commandBufferCount   = with_buffer ? 1u : 0u;\n'
        '\tsubmit_info.pCommandBuffers      = with_buffer ? &buffer : nullptr;\n')
t = sub(t, rel,
        '\tif (buffer != nullptr) {\n'
        '\t\tm_command_pool.Retire(buffer_index, recorded.tick);\n'
        '\t\tbuffer = nullptr;\n'
        '\t}\n'
        '\t// Ticks are submitted in order, by this thread alone.\n'
        '\tm_submitted_tick.store(recorded.tick, std::memory_order_release);\n'
        '\tm_submitted_tick.notify_all();\n',
        '\tif (with_buffer) {\n'
        '\t\t(recorder != 0u ? *m_stream_pool : m_command_pool).Retire(buffer_index, recorded.tick);\n'
        '\t\tbuffer = nullptr;\n'
        '\t}\n'
        '\tm_queued_seq.store(recorded.seq, std::memory_order_release);\n'
        '\tm_queued_seq.notify_all();\n')
t = sub(t, rel,
        '\tif (m_recording_thread.joinable()) {\n'
        '\t\t// Every recorded submission has completed.\n'
        '\t\tm_chunk_queue.Stop();\n'
        '\t\tm_recording_thread.join();\n'
        '\t}\n',
        '\tif (m_recording_thread.joinable()) {\n'
        '\t\t// Every recorded submission has completed.\n'
        '\t\tm_chunk_queue.Stop();\n'
        '\t\tm_recording_thread.join();\n'
        '\t}\n'
        '\tif (m_recording_thread1.joinable()) {\n'
        '\t\tm_chunk_queue1.Stop();\n'
        '\t\tm_recording_thread1.join();\n'
        '\t}\n')
t = sub(t, rel,
        '\t\tconst auto tick = m_master.NextTick();\n'
        '\t\tif (g_is_gpu_thread) DiagFrameNoteTick(tick, m_master);\n'
        '\t\tsubmit.AddSignal(m_master.Handle(), tick);\n'
        '\t\tif (g_is_gpu_thread) {\n'
        '\t\t\tm_master.Refresh();\n'
        '\t\t\tDiagQueue2Sizing(tick, m_master.KnownGpuTick());\n'
        '\t\t\tOverlapSizing(tick, m_master.KnownGpuTick());\n'
        '\t\t\tDiagFrameNoteCategory(OverlapLastCategory());\n'
        '\t\t}\n'
        '\t\tauto* recorded = m_stream.RecordSpecial<RecordedSubmit>(CommandStream::RecordKind::Submit);\n'
        '\t\trecorded->info = submit;\n'
        '\t\trecorded->tick = tick;\n'
        '\t\tm_recorded_tick.store(tick, std::memory_order_release);\n'
        '\t\tm_stream.Publish();\n',
        '\t\tuint64_t tick = 0;\n'
        '\t\tif (m_reserve) {\n'
        '\t\t\t// A lane per recorder (as below without a recording thread): the tick the buffer reserved.\n'
        '\t\t\tconst auto recorder = Recorder();\n'
        '\t\t\ttick                = g_is_gpu_thread ? std::exchange(m_reserved[recorder], 0u) : 0u;\n'
        '\t\t\tif (g_is_gpu_thread) m_first[recorder] = 0u;\n'
        '\t\t\tif (tick == 0u) {\n'
        '\t\t\t\tEXIT_IF(m_reserved[0] != 0u);\n'
        '\t\t\t\ttick = m_master.BeginSubmit(static_cast<int>(recorder));\n'
        '\t\t\t}\n'
        '\t\t\tsubmit.AddSignal(m_master.Handle(static_cast<int>(recorder)), tick);\n'
        '\t\t\tm_last_submitted[recorder] = std::max(m_last_submitted[recorder], tick);\n'
        '\t\t} else {\n'
        '\t\t\ttick = m_master.NextTick();\n'
        '\t\t\tsubmit.AddSignal(m_master.Handle(), tick);\n'
        '\t\t}\n'
        '\t\tif (g_is_gpu_thread) {\n'
        '\t\t\tDiagFrameNoteTick(tick, m_master);\n'
        '\t\t\tm_master.Refresh();\n'
        '\t\t\tDiagQueue2Sizing(tick, m_master.KnownGpuTick());\n'
        '\t\t\tOverlapSizing(tick, m_master.KnownGpuTick());\n'
        '\t\t\tDiagFrameNoteCategory(OverlapLastCategory());\n'
        '\t\t}\n'
        '\t\tauto& stream          = *Cmd().m_stream;\n'
        '\t\tauto* recorded        = stream.RecordSpecial<RecordedSubmit>(CommandStream::RecordKind::Submit);\n'
        '\t\trecorded->info        = submit;\n'
        '\t\trecorded->tick        = tick;\n'
        '\t\trecorded->seq         = m_submit_seq.fetch_add(1, std::memory_order_acq_rel) + 1u;\n'
        '\t\trecorded->signal_only = false;\n'
        '\t\tstream.Publish();\n')
t = sub(t, rel,
        '\tconst auto                      semaphore = m_master.Handle(static_cast<int>(recorder));\n'
        '\tvk::TimelineSemaphoreSubmitInfo timeline_info {};\n'
        '\ttimeline_info.signalSemaphoreValueCount = 1;\n',
        '\tconst auto                      semaphore = m_master.Handle(static_cast<int>(recorder));\n'
        '\tif (m_deferred) {\n'
        '\t\t// Recording threads: in line with the recorded submissions, through the recorder\'s stream.\n'
        '\t\tSubmitInfo submit;\n'
        '\t\tsubmit.AddSignal(semaphore, tick);\n'
        '\t\tauto& stream          = recorder != 0u ? m_stream1 : m_stream;\n'
        '\t\tauto* recorded        = stream.RecordSpecial<RecordedSubmit>(CommandStream::RecordKind::Submit);\n'
        '\t\trecorded->info        = submit;\n'
        '\t\trecorded->tick        = tick;\n'
        '\t\trecorded->seq         = m_submit_seq.fetch_add(1, std::memory_order_acq_rel) + 1u;\n'
        '\t\trecorded->signal_only = true;\n'
        '\t\tstream.Publish();\n'
        '\t\t{\n'
        '\t\t\tstd::lock_guard lock(m_operation_mutex);\n'
        '\t\t\tm_ops_at[recorder] = false;\n'
        '\t\t}\n'
        '\t\tm_last_submitted[recorder] = std::max(m_last_submitted[recorder], tick);\n'
        '\t\tg_diag_reserved_signalled++;\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tvk::TimelineSemaphoreSubmitInfo timeline_info {};\n'
        '\ttimeline_info.signalSemaphoreValueCount = 1;\n')
t = sub(t, rel,
        '\tm_stream_pool = std::make_unique<CommandPool>(m_graphics, m_master, m_graphics.queue_family);\n'
        '\tm_streams     = true;\n',
        '\tm_stream_pool = std::make_unique<CommandPool>(m_graphics, m_master, m_graphics.queue_family);\n'
        '\tm_streams     = true;\n'
        '\tif (m_deferred) {\n'
        '\t\t// With the recording stage: the second recorder has a stream and a recording thread of its own. (Its buffer\n'
        '\t\t// is not open yet: nothing begins it before its thread does.)\n'
        '\t\tEXIT_IF(!m_command1.IsInvalid());\n'
        '\t\tm_command1.m_stream = &m_stream1;\n'
        '\t\tm_recording_thread1 = std::jthread([this] { RecordingThread(1); });\n'
        '\t}\n')
out[rel] = (t, crlf)

rel = R + 'commandScheduler.h'
t, crlf = load(rel)
t = sub(t, rel,
        '\tstruct RecordedSubmit {\n'
        '\t\tSubmitInfo info;\n'
        '\t\tuint64_t   tick = 0;\n'
        '\t};\n'
        '\tvoid RecordingThread();\n'
        '\tvoid SubmitRecorded(vk::CommandBuffer& buffer, size_t buffer_index, const RecordedSubmit& recorded);\n',
        '\tstruct RecordedSubmit {\n'
        '\t\tSubmitInfo info;\n'
        '\t\tuint64_t   tick = 0;\n'
        '\t\tuint64_t   seq  = 0;           // its place in the order of all submissions (both streams)\n'
        '\t\tbool       signal_only = false; // a reserved tick nothing was recorded with: the buffer being replayed goes on\n'
        '\t};\n'
        '\tvoid RecordingThread(uint32_t recorder);\n'
        '\tvoid SubmitRecorded(uint32_t recorder, vk::CommandBuffer& buffer, size_t buffer_index, const RecordedSubmit& recorded);\n')
t = sub(t, rel,
        '\tstd::atomic<uint64_t> m_recorded_tick {0};  // the newest tick handed to the recording thread\n'
        '\tstd::atomic<uint64_t> m_submitted_tick {0}; // the newest tick it gave to vkQueueSubmit\n'
        '\tstd::jthread          m_recording_thread;   // declared last: it stops first\n',
        '\t// The second recorder\'s stream (two execution lanes with a command stream each).\n'
        '\tCommandChunkQueue     m_chunk_queue1;\n'
        '\tCommandStream         m_stream1 {&m_chunk_queue1};\n'
        '\tstd::atomic<uint64_t> m_submit_seq {0}; // submissions handed to the recording threads so far\n'
        '\tstd::atomic<uint64_t> m_queued_seq {0}; // ... and given to vkQueueSubmit, in that order\n'
        '\tstd::jthread          m_recording_thread;  // declared last: they stop first\n'
        '\tstd::jthread          m_recording_thread1;\n')
out[rel] = (t, crlf)

rel = R + 'render.h'
t, crlf = load(rel)
t = sub(t, rel, 'extern thread_local uint32_t g_gpu_thread_role;\n',
        'extern thread_local uint32_t g_gpu_thread_role;\n'
        '// The resolve thread of the staged pipeline (commandScheduler.cpp): a register binding of its own.\n'
        'extern thread_local bool g_gpu_resolve_thread;\n')
t = sub(t, rel, 'm_bound[g_gpu_thread_role]', 'm_bound[g_gpu_resolve_thread ? 2u : g_gpu_thread_role]', 5)
t = sub(t, rel, '\tstd::array<Binding, 2> m_bound {};\n', '\tstd::array<Binding, 3> m_bound {};\n')
out[rel] = (t, crlf)

rel = R + 'pipeline/pipelineCache.h'
t, crlf = load(rel)
t = sub(t, rel, 'extern thread_local uint32_t g_gpu_recorder;\n',
        'extern thread_local uint32_t g_gpu_recorder;\n'
        '// The resolve thread of the staged pipeline: lookup state of its own (commandScheduler.cpp).\n'
        'extern thread_local bool g_gpu_resolve_thread;\n')
t = sub(t, rel,
        '\tstd::array<PerRecorder, 2>       m_per_recorder {PerRecorder {}, PerRecorder {.split_generation = uint64_t {1} << 62u}};\n'
        '\t[[nodiscard]] PerRecorder&       Rec() noexcept { return m_per_recorder[g_gpu_recorder]; }\n'
        '\t[[nodiscard]] const PerRecorder& Rec() const noexcept { return m_per_recorder[g_gpu_recorder]; }\n',
        '\t// (The third set is the resolve thread\'s.)\n'
        '\tstd::array<PerRecorder, 3>       m_per_recorder {PerRecorder {}, PerRecorder {.split_generation = uint64_t {1} << 62u},\n'
        '\t                                                PerRecorder {.split_generation = uint64_t {1} << 61u}};\n'
        '\t[[nodiscard]] PerRecorder&       Rec() noexcept { return m_per_recorder[' + SLOT + ']; }\n'
        '\t[[nodiscard]] const PerRecorder& Rec() const noexcept { return m_per_recorder[' + SLOT + ']; }\n')
out[rel] = (t, crlf)

rel = R + 'pipeline/imageHeap.h'
t, crlf = load(rel)
t = sub(t, rel, 'extern thread_local uint32_t g_gpu_recorder;\n',
        'extern thread_local uint32_t g_gpu_recorder;\n'
        '// The resolve thread of the staged pipeline: a draw number and an active list of its own.\n'
        'extern thread_local bool g_gpu_resolve_thread;\n')
t = sub(t, rel, '\tvoid BeginDraw() { m_current[g_gpu_recorder] = ++m_draw; }\n',
        '\tvoid BeginDraw() { m_current[' + SLOT + '] = ++m_draw; }\n')
t = sub(t, rel, '\tstd::array<std::vector<View*>, 2>    m_active_by; // Per recorder: acquired since its last commit.\n',
        '\tstd::array<std::vector<View*>, 3>    m_active_by; // Per recorder: acquired since its last commit.\n')
t = sub(t, rel, 'return m_active_by[g_gpu_recorder]; }', 'return m_active_by[' + SLOT + ']; }')
t = sub(t, rel, '\tstd::array<uint64_t, 2>              m_current {1, 1};   // Per recorder: the draw it is in.\n',
        '\tstd::array<uint64_t, 3>              m_current {1, 1, 1}; // Per recorder: the draw it is in.\n')
out[rel] = (t, crlf)

rel = R + 'pipeline/imageHeap.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'm_current[g_gpu_recorder]', 'm_current[' + SLOT + ']', 3)
out[rel] = (t, crlf)

rel = R + 'renderContext.h'
t, crlf = load(rel)
t = sub(t, rel,
        '\tRenderExecutor&     GetRenderExecutor() { return g_gpu_recorder == 1u ? m_render_executor1 : m_render_executor; }\n',
        '\t// (The resolve thread of the staged pipeline works with a third one.)\n'
        '\tRenderExecutor&     GetRenderExecutor() {\n'
        '\t\treturn g_gpu_resolve_thread ? m_render_executor2 : g_gpu_recorder == 1u ? m_render_executor1 : m_render_executor;\n'
        '\t}\n')
t = sub(t, rel,
        '\tRenderExecutor            m_render_executor1;\n',
        '\tRenderExecutor            m_render_executor1;\n'
        '\tRenderExecutor            m_render_executor2;\n')
out[rel] = (t, crlf)

rel = R + 'renderContext.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'm_render_executor(*this), m_render_executor1(*this), m_command_scheduler(*this, graphics),',
        'm_render_executor(*this), m_render_executor1(*this), m_render_executor2(*this), m_command_scheduler(*this, graphics),')
out[rel] = (t, crlf)

# ---- GuestGpu
rel = 'graphics/guest_gpu/graphicsRun.h'
t, crlf = load(rel)
t = sub(t, rel, '\tbool                                 m_exec2 = false;\n',
        '\tbool                                 m_exec2 = false;\n'
        '\t// Two command streams (start-up: KYTY_EXEC2_STREAMS=1, or 2 = with reserved ticks; the file\n'
        '\t// C:/Dev/kyty_exec2streams_on = 2): lane 1 is the renderer\'s second recorder and records into a command buffer\n'
        '\t// of its own. Still one renderer lock: this is the stream machinery under the pipeline, not yet side by side.\n'
        '\tbool                                 m_exec_streams = false;\n')
out[rel] = (t, crlf)

rel = 'graphics/guest_gpu/graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        '\t\t\t\t\t                     "(nothing side by side yet)\\n");\n'
        '\t\t\t\t}\n',
        '\t\t\t\t\t                     "(nothing side by side yet)\\n");\n'
        '\t\t\t\t\tint streams = std::filesystem::exists("C:/Dev/kyty_exec2streams_on") ? 2 : 0;\n'
        '\t\t\t\t\tif (const char* value = std::getenv("KYTY_EXEC2_STREAMS"); value != nullptr && value[0] >= \'1\' && value[0] <= \'2\')\n'
        '\t\t\t\t\t\tstreams = value[0] - \'0\';\n'
        '\t\t\t\t\tif (streams != 0) {\n'
        '\t\t\t\t\t\tauto& scheduler = renderer.GetCommandScheduler();\n'
        '\t\t\t\t\t\tscheduler.EnableStreams();\n'
        '\t\t\t\t\t\tif (streams >= 2) scheduler.EnableReservedTicks();\n'
        '\t\t\t\t\t\tm_exec_streams = true;\n'
        '\t\t\t\t\t\tstd::fprintf(stderr, "[exec2] two command streams ON%s: lane 1 records into a command buffer of its own "\n'
        '\t\t\t\t\t\t                     "(recording thread %s)\\n", streams >= 2 ? " with reserved ticks" : "",\n'
        '\t\t\t\t\t\t             scheduler.RecordingThreadOn() ? "per stream" : "off");\n'
        '\t\t\t\t\t}\n'
        '\t\t\t\t}\n')
t = sub(t, rel,
        '\t// A role and a recorder of its own: its register bindings and per-lookup state are apart from the GPU thread\'s.\n'
        '\tg_gpu_thread_role = 1;\n'
        '\tg_gpu_recorder    = 1;\n',
        '\t// A set of per-thread state of its own (register bindings, lookup state, executor), apart from the execution\n'
        '\t// lanes\': it records nothing, so it has no role or recorder among them.\n'
        '\tg_gpu_resolve_thread = true;\n')
t = sub(t, rel,
        '\tt_exec_lane          = lane;\n'
        '\tSetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);\n',
        '\tt_exec_lane          = lane;\n'
        '\tif (lane == 1u) {\n'
        '\t\t// The compute lane is the renderer\'s second guest queue thread: a register binding of its own, and with two\n'
        '\t\t// command streams its second recorder (command buffer, executor, lookup state, programs).\n'
        '\t\tg_gpu_thread_role = 1;\n'
        '\t\tg_gpu_recorder    = m_exec_streams ? 1u : 0u;\n'
        '\t}\n'
        '\tSetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);\n')
# the hooks of a turn: what the old turn scope did
t = sub(t, rel,
        '\t\t    m_turn.TryLock()) {\n'
        '\t\t\tconst auto begin = TraceNs();\n'
        '\t\t\tserve();\n'
        '\t\t\tconst auto end = TraceNs();\n'
        '\t\t\tDiagAddGpuThreadWork(end - begin);\n'
        '\t\t\tm_turn.Unlock();\n',
        '\t\t    m_turn.TryLock()) {\n'
        '\t\t\tconst auto begin = TraceNs();\n'
        '\t\t\tif (m_exec_streams) m_renderer.GetCommandScheduler().FlushOtherStream();\n'
        '\t\t\tserve();\n'
        '\t\t\t// (What the commands recorded does not stay behind in a recorder whose lane may go idle.)\n'
        '\t\t\tif (m_exec_streams) m_renderer.GetCommandScheduler().SettleRecorder();\n'
        '\t\t\tconst auto end = TraceNs();\n'
        '\t\t\tDiagAddGpuThreadWork(end - begin);\n'
        '\t\t\tm_turn.Unlock();\n')
t = sub(t, rel,
        '\t\tm_turn.LockPatient();\n'
        '\t\tconst auto hold_begin = TraceNs();\n'
        '\t\tdiag_lock_ns += hold_begin - lock_begin;\n',
        '\t\tm_turn.LockPatient();\n'
        '\t\tconst auto hold_begin = TraceNs();\n'
        '\t\tdiag_lock_ns += hold_begin - lock_begin;\n'
        '\t\t// Two command streams: a lane that takes the renderer settles the order with the other recorder\'s buffer.\n'
        '\t\tif (m_exec_streams) m_renderer.GetCommandScheduler().FlushOtherStream();\n')
t = sub(t, rel,
        '\t\tnext = operations.TryPeek();\n'
        '\t\tm_lane_next[lane].store(next != nullptr ? next->sequence : 0u, std::memory_order_seq_cst);\n'
        '\t\tPublishPrefix();\n'
        '\t\tconst auto hold_end = TraceNs();\n',
        '\t\tnext = operations.TryPeek();\n'
        '\t\tm_lane_next[lane].store(next != nullptr ? next->sequence : 0u, std::memory_order_seq_cst);\n'
        '\t\tPublishPrefix();\n'
        '\t\t// Two command streams: a lane with nothing more to do leaves no reserved tick or recorded work behind.\n'
        '\t\tif (m_exec_streams && next == nullptr) m_renderer.GetCommandScheduler().SettleRecorder();\n'
        '\t\tconst auto hold_end = TraceNs();\n')
out[rel] = (t, crlf)

for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
