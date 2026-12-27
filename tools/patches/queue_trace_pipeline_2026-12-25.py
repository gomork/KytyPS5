# 12-25: [diag] the queue trace (C:/Dev/kyty_trace_on) under the staged pipeline: units of the command processor's
# work (P), their operations' time on the execution thread (X), noted guest writes (N), waits for execution (E).
import sys
root = 'C:/Dev/KytyPS5/src/graphics/guest_gpu/'

def patch(rel, subs):
    path = root + rel
    data = open(path, 'rb').read()
    crlf = b'\r\n' in data
    text = data.decode('utf-8').replace('\r\n', '\n')
    for old, new, count in subs:
        if text.count(old) != count:
            print('MISMATCH', rel, text.count(old), repr(old[:70])); sys.exit(1)
        text = text.replace(old, new)
    if crlf: text = text.replace('\n', '\r\n')
    return path, text.encode('utf-8')

out = []
out.append(patch('command_processor/gpuOperation.h', [(
    '\tuint64_t diag_enqueue_ns = 0, diag_pick_ns = 0, diag_emit_ns = 0;\n',
    '\tuint64_t diag_enqueue_ns = 0, diag_pick_ns = 0, diag_emit_ns = 0;\n'
    '\t// [diag] queue trace (C:/Dev/kyty_trace_on): the unit of the command processor\'s work that emitted it.\n'
    '\tuint32_t diag_unit = 0;\n', 1)]))

out.append(patch('graphicsRun.h', [(
    '\tvoid WaitForExecution(uint64_t sequence) { m_executed.WaitFor(sequence); }\n'
    '\t// Waits until every operation emitted so far executed.\n'
    '\tvoid                                  WaitForExecution() { m_executed.WaitFor(m_emitted); }\n',
    '\tvoid WaitForExecution(uint64_t sequence);\n'
    '\t// Waits until every operation emitted so far executed.\n'
    '\tvoid                                  WaitForExecution() { WaitForExecution(m_emitted); }\n', 1)]))

subs = []
subs.append((
    'uint32_t g_trace_block_kind = 0; // 1 wait_reg_mem, 2 mem semaphore, 3 occlusion results, 5 other\n',
    'uint32_t g_trace_block_kind = 0; // 1 wait_reg_mem, 2 mem semaphore, 3 occlusion results, 5 other\n'
    '// Staged pipeline: the trace goes by UNITS. The command processor thread begins a unit with every Process() call,\n'
    '// behind every guest wait it evaluates, behind every label it notes and behind every wait for the execution; an\n'
    '// operation carries the unit that emitted it and the execution thread reports its time per unit:\n'
    '//   P unit id queue type enqueue start end blocked result block_kind block_addr   one Process() call on the\n'
    '//       command processor thread (blocked: of it waiting for the execution thread - a full queue, WaitForExecution)\n'
    '//   X unit queue first_seq last_seq start end busy gpu_wait count   the unit\'s operations on the execution thread\n'
    '//   N seq unit addr size known       a guest write of up to 8 bytes noted for operation seq (the unit ends with it)\n'
    '//   E unit seq begin end             the command processor waited for operation seq; unit = the one behind the wait\n'
    '//   R queue addr time passed unit    unit = the one behind the wait\n'
    '//   K start end gpu_wait nested      nested = of it operations run inside the command (they are in their X)\n'
    'std::atomic<uint32_t> g_trace_unit {0};\n'
    'uint64_t              g_trace_cp_blocked_ns = 0; // command processor thread\n'
    'struct TraceExecUnit {                           // execution thread\n'
    '\tuint32_t unit  = 0;\n'
    '\tint      queue = -1;\n'
    '\tuint64_t first = 0, last = 0, start = 0, end = 0, busy = 0, wait = 0, count = 0, nested = 0;\n'
    '\tvoid     Flush() {\n'
    '\t\tif (count != 0)\n'
    '\t\t\tTraceLine(fmt::format("X {} {} {} {} {} {} {} {} {}", unit, queue, first, last, start, end, busy, wait, count));\n'
    '\t\tcount = busy = wait = 0;\n'
    '\t}\n'
    '\tvoid Add(uint32_t op_unit, int op_queue, uint64_t sequence, uint64_t t0, uint64_t t1, uint64_t gpu_wait) {\n'
    '\t\tif (count != 0 && op_unit != unit) Flush();\n'
    '\t\tif (count == 0) {\n'
    '\t\t\tunit  = op_unit;\n'
    '\t\t\tqueue = op_queue;\n'
    '\t\t\tfirst = sequence;\n'
    '\t\t\tstart = t0;\n'
    '\t\t}\n'
    '\t\tlast = sequence;\n'
    '\t\tend  = t1;\n'
    '\t\tbusy += t1 - t0;\n'
    '\t\twait += gpu_wait;\n'
    '\t\tnested += t1 - t0;\n'
    '\t\t++count;\n'
    '\t}\n'
    '};\n'
    'TraceExecUnit g_trace_exec;\n', 1))

