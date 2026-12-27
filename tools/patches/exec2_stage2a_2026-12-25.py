# 12-25: exec2 stage 2A: every operation names the operation of the other lane it must come after. Strict order
# (as stage 1) unless the run-time file C:/Dev/kyty_exec2free_on exists: then only what the guest synchronises.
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

# ---- gpuOperation.h
rel = 'graphics/guest_gpu/command_processor/gpuOperation.h'
t, crlf = load(rel)
t = sub(t, rel, '\tvoid* resolved = nullptr;\n',
        '\tvoid* resolved = nullptr;\n'
        '\t// Two execution lanes (GuestGpu, exec2): the operation of the OTHER lane that must have executed before this\n'
        '\t// one starts (0: none); a host command comes after every operation emitted before it.\n'
        '\tuint64_t after   = 0;\n'
        '\tbool     barrier = false;\n')
out[rel] = (t, crlf)

# ---- commandProcessor.h
rel = 'graphics/guest_gpu/command_processor/commandProcessor.h'
t, crlf = load(rel)
t = sub(t, rel, '\tvoid EmitHostCommand(GpuCallback&& callback) { EmitCallback(std::move(callback)); }\n',
        '\tvoid EmitHostCommand(GpuCallback&& callback) {\n'
        '\t\tm_emit_barrier = true;\n'
        '\t\tEmitCallback(std::move(callback));\n'
        '\t}\n')
t = sub(t, rel, '\tbool            m_ctx_dirty       = true;\n',
        '\tbool            m_ctx_dirty       = true;\n'
        '\tbool            m_emit_barrier    = false; // the next operation made is a host command (EmitHostCommand)\n')
out[rel] = (t, crlf)

# ---- spscQueue.h
rel = 'common/spscQueue.h'
t, crlf = load(rel)
t = sub(t, rel, '\tvoid Publish(uint64_t value) noexcept { m_value.store(value, std::memory_order_release); }\n',
        '\tvoid Publish(uint64_t value) noexcept { m_value.store(value, std::memory_order_release); }\n'
        '\n'
        '\t// Any thread: raises the value to `value` when it is lower. For a counter several threads advance: it never\n'
        '\t// goes back.\n'
        '\tvoid PublishMax(uint64_t value) noexcept {\n'
        '\t\tauto current = m_value.load(std::memory_order_relaxed);\n'
        '\t\twhile (current < value &&\n'
        '\t\t       !m_value.compare_exchange_weak(current, value, std::memory_order_release, std::memory_order_relaxed)) {\n'
        '\t\t}\n'
        '\t}\n')
out[rel] = (t, crlf)

# ---- graphicsRun.h
rel = 'graphics/guest_gpu/graphicsRun.h'
t, crlf = load(rel)
t = sub(t, rel, '\tvoid NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value);\n',
        '\tvoid NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value, uint32_t lane = 0);\n')
t = sub(t, rel, '\tbool PendingWriteValue(uint64_t address, void* value, size_t size);\n',
        '\t// (lane: of the command processor that asks, with two execution lanes.)\n'
        '\tbool PendingWriteValue(uint64_t address, void* value, size_t size, uint32_t lane = 0);\n')
t = sub(t, rel, '\t\t[[nodiscard]] bool HasWaiter() const noexcept {\n',
        '\t\t// True with the lock taken when nobody holds or waits for it.\n'
        '\t\t[[nodiscard]] bool TryLock() noexcept {\n'
        '\t\t\tauto serving = m_serving.load(std::memory_order_acquire);\n'
        '\t\t\treturn m_next.compare_exchange_strong(serving, serving + 1u, std::memory_order_acq_rel);\n'
        '\t\t}\n'
        '\t\t[[nodiscard]] bool IsFree() const noexcept {\n'
        '\t\t\treturn m_next.load(std::memory_order_relaxed) == m_serving.load(std::memory_order_relaxed);\n'
        '\t\t}\n'
        '\t\t[[nodiscard]] bool HasWaiter() const noexcept {\n')
