# 12-25: thread split under the staged pipeline, stage 1: a second execution thread (start-up file
# C:/Dev/kyty_exec2_on), strict order. The default path is not touched.
import sys
root = 'C:/Dev/KytyPS5/src/'

def patch(rel, subs):
    path = root + rel
    data = open(path, 'rb').read()
    crlf = b'\r\n' in data
    text = data.decode('utf-8').replace('\r\n', '\n')
    for old, new, count in subs:
        if text.count(old) != count:
            print('MISMATCH', rel, text.count(old), repr(old[:80])); sys.exit(1)
        text = text.replace(old, new)
    if crlf: text = text.replace('\n', '\r\n')
    return path, text.encode('utf-8')

out = []
out.append(patch('common/spscQueue.h', [(
    '\t// Consumer: the element n places behind the one Pop() would return next, left in the ring, or null while the\n',
    '\t// Consumer: waits as Pop() does and returns the element it would return, left in the ring; null where Pop()\n'
    '\t// returns nothing (stopped and empty, or interrupted while empty).\n'
    '\t[[nodiscard]] const T* WaitPeek() {\n'
    '\t\tconst auto head = m_head.load(std::memory_order_relaxed);\n'
    '\t\tif (m_consumer_tail == head) {\n'
    '\t\t\tm_consumer_tail = m_tail.load(std::memory_order_acquire);\n'
    '\t\t\tif (m_consumer_tail == head && !WaitForElement(head)) {\n'
    '\t\t\t\treturn nullptr;\n'
    '\t\t\t}\n'
    '\t\t}\n'
    '\t\treturn Element(head);\n'
    '\t}\n'
    '\n'
    '\t// Consumer: the element n places behind the one Pop() would return next, left in the ring, or null while the\n', 1)]))

out.append(patch('graphics/guest_gpu/graphicsRun.h', [(
    '\tstd::jthread                              m_executor;\n',
    '\tstd::jthread                              m_executor;\n'
    '\t// Two execution threads (start-up switch: file C:/Dev/kyty_exec2_on; needs the resolve thread). Lane 0 executes\n'
    '\t// the graphics queue\'s operations, lane 1 the compute queues\'. Stage 1, STRICT ORDER: an operation runs when\n'
    '\t// every operation emitted before it has executed, so the lanes take turns and nothing runs side by side yet.\n'
    '\t// Commands from other threads run on whichever lane holds the renderer (m_exec_lock), in their order.\n'
    '\tvoid ExecutionLane(uint32_t lane);\n'
    '\t// Lane thread: waits until `sequence` is the next to execute; false to look at commands from other threads first.\n'
    '\tbool                            WaitForTurn(uint64_t sequence);\n'
    '\tbool                            m_exec2 = false;\n'
    '\tCommon::SpscQueue<GpuOperation> m_resolved1 {ResolvedQueueSize}; // lane 1\n'
    '\tstd::atomic<bool>               m_exec_lock {false};             // the renderer: held while executing\n'
    '\tstd::atomic<uint32_t>           m_exec_handover {0};             // lanes waiting for their turn sleep on it\n'
    '\tstd::atomic<uint32_t>           m_exec_sleepers {0};\n'
    '\tstd::jthread                    m_executor1;\n', 1)]))

subs = []
subs.append((
    'static thread_local uint64_t      t_operation_sequence = 0;     // of the operation it is executing\n',
    'static thread_local uint64_t      t_operation_sequence = 0;     // of the operation it is executing\n'
    'static thread_local uint32_t      t_exec_lane          = 0;     // two execution threads: 1 on the compute lane\n', 1))
