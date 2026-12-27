# 12-26: two execution lanes with two command streams: the hand-over of the renderer during a download's GPU wait (the old
# thread split's kyty_threadsplit_pause + _pause_dl + _pause_walk) also works for a lane inside one of its operations, in
# the "first" policy (a recorder's buffer is submitted before the other records: the two never both hold work).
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

rel = 'graphics/host_gpu/renderer/render.h'
t, crlf = load(rel)
t = sub(t, rel, '// A pipelined GPU (command processor thread + execution thread) was started.\n',
        '// Two execution lanes with a command stream each (KYTY_EXEC2 + KYTY_EXEC2_STREAMS).\n'
        '[[nodiscard]] bool GpuExecStreams();\n'
        '// A pipelined GPU (command processor thread + execution thread) was started.\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/commandScheduler.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        'bool CommandScheduler::SubmitForHandOver(uint64_t tick) {\n'
        '\tif (!m_reserve || !g_is_gpu_thread || !OverlapPolicy()) return false;\n',
        'bool CommandScheduler::SubmitForHandOver(uint64_t tick) {\n'
        '\t// (Two execution lanes: also without the conflict order. The caller\'s buffer is submitted here, and the other\n'
        '\t// lane\'s before the caller records again - CurrentTick - so the two buffers never both hold work.)\n'
        '\tif (!m_reserve || !g_is_gpu_thread || !(OverlapPolicy() || GpuExecStreams())) return false;\n')
out[rel] = (t, crlf)

rel = 'graphics/guest_gpu/graphicsRun.h'
t, crlf = load(rel)
t = sub(t, rel, '\tvoid ExecutionLane(uint32_t lane);\n',
        '\tvoid ExecutionLane(uint32_t lane);\n'
        '\t// A lane that handed the renderer over inside an operation (PauseRelease) wants it back: the lane that holds it\n'
        '\t// lets it in after its current operation.\n'
        '\tstd::atomic<uint32_t> m_pause_back {0};\n')
out[rel] = (t, crlf)

rel = 'graphics/guest_gpu/graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        'static std::atomic<bool>          g_gpu_pipelined {false};      // a pipelined GPU was started (GpuPipelined)\n',
        'static std::atomic<bool>          g_gpu_pipelined {false};      // a pipelined GPU was started (GpuPipelined)\n'
        'static std::atomic<bool>          g_gpu_exec_streams {false};   // two execution lanes with a command stream each\n')
t = sub(t, rel, '\t\t\t\t\t\tm_exec_streams = true;\n',
        '\t\t\t\t\t\tm_exec_streams = true;\n'
        '\t\t\t\t\t\tg_gpu_exec_streams.store(true, std::memory_order_relaxed);\n')
t = sub(t, rel,
        'bool GpuPipelined() {\n',
        'bool GpuExecStreams() {\n'
        '\treturn g_gpu_exec_streams.load(std::memory_order_relaxed);\n'
        '}\n'
        '\n'
        'bool GpuPipelined() {\n')
t = sub(t, rel,
        'bool GuestGpu::PauseRelease() {\n'
        '\tauto* gpu = g_gpu_state;\n'
        '\tif (gpu == nullptr || !gpu->m_split || !PauseOn()) return false;\n'
        '\tt_pause_begin = std::chrono::steady_clock::now();\n'
        '\tgpu->m_turn.Unlock();\n'
        '\treturn true;\n'
        '}\n'
        '\n'
        'void GuestGpu::PauseAcquire() {\n'
        '\tauto* gpu = g_gpu_state;\n'
        '\tgpu->m_turn.Lock();\n',
        'bool GuestGpu::PauseRelease() {\n'
        '\tauto* gpu = g_gpu_state;\n'
        '\tif (gpu == nullptr || !PauseOn()) return false;\n'
        '\tif (!gpu->m_split) {\n'
        '\t\t// Two execution lanes: a lane inside one of its own operations (a command of another thread keeps the renderer -\n'
        '\t\t// the lanes share what runs those).\n'
        '\t\tif (!gpu->m_exec_streams || !t_pipeline_execution || gpu->m_urgent_running || gpu->m_executing_nested) return false;\n'
        '\t}\n'
        '\tt_pause_begin = std::chrono::steady_clock::now();\n'
        '\tgpu->m_turn.Unlock();\n'
        '\treturn true;\n'
        '}\n'
        '\n'
        'void GuestGpu::PauseAcquire() {\n'
        '\tauto* gpu = g_gpu_state;\n'
        '\tgpu->m_pause_back.fetch_add(1, std::memory_order_relaxed);\n'
        '\tgpu->m_turn.Lock();\n'
        '\tgpu->m_pause_back.fetch_sub(1, std::memory_order_relaxed);\n')
t = sub(t, rel,
        '\t\t\tif ((++since_check & 7u) == 0u && m_turn.HasWaiter() && TraceNs() - hold_begin > slice_ns) {\n',
        '\t\t\tif (m_pause_back.load(std::memory_order_relaxed) != 0u) {\n'
        '\t\t\t\t++diag_yields;\n'
        '\t\t\t\tbreak;\n'
        '\t\t\t}\n'
        '\t\t\tif ((++since_check & 7u) == 0u && m_turn.HasWaiter() && TraceNs() - hold_begin > slice_ns) {\n')
t = sub(t, rel,
        '\tSetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);\n'
        '\tDiagMarkGpuThread();\n'
        '\tif (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {\n'
        '\t\tLog::WriteToConsoleAndLog(\n'
        '\t\t    fmt::format("GPU: execution lane {} assigned to the core of logical processor {}.\\n", lane, processor));\n',
        '\tSetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);\n'
        '\tif (m_exec_streams) SetRendererPause(&GuestGpu::PauseRelease, &GuestGpu::PauseAcquire);\n'
        '\tDiagMarkGpuThread();\n'
        '\tif (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {\n'
        '\t\tLog::WriteToConsoleAndLog(\n'
        '\t\t    fmt::format("GPU: execution lane {} assigned to the core of logical processor {}.\\n", lane, processor));\n')
out[rel] = (t, crlf)

for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