t = sub(t, rel, '\t\tvoid Lock();\n\t\tvoid Unlock();\n',
        '\t\tvoid Lock();\n'
        '\t\t// As Lock(), but spins for the pipeline\'s spin budget before it sleeps (two execution lanes: the holder\n'
        '\t\t// hands over within a time slice).\n'
        '\t\tvoid LockPatient();\n'
        '\t\tvoid Unlock();\n')
t = sub(t, rel, '\t\tbool     known    = false;\n\t\tuint8_t  value[8] = {};\n',
        '\t\tbool     known    = false;\n\t\tuint8_t  lane     = 0; // two execution lanes: of the operation\n\t\tuint8_t  value[8] = {};\n')
old = t[t.index('\t// Two execution threads (start-up switch: file C:/Dev/kyty_exec2_on; needs the resolve thread).'):
        t.index('\tstd::jthread                    m_executor1;\n')]
new = (
    '\t// Two execution threads (start-up switch: file C:/Dev/kyty_exec2_on or KYTY_EXEC2=1; needs the resolve thread).\n'
    '\t// Lane 0 executes the graphics queue\'s operations, lane 1 the compute queues\'. Each lane keeps its own order;\n'
    '\t// an operation also waits for the operation of the OTHER lane its `after` names. Strict order (stage 1): that is\n'
    '\t// the last one emitted before it, so the lanes take turns. Free order (stage 2A, run-time file\n'
    '\t// C:/Dev/kyty_exec2free_on): only the one a guest synchronisation names (a wait or condition the command\n'
    '\t// processor decided on a write of the other lane that had not executed), and all of them for host commands.\n'
    '\t// The lane that executes holds the renderer (m_turn); commands from other threads run on whichever lane holds\n'
    '\t// it, in their order. Nothing runs side by side yet.\n'
    '\tvoid ExecutionLane(uint32_t lane);\n'
    '\t// Lane thread: waits until the other lane executed `after`; false to look at commands from other threads first.\n'
    '\tbool WaitForLane(uint32_t other, uint64_t after);\n'
    '\t// Raises m_executed to the sequence up to which EVERY operation has executed.\n'
    '\tvoid                                 PublishPrefix();\n'
    '\t[[nodiscard]] bool                   WriteExecuted(const GuestWrite& write) const;\n'
    '\tbool                                 m_exec2 = false;\n'
    '\tCommon::SpscQueue<GpuOperation>      m_resolved1 {ResolvedQueueSize}; // lane 1\n'
    '\tstd::atomic<uint32_t>                m_exec_handover {0};             // lanes waiting for the other sleep on it\n'
    '\tstd::atomic<uint32_t>                m_exec_sleepers {0};\n'
    '\tstd::array<std::atomic<uint64_t>, 2> m_lane_done {};   // last operation the lane executed\n'
    '\tstd::array<std::atomic<uint64_t>, 2> m_lane_next {};   // its next one, 0 when its queue was empty\n'
    '\tstd::array<std::atomic<uint64_t>, 2> m_lane_pushed {}; // resolve thread: last one handed to the lane\n'
    '\tstd::atomic<uint64_t>                m_routed {0};     // resolve thread: last one handed to any lane\n'
    '\t// Command processor thread: the last operation emitted per lane, and per lane the newest operation of the other\n'
    '\t// lane a guest synchronisation of its queues named.\n'
    '\tstd::array<uint64_t, 2> m_last_emitted {};\n'
    '\tstd::array<uint64_t, 2> m_sync_after {};\n')
t = t.replace(old, new)
out[rel] = (t, crlf)

# ---- graphicsRun.cpp
rel = 'graphics/guest_gpu/graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel, '\toperation.end_draw_window = std::exchange(m_end_draw_window, false);\n',
        '\toperation.end_draw_window = std::exchange(m_end_draw_window, false);\n'
        '\toperation.barrier         = std::exchange(m_emit_barrier, false);\n')