subs.append((
    '\t\t\t\tm_resolver = std::jthread([this] { ResolveThread(); });\n'
    '\t\t\t}\n'
    '\t\t\tm_executor = std::jthread([this] { ExecutionThread(); });\n',
    '\t\t\t\tm_exec2 = std::filesystem::exists("C:/Dev/kyty_exec2_on");\n'
    '\t\t\t\tif (m_exec2) {\n'
    '\t\t\t\t\tstd::fprintf(stderr, "[exec2] two execution threads ON, stage 1: lane 0 executes the graphics queue\'s "\n'
    '\t\t\t\t\t                     "operations, lane 1 the compute queues\', in strict order (nothing side by side yet)\\n");\n'
    '\t\t\t\t}\n'
    '\t\t\t\tm_resolver = std::jthread([this] { ResolveThread(); });\n'
    '\t\t\t}\n'
    '\t\t\tif (m_exec2) {\n'
    '\t\t\t\tm_executor  = std::jthread([this] { ExecutionLane(0); });\n'
    '\t\t\t\tm_executor1 = std::jthread([this] { ExecutionLane(1); });\n'
    '\t\t\t} else {\n'
    '\t\t\t\tm_executor = std::jthread([this] { ExecutionThread(); });\n'
    '\t\t\t}\n', 1))
subs.append((
    '\t\t(m_resolving ? m_resolved : m_operations).Interrupt();\n'
    '\t\treturn;\n',
    '\t\t(m_resolving ? m_resolved : m_operations).Interrupt();\n'
    '\t\tif (m_exec2) {\n'
    '\t\t\t// Either lane may be the one that can take the renderer, and it may sleep waiting for its turn.\n'
    '\t\t\tm_resolved1.Interrupt();\n'
    '\t\t\tm_exec_handover.fetch_add(1, std::memory_order_seq_cst);\n'
    '\t\t\tm_exec_handover.notify_all();\n'
    '\t\t}\n'
    '\t\treturn;\n', 1))
subs.append((
    '\tconst auto* const next = (m_resolving ? m_resolved : m_operations).PeekAt(n);\n'
    '\tif (next == nullptr) return false;\n',
    '\tauto& operations       = m_exec2 && t_exec_lane == 1u ? m_resolved1 : m_resolving ? m_resolved : m_operations;\n'
    '\tconst auto* const next = operations.PeekAt(n);\n'
    '\tif (next == nullptr) return false;\n'
    '\t// Two execution lanes: only what follows the running operation with no operation of the other lane between.\n'
    '\tif (m_exec2 && next->sequence != t_operation_sequence + n + 1u) return false;\n', 1))
subs.append((
    '\tauto&    operations = m_resolving ? m_resolved : m_operations;\n'
    '\tuint32_t count      = 0;\n',
    '\tauto&    operations = m_exec2 && t_exec_lane == 1u ? m_resolved1 : m_resolving ? m_resolved : m_operations;\n'
    '\tuint32_t count      = 0;\n', 1))
subs.append((
    '\t\tconst auto* const next = operations.TryPeek();\n'
    '\t\tif (next == nullptr) break;\n',
    '\t\tconst auto* const next = operations.TryPeek();\n'
    '\t\tif (next == nullptr) break;\n'
    '\t\t// Two execution lanes: not past an operation of the other lane.\n'
    '\t\tif (m_exec2 && next->sequence != m_executed.Load() + 1u) break;\n', 1))
subs.append((
    '\t\tm_resolved.Push(std::move(*operation));\n'
    '\t}\n'
    '\tm_resolved.Stop();\n',
    '\t\tif (m_exec2 && operation->processor != m_gfx_cp.get()) {\n'
    '\t\t\tm_resolved1.Push(std::move(*operation));\n'
    '\t\t} else {\n'
    '\t\t\tm_resolved.Push(std::move(*operation));\n'
    '\t\t}\n'
    '\t}\n'
    '\tm_resolved.Stop();\n'
    '\tm_resolved1.Stop();\n', 1))
subs.append((
    '\tif (m_executor.joinable()) {\n'
    '\t\tm_executor.join();\n'
    '\t}\n',
    '\tif (m_executor.joinable()) {\n'
    '\t\tm_executor.join();\n'
    '\t}\n'
    '\tif (m_executor1.joinable()) {\n'
    '\t\tm_executor1.join();\n'
    '\t}\n', 1))