subs.append((
    '\t\tTraceLine(fmt::format("R {} {:x} {} {}", DiagCurrentGuestQueue(), reinterpret_cast<uint64_t>(addr), TraceNs(),\n'
    '\t\t                      TestWaitRegMemValue(ReadDecision(addr), ref, mask, func) ? 1 : 0));\n',
    '\t\tTraceLine(fmt::format("R {} {:x} {} {} {}", DiagCurrentGuestQueue(), reinterpret_cast<uint64_t>(addr), TraceNs(),\n'
    '\t\t                      TestWaitRegMemValue(ReadDecision(addr), ref, mask, func) ? 1 : 0,\n'
    '\t\t                      m_pipeline != nullptr ? g_trace_unit.fetch_add(1, std::memory_order_relaxed) + 1 : 0u));\n', 1))

subs.append((
    '\tm_operations.Push(std::move(operation));\n'
    '\tg_diag_pipe_emitted.fetch_add(1, std::memory_order_relaxed);\n'
    '\treturn sequence;\n'
    '}\n',
    '\tif (TraceOn()) {\n'
    '\t\toperation.diag_unit = g_trace_unit.load(std::memory_order_relaxed);\n'
    '\t\tconst auto begin    = TraceNs();\n'
    '\t\tm_operations.Push(std::move(operation));\n'
    '\t\tg_trace_cp_blocked_ns += TraceNs() - begin;\n'
    '\t} else {\n'
    '\t\tm_operations.Push(std::move(operation));\n'
    '\t}\n'
    '\tg_diag_pipe_emitted.fetch_add(1, std::memory_order_relaxed);\n'
    '\treturn sequence;\n'
    '}\n'
    '\n'
    'void GuestGpu::WaitForExecution(uint64_t sequence) {\n'
    '\t// [diag] queue trace: a wait of the command processor thread for the execution thread.\n'
    '\tif (g_cp_gpu != nullptr && m_executed.Load() < sequence && TraceOn()) {\n'
    '\t\tconst auto begin = TraceNs();\n'
    '\t\tm_executed.WaitFor(sequence);\n'
    '\t\tconst auto end = TraceNs();\n'
    '\t\tg_trace_cp_blocked_ns += end - begin;\n'
    '\t\tTraceLine(fmt::format("E {} {} {} {}", g_trace_unit.fetch_add(1, std::memory_order_relaxed) + 1, sequence, begin, end));\n'
    '\t\treturn;\n'
    '\t}\n'
    '\tm_executed.WaitFor(sequence);\n'
    '}\n', 1))

subs.append((
    'void GuestGpu::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value) {\n'
    '\tForgetExecutedWrites();\n',
    'void GuestGpu::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value) {\n'
    '\tif (size <= 8u && TraceOn()) {\n'
    '\t\tTraceLine(fmt::format("N {} {} {:x} {} {}", sequence, g_trace_unit.fetch_add(1, std::memory_order_relaxed), address, size,\n'
    '\t\t                      value != nullptr ? 1 : 0));\n'
    '\t}\n'
    '\tForgetExecutedWrites();\n', 1))