t = sub(t, rel, '\tif (m_pipeline != nullptr && size != 0) m_pipeline->NoteGuestWrite(sequence, address, size, value);\n',
        '\tif (m_pipeline != nullptr && size != 0) {\n'
        '\t\tm_pipeline->NoteGuestWrite(sequence, address, size, value, IsAsyncComputeQueue() ? 1u : 0u);\n'
        '\t}\n')
t = sub(t, rel, '\t\tif (m_pipeline->PendingWriteValue(reinterpret_cast<uint64_t>(addr), &value, sizeof(T))) return value;\n',
        '\t\tif (m_pipeline->PendingWriteValue(reinterpret_cast<uint64_t>(addr), &value, sizeof(T), IsAsyncComputeQueue() ? 1u : 0u)) {\n'
        '\t\t\treturn value;\n'
        '\t\t}\n')
t = sub(t, rel, '\t\t\t\tm_exec2 = std::filesystem::exists("C:/Dev/kyty_exec2_on");\n',
        '\t\t\t\tm_exec2 = std::filesystem::exists("C:/Dev/kyty_exec2_on");\n'
        '\t\t\t\tif (const char* value = std::getenv("KYTY_EXEC2"); value != nullptr && value[0] == \'1\') m_exec2 = true;\n')
t = sub(t, rel, '"operations, lane 1 the compute queues\', in strict order (nothing side by side yet)\\n");\n',
        '"operations, lane 1 the compute queues\', in strict order unless C:/Dev/kyty_exec2free_on exists "\n'
        '\t\t\t\t\t                     "(nothing side by side yet)\\n");\n')
t = sub(t, rel, 'void GuestGpu::TurnLock::Unlock() {\n',
        'void GuestGpu::TurnLock::LockPatient() {\n'
        '\tconst auto       ticket = m_next.fetch_add(1, std::memory_order_acq_rel);\n'
        '\tCommon::SpinWait spin;\n'
        '\tfor (;;) {\n'
        '\t\tconst auto serving = m_serving.load(std::memory_order_acquire);\n'
        '\t\tif (serving == ticket) return;\n'
        '\t\tif (!spin.Spin()) m_serving.wait(serving, std::memory_order_acquire);\n'
        '\t}\n'
        '}\n'
        '\n'
        'void GuestGpu::TurnLock::Unlock() {\n')
# EmitOperation
t = sub(t, rel,
        'uint64_t GuestGpu::EmitOperation(GpuOperation&& operation) {\n'
        '\tconst auto sequence = ++m_emitted;\n'
        '\toperation.sequence  = sequence;\n',
        '// Two execution lanes, free order (stage 2A): run-time file C:/Dev/kyty_exec2free_on. Command processor thread.\n'
        'static bool Exec2Free() {\n'
        '\tstatic int64_t checked = 0;\n'
        '\tstatic bool    on      = false;\n'
        '\tif (const auto now = Common::CoarseNowNs(); now - checked > 2\'000\'000\'000ll) {\n'
        '\t\tchecked = now;\n'
        '\t\ton      = std::filesystem::exists("C:/Dev/kyty_exec2free_on");\n'
        '\t}\n'
        '\treturn on;\n'
        '}\n'
        'static std::atomic<uint64_t> g_diag_exec2_free_ops {0}, g_diag_exec2_synced {0};\n'
        '\n'
        'uint64_t GuestGpu::EmitOperation(GpuOperation&& operation) {\n'
        '\tconst auto sequence = ++m_emitted;\n'
        '\toperation.sequence  = sequence;\n'
        '\tif (m_exec2) {\n'
        '\t\tconst uint32_t lane = operation.processor == m_gfx_cp.get() ? 0u : 1u;\n'
        '\t\tif (operation.barrier || !Exec2Free()) {\n'
        '\t\t\toperation.after = m_last_emitted[1u - lane];\n'
        '\t\t} else {\n'
        '\t\t\toperation.after = m_sync_after[lane];\n'
        '\t\t\tg_diag_exec2_free_ops.fetch_add(1, std::memory_order_relaxed);\n'
        '\t\t}\n'
        '\t\tm_last_emitted[lane] = sequence;\n'
        '\t}\n')