lane = r'''// Two execution threads (m_exec2), stage 1. A lane executes the operations of its guest queues in the order the
// command processor emitted them, and only when every operation before one has executed: the lanes take turns
// (strict order). The lane that executes holds the renderer (m_exec_lock); commands other threads send run on
// whichever lane holds it, between two operations, in the order they came.
bool GuestGpu::WaitForTurn(uint64_t sequence) {
	const auto commands = [this] {
		// (While the other lane holds the renderer it runs them itself before its next operation.)
		return (m_urgent_pending.load(std::memory_order_acquire) != 0 || m_pending_fast.load(std::memory_order_relaxed) != 0) &&
		       !m_exec_lock.load(std::memory_order_relaxed);
	};
	Common::SpinWait spin;
	do {
		if (m_executed.Load() + 1u == sequence) return true;
		if (commands()) return false;
	} while (spin.Spin());
	for (;;) {
		const auto seen = m_exec_handover.load(std::memory_order_seq_cst);
		m_exec_sleepers.fetch_add(1, std::memory_order_seq_cst);
		if (m_executed.Load() + 1u != sequence && !commands()) {
			m_exec_handover.wait(seen, std::memory_order_seq_cst);
		}
		m_exec_sleepers.fetch_sub(1, std::memory_order_seq_cst);
		if (m_executed.Load() + 1u == sequence) return true;
		if (commands()) return false;
	}
}

void GuestGpu::ExecutionLane(uint32_t lane) {
	KYTY_PROFILER_THREAD("Thread_GpuExecuteLane");
	g_gpu_state          = this;
	t_pipeline_execution = true;
	t_exec_lane          = lane;
	SetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);
	DiagMarkGpuThread();
	if (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {
		Log::WriteToConsoleAndLog(
		    fmt::format("GPU: execution lane {} assigned to the core of logical processor {}.\n", lane, processor));
	}
	auto&      operations = lane == 0u ? m_resolved : m_resolved1;
	const auto lock       = [this] {
        while (m_exec_lock.exchange(true, std::memory_order_acquire)) Common::SpinPause();
	};
	const auto try_lock = [this] {
		return !m_exec_lock.load(std::memory_order_relaxed) && !m_exec_lock.exchange(true, std::memory_order_acquire);
	};
	const auto unlock = [this] { m_exec_lock.store(false, std::memory_order_release); };
	// With the renderer: the commands other threads sent.
	const auto serve = [this] {
		if (m_urgent_pending.load(std::memory_order_acquire) != 0) RunUrgentCommands();
		if (m_pending_fast.load(std::memory_order_relaxed) != 0) ServeFastRequests();
	};
	// After a turn: the other lane may sleep waiting for its own, and the command processor for an operation.
	const auto hand_over = [this] {
		m_executed.Notify();
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (m_exec_sleepers.load(std::memory_order_seq_cst) != 0) {
			m_exec_handover.fetch_add(1, std::memory_order_seq_cst);
			m_exec_handover.notify_all();
		}
	};
	// [diag] "[diag] exec lane 2s"
	uint64_t diag_last = TraceNs(), diag_ops = 0, diag_turns = 0, diag_hold_ns = 0, diag_wait_ns = 0, diag_waits = 0;
	uint64_t diag_command_turns = 0;
	const auto report = [&](uint64_t now) {
		if (now - diag_last < 2'000'000'000ull) return;
		const double seconds = static_cast<double>(now - diag_last) / 1e9;
		diag_last            = now;
		std::fprintf(stderr,
		             "[diag] exec lane %u 2s: %llu operations in %llu turns, holding the renderer %.0f ms/s, waiting for its "
		             "turn %.0f ms/s in %llu waits, %llu turns for commands of other threads only\n",
		             lane, static_cast<unsigned long long>(diag_ops), static_cast<unsigned long long>(diag_turns),
		             static_cast<double>(diag_hold_ns) / 1e6 / seconds, static_cast<double>(diag_wait_ns) / 1e6 / seconds,
		             static_cast<unsigned long long>(diag_waits), static_cast<unsigned long long>(diag_command_turns));
		if (lane == 0u) {
			// (The line the per-operation scripts read; "busy" is this lane's own time.)
			std::fprintf(stderr,
			             "[diag] pipeline 2s: command processor thread %.0f ms/s in submissions, %llu operations emitted; "
			             "execution thread busy %.0f ms/s, %llu commands from other threads\n",
			             static_cast<double>(g_diag_pipe_cp_ns.exchange(0)) / 1e6 / seconds,
			             static_cast<unsigned long long>(g_diag_pipe_emitted.exchange(0)),
			             static_cast<double>(diag_hold_ns) / 1e6 / seconds,
			             static_cast<unsigned long long>(g_diag_pipe_urgent.exchange(0)));
		}
		diag_ops = diag_turns = diag_hold_ns = diag_wait_ns = diag_waits = diag_command_turns = 0;
	};
	for (;;) {
		if ((m_urgent_pending.load(std::memory_order_acquire) != 0 || m_pending_fast.load(std::memory_order_relaxed) != 0) &&
		    try_lock()) {
			const auto begin = TraceNs();
			serve();
			const auto end = TraceNs();
			DiagAddGpuThreadWork(end - begin);
			unlock();
			hand_over();
			diag_hold_ns += end - begin;
			++diag_command_turns;
			report(end);
		}
		const GpuOperation* next = operations.TryPeek();
		if (next == nullptr) {
			m_executed.Notify();
			next = operations.WaitPeek();
			if (next == nullptr) {
				if (operations.IsStopped()) {
					break;
				}
				// Interrupted for commands from other threads.
				continue;
			}
		}
		if (m_executed.Load() + 1u != next->sequence) {
			const auto begin = TraceNs();
			const bool turn  = WaitForTurn(next->sequence);
			diag_wait_ns += TraceNs() - begin;
			++diag_waits;
			if (!turn) continue;
		}
		lock();
		const auto hold_begin = TraceNs();
		uint32_t   unnotified = 0;
		for (;;) {
			serve();
			// (A command that waited may have executed operations of this lane itself: ExecuteWhile.)
			next = operations.TryPeek();
			if (next == nullptr || next->sequence != m_executed.Load() + 1u) break;
			auto operation = operations.TryPop();
			const bool     trace_op    = TraceOn();
			const uint64_t trace_begin = trace_op ? TraceNs() : 0;
			const uint64_t trace_wait  = g_trace_wait_ns;
			if (operation->processor == m_gfx_cp.get()) {
				ExecuteGraphicsQueueOperation(*operation);
			} else {
				ExecuteComputeQueueOperation(*operation);
			}
			if (trace_op) {
				g_trace_exec.Add(operation->diag_unit, DiagCurrentGuestQueue(), operation->sequence, trace_begin, TraceNs(),
				                 g_trace_wait_ns - trace_wait);
			} else {
				g_trace_exec.Flush();
			}
			const auto sequence = operation->sequence;
			// Destroy the callback before the command processor may reuse what it references.
			operation.reset();
			m_executed.Publish(sequence);
			++diag_ops;
			if (++unnotified >= 16u) {
				m_executed.Notify();
				unnotified = 0;
			}
		}
		const auto hold_end = TraceNs();
		DiagAddGpuThreadWork(hold_end - hold_begin);
		unlock();
		hand_over();
		diag_hold_ns += hold_end - hold_begin;
		++diag_turns;
		report(hold_end);
	}
	m_executed.Notify();
	g_gpu_state = nullptr;
}

'''
subs.append((
    '// Between the command processor thread and the execution thread: resolves what the draws that come up will need\n',
    lane + '// Between the command processor thread and the execution thread: resolves what the draws that come up will need\n', 1))
out.append(patch('graphics/guest_gpu/graphicsRun.cpp', subs))
for path, data in out:
    open(path, 'wb').write(data)
print('ok')