subs.append((
    '\tDiagSetCurrentGuestQueue(-1);\n'
    '\tconst auto count = commands.size();\n',
    '\tDiagSetCurrentGuestQueue(-1);\n'
    '\tconst bool     trace        = TraceOn();\n'
    '\tconst uint64_t trace_begin  = trace ? TraceNs() : 0;\n'
    '\tconst uint64_t trace_wait   = g_trace_wait_ns;\n'
    '\tconst uint64_t trace_nested = g_trace_exec.nested;\n'
    '\tconst auto count = commands.size();\n', 1))
subs.append((
    '\tm_urgent_now.clear();\n'
    '\tm_urgent_next    = 0;\n',
    '\tm_urgent_now.clear();\n'
    '\tif (trace)\n'
    '\t\tTraceLine(fmt::format("K {} {} {} {}", trace_begin, TraceNs(), g_trace_wait_ns - trace_wait,\n'
    '\t\t                      g_trace_exec.nested - trace_nested));\n'
    '\tm_urgent_next    = 0;\n', 1))

subs.append((
    '\t\toperation->processor->Execute(*operation);\n'
    '\t\tconst auto sequence = operation->sequence;\n',
    '\t\tconst bool     trace_op    = TraceOn();\n'
    '\t\tconst uint64_t trace_begin = trace_op ? TraceNs() : 0;\n'
    '\t\tconst uint64_t trace_wait  = g_trace_wait_ns;\n'
    '\t\toperation->processor->Execute(*operation);\n'
    '\t\tif (trace_op) {\n'
    '\t\t\tg_trace_exec.Add(operation->diag_unit, DiagCurrentGuestQueue(), operation->sequence, trace_begin, TraceNs(),\n'
    '\t\t\t                 g_trace_wait_ns - trace_wait);\n'
    '\t\t} else {\n'
    '\t\t\tg_trace_exec.Flush();\n'
    '\t\t}\n'
    '\t\tconst auto sequence = operation->sequence;\n', 2))

subs.append((
    '\t\tconst auto start    = std::chrono::steady_clock::now();\n'
    '\t\tconst bool complete = submission.queue_id == 0 ? ProcessGraphicsQueue(this, submission)\n'
    '\t\t                                               : ProcessComputeQueue(this, submission);\n',
    '\t\tconst bool     trace       = TraceOn();\n'
    '\t\tconst uint64_t trace_start = trace ? TraceNs() : 0;\n'
    '\t\tconst uint32_t trace_unit  = trace ? g_trace_unit.fetch_add(1, std::memory_order_relaxed) + 1 : 0u;\n'
    '\t\tif (trace) {\n'
    '\t\t\tg_trace_block_kind    = 0;\n'
    '\t\t\tg_trace_block_addr    = 0;\n'
    '\t\t\tg_trace_cp_blocked_ns = 0;\n'
    '\t\t}\n'
    '\t\tconst auto start    = std::chrono::steady_clock::now();\n'
    '\t\tconst bool complete = submission.queue_id == 0 ? ProcessGraphicsQueue(this, submission)\n'
    '\t\t                                               : ProcessComputeQueue(this, submission);\n'
    '\t\tif (trace)\n'
    '\t\t\tTraceLine(fmt::format("P {} {} {} {} {} {} {} {} {} {} {:x}", trace_unit, submission.diag_id, submission.queue_id,\n'
    '\t\t\t                      static_cast<int>(submission.type), submission.diag_enqueue_ns, trace_start, TraceNs(),\n'
    '\t\t\t                      g_trace_cp_blocked_ns, complete ? \'C\' : \'B\',\n'
    '\t\t\t                      complete ? 0u : std::max(g_trace_block_kind, 1u) + (g_trace_block_kind == 0u ? 4u : 0u),\n'
    '\t\t\t                      g_trace_block_addr));\n', 1))

out.append(patch('graphicsRun.cpp', subs))
for path, data in out:
    open(path, 'wb').write(data)
print('ok')