# pending writes
t = sub(t, rel,
        'void GuestGpu::ForgetExecutedWrites() {\n'
        '\t// Executed writes are in guest memory now (or, labels, in the queued labels the command processor reads).\n'
        '\tconst auto executed = m_executed.Load();\n',
        '// Two execution lanes: a write is in guest memory once ITS lane executed it, whatever the other lane still owes.\n'
        'bool GuestGpu::WriteExecuted(const GuestWrite& write) const {\n'
        '\treturn m_lane_done[write.lane].load(std::memory_order_acquire) >= write.sequence;\n'
        '}\n'
        '\n'
        'void GuestGpu::ForgetExecutedWrites() {\n'
        '\t// Executed writes are in guest memory now (or, labels, in the queued labels the command processor reads).\n'
        '\tif (m_exec2) {\n'
        '\t\twhile (m_pending_count != 0 && WriteExecuted(m_pending_writes[m_pending_first])) {\n'
        '\t\t\tm_pending_first = (m_pending_first + 1) % PendingWriteCapacity;\n'
        '\t\t\tm_pending_count--;\n'
        '\t\t}\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tconst auto executed = m_executed.Load();\n')
t = sub(t, rel,
        'void GuestGpu::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value) {\n',
        'void GuestGpu::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value, uint32_t lane) {\n')
t = sub(t, rel,
        '\tForgetExecutedWrites();\n'
        '\tif (sequence <= m_executed.Load()) {\n'
        '\t\treturn;\n'
        '\t}\n',
        '\tForgetExecutedWrites();\n'
        '\tif (m_exec2 ? m_lane_done[lane & 1u].load(std::memory_order_acquire) >= sequence : sequence <= m_executed.Load()) {\n'
        '\t\treturn;\n'
        '\t}\n')
t = sub(t, rel,
        '\twrite       = {.sequence = sequence, .address = address, .size = size};\n',
        '\twrite       = {.sequence = sequence, .address = address, .size = size};\n'
        '\twrite.lane  = static_cast<uint8_t>(lane & 1u);\n')
t = sub(t, rel,
        'bool GuestGpu::PendingWriteValue(uint64_t address, void* value, size_t size) {\n',
        'bool GuestGpu::PendingWriteValue(uint64_t address, void* value, size_t size, uint32_t lane) {\n')
t = sub(t, rel,
        '\t\tconst auto& write = m_pending_writes[(m_pending_first + i) % PendingWriteCapacity];\n'
        '\t\tif (write.address >= end || write.address + write.size <= begin) {\n'
        '\t\t\tcontinue;\n'
        '\t\t}\n'
        '\t\tif (write.known && write.address <= begin && end <= write.address + write.size) {\n'
        '\t\t\tstd::memcpy(value, write.value + (begin - write.address), size);\n'
        '\t\t\treturn true;\n'
        '\t\t}\n',
        '\t\tconst auto& write = m_pending_writes[(m_pending_first + i) % PendingWriteCapacity];\n'
        '\t\tif (write.address >= end || write.address + write.size <= begin) {\n'
        '\t\t\tcontinue;\n'
        '\t\t}\n'
        '\t\t// (Two lanes: one that executed behind an older one of the other lane is in memory - the guest may have\n'
        '\t\t// written the address again since.)\n'
        '\t\tif (m_exec2 && WriteExecuted(write)) {\n'
        '\t\t\tcontinue;\n'
        '\t\t}\n'
        '\t\tif (write.known && write.address <= begin && end <= write.address + write.size) {\n'
        '\t\t\tstd::memcpy(value, write.value + (begin - write.address), size);\n'
        '\t\t\t// Two lanes: what this queue emits from here on was decided on that write, so it comes after it.\n'
        '\t\t\tif (m_exec2 && write.lane != (lane & 1u) && write.sequence > m_sync_after[lane & 1u]) {\n'
        '\t\t\t\tm_sync_after[lane & 1u] = write.sequence;\n'
        '\t\t\t\tg_diag_exec2_synced.fetch_add(1, std::memory_order_relaxed);\n'
        '\t\t\t}\n'
        '\t\t\treturn true;\n'
        '\t\t}\n')
# ExecuteWhile
t = sub(t, rel,
        '\t\tif (m_exec2 && next->sequence != m_executed.Load() + 1u) break;\n',
        '\t\tif (m_exec2 && m_lane_done[1u - t_exec_lane].load(std::memory_order_acquire) < next->after) break;\n')
t = sub(t, rel,
        '\t\tconst auto sequence = operation->sequence;\n'
        '\t\toperation.reset();\n'
        '\t\tm_executed.Publish(sequence);\n'
        '\t\tif ((++count & 15u) == 0u) m_executed.Notify();\n',
        '\t\tconst auto sequence = operation->sequence;\n'
        '\t\toperation.reset();\n'
        '\t\tif (m_exec2) {\n'
        '\t\t\tm_lane_done[t_exec_lane].store(sequence, std::memory_order_seq_cst);\n'
        '\t\t\tconst auto* const following = operations.TryPeek();\n'
        '\t\t\tm_lane_next[t_exec_lane].store(following != nullptr ? following->sequence : 0u, std::memory_order_release);\n'
        '\t\t\tPublishPrefix();\n'
        '\t\t} else {\n'
        '\t\t\tm_executed.Publish(sequence);\n'
        '\t\t}\n'
        '\t\tif ((++count & 15u) == 0u) m_executed.Notify();\n')
# resolve thread: what was handed to which lane
t = sub(t, rel,
        '\t\tif (m_exec2 && operation->processor != m_gfx_cp.get()) {\n'
        '\t\t\tm_resolved1.Push(std::move(*operation));\n'
        '\t\t} else {\n'
        '\t\t\tm_resolved.Push(std::move(*operation));\n'
        '\t\t}\n',
        '\t\tif (m_exec2) {\n'
        '\t\t\t// (In this order: PublishPrefix reads them against each other.)\n'
        '\t\t\tconst auto     sequence = operation->sequence;\n'
        '\t\t\tconst uint32_t lane     = operation->processor != m_gfx_cp.get() ? 1u : 0u;\n'
        '\t\t\tm_lane_pushed[lane].store(sequence, std::memory_order_seq_cst);\n'
        '\t\t\t(lane != 0u ? m_resolved1 : m_resolved).Push(std::move(*operation));\n'
        '\t\t\tm_routed.store(sequence, std::memory_order_seq_cst);\n'
        '\t\t} else {\n'
        '\t\t\tm_resolved.Push(std::move(*operation));\n'
        '\t\t}\n')

lanes = r'''// Two execution threads (m_exec2). A lane executes the operations of its guest queues in the order the command
// processor emitted them; an operation also waits until the other lane executed the operation its `after` names
// (GuestGpu::EmitOperation: the last one emitted before it in strict order, the last one a guest synchronisation
// named in free order). The lane that executes holds the renderer (m_turn); commands other threads send run on
// whichever lane holds it, between two operations, in the order they came.
bool GuestGpu::WaitForLane(uint32_t other, uint64_t after) {
	const auto ready    = [&] { return m_lane_done[other].load(std::memory_order_acquire) >= after; };
	const auto commands = [this] {
		// (While the other lane holds the renderer it runs them itself before its next operation.)
		return (m_urgent_pending.load(std::memory_order_acquire) != 0 || m_pending_fast.load(std::memory_order_relaxed) != 0) &&
		       m_turn.IsFree();
	};
	Common::SpinWait spin;
	do {
		if (ready()) return true;
		if (commands()) return false;
	} while (spin.Spin());
	for (;;) {
		const auto seen = m_exec_handover.load(std::memory_order_seq_cst);
		m_exec_sleepers.fetch_add(1, std::memory_order_seq_cst);
		if (!ready() && !commands()) {
			m_exec_handover.wait(seen, std::memory_order_seq_cst);
		}
		m_exec_sleepers.fetch_sub(1, std::memory_order_seq_cst);
		if (ready()) return true;
		if (commands()) return false;
	}
}

void GuestGpu::PublishPrefix() {
	uint64_t prefix = ~uint64_t {0};
	for (uint32_t lane = 0; lane < 2u; ++lane) {
		uint64_t frontier = 0;
		if (const auto next = m_lane_next[lane].load(std::memory_order_acquire); next != 0u) {
			// Everything of the lane before the operation at its head has executed.
			frontier = next - 1u;
		} else {
			// Its queue was empty when it last looked. If it executed the last operation handed to it, all of its
			// operations among those handed out have executed. (Read in this order - the resolve thread stores
			// "handed to the lane" before the push and "handed out" after it.)
			const auto routed = m_routed.load(std::memory_order_acquire);
			const auto pushed = m_lane_pushed[lane].load(std::memory_order_acquire);
			const auto done   = m_lane_done[lane].load(std::memory_order_acquire);
			frontier          = done == pushed ? routed : done;
		}
		prefix = std::min(prefix, frontier);
	}
	m_executed.PublishMax(prefix);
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
	const uint32_t other      = 1u - lane;
	auto&          operations = lane == 0u ? m_resolved : m_resolved1;
	// A lane that could go on hands the renderer over after this long when the other one waits for it.
	static const uint64_t slice_ns = [] {
		const char* value = std::getenv("KYTY_EXEC2_SLICE_US");
		return (value != nullptr ? std::strtoull(value, nullptr, 10) : 300u) * 1000u;
	}();
	// With the renderer: the commands other threads sent.
	const auto serve = [this] {
		if (m_urgent_pending.load(std::memory_order_acquire) != 0) RunUrgentCommands();
		if (m_pending_fast.load(std::memory_order_relaxed) != 0) ServeFastRequests();
	};
	// The other lane may sleep waiting for an operation of this one, and the command processor for the prefix.
	const auto wake = [this] {
		if (m_exec_sleepers.load(std::memory_order_seq_cst) != 0) {
			m_exec_handover.fetch_add(1, std::memory_order_seq_cst);
			m_exec_handover.notify_all();
		}
	};
	// [diag] "[diag] exec lane 2s"
	uint64_t diag_last = TraceNs(), diag_ops = 0, diag_turns = 0, diag_hold_ns = 0, diag_wait_ns = 0, diag_waits = 0;
	uint64_t diag_command_turns = 0, diag_ahead = 0, diag_yields = 0, diag_lock_ns = 0;
	const auto report = [&](uint64_t now) {
		if (now - diag_last < 2'000'000'000ull) return;
		const double seconds = static_cast<double>(now - diag_last) / 1e9;
		diag_last            = now;
		std::fprintf(stderr,
		             "[diag] exec lane %u 2s: %llu operations in %llu turns (%llu ended to let the other lane in), holding the "
		             "renderer %.0f ms/s, waiting for it %.0f ms/s, waiting for an operation of the other lane %.0f ms/s in "
		             "%llu waits, %llu turns for commands of other threads only; %llu operations ran ahead of an older one of "
		             "the other lane\n",
		             lane, static_cast<unsigned long long>(diag_ops), static_cast<unsigned long long>(diag_turns),
		             static_cast<unsigned long long>(diag_yields), static_cast<double>(diag_hold_ns) / 1e6 / seconds,
		             static_cast<double>(diag_lock_ns) / 1e6 / seconds, static_cast<double>(diag_wait_ns) / 1e6 / seconds,
		             static_cast<unsigned long long>(diag_waits), static_cast<unsigned long long>(diag_command_turns),
		             static_cast<unsigned long long>(diag_ahead));
		if (lane == 0u) {
			// (The line the per-operation scripts read; "busy" is this lane's own time.)
			std::fprintf(stderr,
			             "[diag] pipeline 2s: command processor thread %.0f ms/s in submissions, %llu operations emitted; "
			             "execution thread busy %.0f ms/s, %llu commands from other threads\n",
			             static_cast<double>(g_diag_pipe_cp_ns.exchange(0)) / 1e6 / seconds,
			             static_cast<unsigned long long>(g_diag_pipe_emitted.exchange(0)),
			             static_cast<double>(diag_hold_ns) / 1e6 / seconds,
			             static_cast<unsigned long long>(g_diag_pipe_urgent.exchange(0)));
			std::fprintf(stderr,
			             "[diag] exec2 order 2s: %llu operations emitted in free order, %llu times a queue was put behind an "
			             "operation of the other lane by a guest synchronisation\n",
			             static_cast<unsigned long long>(g_diag_exec2_free_ops.exchange(0)),
			             static_cast<unsigned long long>(g_diag_exec2_synced.exchange(0)));
		}
		diag_ops = diag_turns = diag_hold_ns = diag_wait_ns = diag_waits = diag_command_turns = diag_ahead = diag_yields = 0;
		diag_lock_ns = 0;
	};
	for (;;) {
		if ((m_urgent_pending.load(std::memory_order_acquire) != 0 || m_pending_fast.load(std::memory_order_relaxed) != 0) &&
		    m_turn.TryLock()) {
			const auto begin = TraceNs();
			serve();
			const auto end = TraceNs();
			DiagAddGpuThreadWork(end - begin);
			m_turn.Unlock();
			m_executed.Notify();
			wake();
			diag_hold_ns += end - begin;
			++diag_command_turns;
			report(end);
		}
		const GpuOperation* next = operations.TryPeek();
		if (next == nullptr) {
			m_lane_next[lane].store(0, std::memory_order_seq_cst);
			PublishPrefix();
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
		m_lane_next[lane].store(next->sequence, std::memory_order_seq_cst);
		if (m_lane_done[other].load(std::memory_order_acquire) < next->after) {
			PublishPrefix();
			m_executed.Notify();
			const auto begin = TraceNs();
			const bool ready = WaitForLane(other, next->after);
			diag_wait_ns += TraceNs() - begin;
			++diag_waits;
			if (!ready) continue;
		}
		const auto lock_begin = TraceNs();
		m_turn.LockPatient();
		const auto hold_begin = TraceNs();
		diag_lock_ns += hold_begin - lock_begin;
		uint32_t unnotified = 0, since_check = 0;
		for (;;) {
			serve();
			// (A command that waited may have executed operations of this lane itself: ExecuteWhile.)
			next = operations.TryPeek();
			m_lane_next[lane].store(next != nullptr ? next->sequence : 0u, std::memory_order_release);
			PublishPrefix();
			if (next == nullptr || m_lane_done[other].load(std::memory_order_acquire) < next->after) break;
			if (const auto older = m_lane_next[other].load(std::memory_order_relaxed); older != 0u && older < next->sequence) {
				++diag_ahead;
			}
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
			m_lane_done[lane].store(sequence, std::memory_order_seq_cst);
			wake();
			++diag_ops;
			if (++unnotified >= 16u) {
				PublishPrefix();
				m_executed.Notify();
				unnotified = 0;
			}
			if ((++since_check & 7u) == 0u && m_turn.HasWaiter() && TraceNs() - hold_begin > slice_ns) {
				++diag_yields;
				break;
			}
		}
		// (After a yield the head and the prefix are as the last operation left them: bring them up to date.)
		next = operations.TryPeek();
		m_lane_next[lane].store(next != nullptr ? next->sequence : 0u, std::memory_order_seq_cst);
		PublishPrefix();
		const auto hold_end = TraceNs();
		DiagAddGpuThreadWork(hold_end - hold_begin);
		m_turn.Unlock();
		m_executed.Notify();
		wake();
		diag_hold_ns += hold_end - hold_begin;
		++diag_turns;
		report(hold_end);
	}
	m_executed.Notify();
	g_gpu_state = nullptr;
}

'''
a = t.index('// Two execution threads (m_exec2), stage 1. A lane executes the operations of its guest queues in the order the\n')
b = t.index('// Between the command processor thread and the execution thread: resolves what the draws that come up will need\n')
t = t[:a] + lanes + t[b:]
# SendCommand wake stays as it is (m_exec_handover).
out[rel] = (t, crlf)

for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
