#include "graphics/guest_gpu/graphicsRun.h"
#include "common/diagSwitch.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <immintrin.h>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <semaphore>
#include <thread>
#include <vector>

namespace Libs::Graphics {

static thread_local Pm4Execution* g_current_execution = nullptr;
static thread_local GuestGpu*     g_gpu_state         = nullptr;
static thread_local bool          t_pipeline_execution = false; // the execution thread of a pipelined GPU
static thread_local uint64_t      t_operation_sequence = 0;     // of the operation it is executing
static thread_local uint32_t      t_exec_lane          = 0;     // two execution threads: 1 on the compute lane
static std::atomic<bool>          g_gpu_pipelined {false};      // a pipelined GPU was started (GpuPipelined)
static std::atomic<bool>          g_gpu_exec_streams {false};   // two execution lanes with a command stream each

// A stage of the staged pipeline is on unless its file exists or its environment variable is 0.
static bool StageOn(const char* off_file, const char* variable) {
	if (const char* value = std::getenv(variable); value != nullptr && value[0] == '0') return false;
	return !std::filesystem::exists(off_file);
}
// Staged pipeline: set on the command processor thread of a pipelined GPU (it does not own the renderer).
static thread_local GuestGpu*     g_cp_gpu            = nullptr;
static void DiagSetCurrentGuestQueue(int queue); // [diag] defined with g_diag_current_queue below
// [diag] pipeline: the command processor thread's time in submissions, operations emitted, urgent commands run.
static std::atomic<uint64_t> g_diag_pipe_cp_ns {0}, g_diag_pipe_emitted {0}, g_diag_pipe_urgent {0};
// [diag] KYTY_DIAG_IDLE=1: what the execution thread's idle gaps wait for ("[diag] exec idle 2s", ExecutionThread).
// A gap runs from the moment the thread finds no operation to its next operation. The operation carries when its
// submission was enqueued by the guest, taken by the command processor and when it was emitted; the last label or
// interrupt that reached the guest is noted too. The command processor thread alone writes the two "current" values.
namespace {
uint64_t TraceNs();
} // namespace
static bool DiagIdleOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DIAG_IDLE");
		return value != nullptr && value[0] == '1';
	}();
	return on;
}
static std::atomic<uint64_t> g_diag_idle_signal_ns {0};
static uint64_t              g_diag_idle_cur_enqueue_ns = 0, g_diag_idle_cur_pick_ns = 0;
// Submissions that arrived while the command processor waited for the execution thread to run dry.
static uint64_t              g_diag_idle_drain_begin_ns = 0, g_diag_idle_drain_end_ns = 0;
static std::atomic<uint64_t> g_diag_idle_drain_count {0}, g_diag_idle_drain_ns {0};
static void DiagIdleSignal() {
	if (DiagIdleOn()) g_diag_idle_signal_ns.store(TraceNs(), std::memory_order_relaxed);
}
// [diag] resolve stage: draw operations by kind (0 indexed, 1 auto, 2 indirect with GPU-read records, 3 indirect with
// CPU-read records), how many got a resolution, and the draws the CPU-read packets executed.
static std::array<std::atomic<uint64_t>, 4> g_diag_resolve_kind {}, g_diag_resolve_got {};
static std::atomic<uint64_t>                g_diag_cpu_record_draws {0};

// Cheap guest faults served while the GPU thread waits on the GPU (C:/Dev/kyty_waitfaults_off: [diag] A/B).
static bool FastRequestsInWaitApply() {
	static int64_t checked = 0;
	static bool    on      = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = !std::filesystem::exists("C:/Dev/kyty_waitfaults_off");
	}
	return g_gpu_state != nullptr && on && !RendererPaused();
}

static void ServeFastRequestsInWait() {
	if (g_gpu_state != nullptr) g_gpu_state->ServiceFastRequests();
}
// [diag] Dispatch packets suspended for a queue yield, and waits for a yielded queue's tick when nothing
// else could run.
static std::atomic<uint64_t> g_diag_yield_suspends {0}, g_diag_yield_waits {0}, g_diag_yield_wait_ns {0};
// [diag] Frames handed to presentation, for the GPU heartbeat.
static std::atomic<uint32_t>      g_diag_flips        = 0;
static std::atomic<int64_t>       g_diag_last_flip_ms = 0;

GuestGpu::GuestGpu(RenderContext& renderer): m_renderer(renderer) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_gfx_cp = std::make_unique<CommandProcessor>(renderer, 0);
	m_split  = std::filesystem::exists("C:/Dev/kyty_threadsplit_on");
	if (m_split) {
		std::fprintf(stderr, "[split] thread split by guest queue ON, stage 1: a thread for the compute queues, "
		                     "strict turns at the renderer\n");
	}
	if (m_split && std::filesystem::exists("C:/Dev/kyty_threadsplit_streams")) {
		std::fprintf(stderr, "[split] a recorder per thread ON: the compute-queue thread has its own command buffer\n");
		renderer.GetCommandScheduler().EnableStreams();
		if (std::filesystem::exists("C:/Dev/kyty_threadsplit_reserve")) {
			std::fprintf(stderr, "[split] reserved ticks ON: each recorder's open buffer has a tick of its own\n");
			renderer.GetCommandScheduler().EnableReservedTicks();
		}
	}
	// Staged pipeline, last stage: Vulkan recording and submission on a thread of their own (on unless the
	// file C:/Dev/kyty_recordthread_off exists or KYTY_RECORD_THREAD=0; not with the thread split, and not
	// with the compute-only queue lane).
	if (StageOn("C:/Dev/kyty_recordthread_off", "KYTY_RECORD_THREAD")) {
		if (m_split || std::filesystem::exists("C:/Dev/kyty_asyncqueue_on")) {
			std::fprintf(stderr, "[record] recording thread NOT started: the thread split or the compute-only queue lane is on\n");
		} else {
			std::fprintf(stderr, "[record] recording thread ON: commands are recorded into a stream, replayed and submitted "
			                     "by a thread of their own\n");
			renderer.GetCommandScheduler().EnableRecordingThread();
		}
	}
	// Staged pipeline, first stage: this object's thread only parses the command buffers and hands operations to
	// an execution thread, which owns the renderer (on unless the file C:/Dev/kyty_pipeline_off exists or
	// KYTY_PIPELINE=0). Not with the thread split by guest queue.
	if (StageOn("C:/Dev/kyty_pipeline_off", "KYTY_PIPELINE")) {
		if (m_split) {
			std::fprintf(stderr, "[pipeline] NOT started: the thread split by guest queue is on\n");
		} else {
			m_pipelined      = true;
			g_gpu_pipelined.store(true, std::memory_order_relaxed);
			m_pending_writes = std::make_unique<GuestWrite[]>(PendingWriteCapacity);
			m_neutral_state  = {&m_neutral_context, &m_neutral_user_config, &m_neutral_shaders};
			m_gfx_cp->AttachPipeline(this);
			// (Buffers whose descriptors keep waiting for the GPU are left to the shader: ResourceTracking.h.)
			ShaderRecompiler::IR::SrtWalkerEnableRuntimeBuffers(true);
			std::fprintf(stderr, "[pipeline] command processor thread + execution thread ON: command buffers are parsed on "
			                     "one thread and their operations executed on another (registers %zu + %zu + %zu bytes per "
			                     "snapshot, operation %zu bytes)\n",
			             sizeof(HW::Context), sizeof(HW::UserConfig), sizeof(HW::Shader), sizeof(GpuOperation));
			if (StageOn("C:/Dev/kyty_resolve_off", "KYTY_RESOLVE")) {
				m_resolving = true;
				std::fprintf(stderr, "[pipeline] resolve thread ON: the resources of draws are walked ahead of their execution\n");
				m_exec2 = std::filesystem::exists("C:/Dev/kyty_exec2_on");
				if (const char* value = std::getenv("KYTY_EXEC2"); value != nullptr && value[0] == '1') m_exec2 = true;
				if (GpuLanesPreset()) {
					m_exec2 = true;
					std::fprintf(stderr, "[exec2] LANES ON (default; off: KYTY_LANES=0 or C:/Dev/kyty_lanes_off): two lanes, two command "
					                     "streams with reserved ticks, pipeline depth 8192, free order, renderer handed over during "
					                     "download waits (that part off at run time: C:/Dev/kyty_lanes_handover_off)\n");
				}
				if (m_exec2) {
					std::fprintf(stderr, "[exec2] two execution threads ON, stage 1: lane 0 executes the graphics queue's "
					                     "operations, lane 1 the compute queues', in strict order unless C:/Dev/kyty_exec2free_on exists "
					                     "(nothing side by side yet)\n");
					int streams = std::filesystem::exists("C:/Dev/kyty_exec2streams_on") || GpuLanesPreset() ? 2 : 0;
					if (const char* value = std::getenv("KYTY_EXEC2_STREAMS"); value != nullptr && value[0] >= '1' && value[0] <= '2')
						streams = value[0] - '0';
					if (streams != 0) {
						auto& scheduler = renderer.GetCommandScheduler();
						scheduler.EnableStreams();
						if (streams >= 2) scheduler.EnableReservedTicks();
						m_exec_streams = true;
						g_gpu_exec_streams.store(true, std::memory_order_relaxed);
						std::fprintf(stderr, "[exec2] two command streams ON%s: lane 1 records into a command buffer of its own "
						                     "(recording thread %s)\n", streams >= 2 ? " with reserved ticks" : "",
						             scheduler.RecordingThreadOn() ? "per stream" : "off");
					}
				}
				m_resolver = std::jthread([this] { ResolveThread(); });
			}
			if (m_exec2) {
				m_executor  = std::jthread([this] { ExecutionLane(0); });
				m_executor1 = std::jthread([this] { ExecutionLane(1); });
			} else {
				m_executor = std::jthread([this] { ExecutionThread(); });
			}
		}
	}
	m_thread = std::jthread(ThreadRun, this);
	if (m_split) m_compute_thread = std::jthread(ComputeThreadRun, this);
}

uint64_t DiagTakeWaitWithRenderer(uint32_t role); // commandScheduler.cpp

void DiagDownloadWindowsReport(); // bufferCache.cpp

void GuestGpu::TurnLock::Lock() {
	const auto ticket = m_next.fetch_add(1, std::memory_order_acq_rel);
	SplitMark(g_gpu_thread_role, 1u);
	for (uint32_t spin = 0;; ++spin) {
		const auto serving = m_serving.load(std::memory_order_acquire);
		if (serving == ticket) {
			SplitMark(g_gpu_thread_role, 0u);
			return;
		}
		if (spin < 4000u) {
			_mm_pause();
		} else {
			m_serving.wait(serving, std::memory_order_acquire);
		}
	}
}

void GuestGpu::TurnLock::LockPatient() {
	const auto       ticket = m_next.fetch_add(1, std::memory_order_acq_rel);
	Common::SpinWait spin;
	for (;;) {
		const auto serving = m_serving.load(std::memory_order_acquire);
		if (serving == ticket) return;
		if (!spin.Spin()) m_serving.wait(serving, std::memory_order_acquire);
	}
}

void GuestGpu::TurnLock::Unlock() {
	m_serving.fetch_add(1, std::memory_order_acq_rel);
	m_serving.notify_all();
}

namespace {
// [diag] Per thread of the split: time holding the renderer, and time waiting for the other thread to
// hand it over.
std::array<std::atomic<uint64_t>, 2> g_diag_turn_hold_ns {}, g_diag_turn_wait_ns {}, g_diag_turns {};
std::array<std::atomic<uint64_t>, 2> g_diag_turn_yields {};
thread_local uint64_t                t_turn_begin_tsc   = 0; // when this thread last got the renderer
thread_local uint64_t                t_turn_yielded_ns  = 0; // of the current TurnScope: time handed over
// Stage 2a switch, and the time slice in TSC ticks (KYTY_SPLIT_SLICE_US, default 200 us).
bool PacketTurnsOn() {
	static int64_t checked = 0; // read and written under the turn lock
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_threadsplit_packets");
	}
	return on;
}
uint64_t TurnSliceTicks() {
	static const uint64_t ticks = [] {
		const char*    value = std::getenv("KYTY_SPLIT_SLICE_US");
		const uint64_t us    = value != nullptr ? std::strtoull(value, nullptr, 10) : 200u;
		return us * 4000u; // about 4 GHz: an approximate slice is all that is needed
	}();
	return ticks;
}
} // namespace

namespace {
// Stage 3b (run-time switch: file C:/Dev/kyty_threadsplit_pause, with the recorders ordered by conflict):
// the renderer handed over during a GPU wait.
std::atomic<uint64_t> g_diag_pauses {0}, g_diag_pause_ns {0};
thread_local std::chrono::steady_clock::time_point t_pause_begin;
bool PauseOn() {
	static int64_t checked = 0; // read and written under the turn lock
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = GpuLanesHandOver() || std::filesystem::exists("C:/Dev/kyty_threadsplit_pause");
	}
	return on;
}
} // namespace

bool GuestGpu::PauseRelease() {
	auto* gpu = g_gpu_state;
	if (gpu == nullptr || !PauseOn()) return false;
	if (!gpu->m_split) {
		// Two execution lanes: a lane inside one of its own operations (a command of another thread keeps the renderer -
		// the lanes share what runs those).
		if (!gpu->m_exec_streams || !t_pipeline_execution || gpu->m_urgent_running || gpu->m_executing_nested) return false;
	}
	t_pause_begin = std::chrono::steady_clock::now();
	gpu->m_turn.Unlock();
	return true;
}

void GuestGpu::PauseAcquire() {
	auto* gpu = g_gpu_state;
	gpu->m_pause_back.fetch_add(1, std::memory_order_relaxed);
	gpu->m_turn.Lock();
	gpu->m_pause_back.fetch_sub(1, std::memory_order_relaxed);
	gpu->m_renderer.GetCommandScheduler().FlushOtherStream();
	const auto ns = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_pause_begin).count());
	t_turn_yielded_ns += ns; // not time holding the renderer
	t_turn_begin_tsc = __rdtsc();
	g_diag_pauses.fetch_add(1, std::memory_order_relaxed);
	g_diag_pause_ns.fetch_add(ns, std::memory_order_relaxed);
}

// (An experiment, 2026-12-22: the compute queues' thread gave the renderer to the graphics thread between
// any two of its packets. It halved the graphics thread's blocked time, but the graphics thread then
// idled as long waiting for the compute queues' results: the frame rate went down, not up. It also found
// a deadlock of the label operations with a command buffer left open across a hand-over, fixed in
// CommandScheduler::PriorityOperationsThread; one run ended in a device loss whose cause is not known.
// Removed; kyty_tools/patches has the diff.)
void GuestGpu::YieldTurn() {
	if (!m_split || !m_turn.HasWaiter()) return;
	if (__rdtsc() - t_turn_begin_tsc < TurnSliceTicks() || !PacketTurnsOn()) return;
	const auto handed = std::chrono::steady_clock::now();
	m_turn.Unlock();
	m_turn.Lock();
	m_renderer.GetCommandScheduler().FlushOtherStream();
	t_turn_begin_tsc = __rdtsc();
	t_turn_yielded_ns += static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - handed).count());
	g_diag_turn_yields[g_gpu_thread_role].fetch_add(1, std::memory_order_relaxed);
}

// The renderer for one piece of work of a split thread. Without the split: nothing.
struct GuestGpu::TurnScope {
	TurnScope(GuestGpu* gpu, uint32_t role): m_gpu(gpu), m_role(role) {
		if (!m_gpu->m_split) return;
		const auto asked = std::chrono::steady_clock::now();
		m_gpu->m_turn.Lock();
		m_gpu->m_renderer.GetCommandScheduler().FlushOtherStream();
		m_begin           = std::chrono::steady_clock::now();
		t_turn_begin_tsc  = __rdtsc();
		t_turn_yielded_ns = 0;
		g_diag_turn_wait_ns[m_role].fetch_add(
		    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(m_begin - asked).count()),
		    std::memory_order_relaxed);
	}
	~TurnScope() {
		if (!m_gpu->m_split) return;
		m_gpu->m_renderer.GetCommandScheduler().SettleRecorder();
		const auto now = std::chrono::steady_clock::now();
		// Time handed over between packets counts as waiting, not as holding.
		g_diag_turn_hold_ns[m_role].fetch_add(
		    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_begin).count()) -
		        t_turn_yielded_ns,
		    std::memory_order_relaxed);
		g_diag_turn_wait_ns[m_role].fetch_add(t_turn_yielded_ns, std::memory_order_relaxed);
		g_diag_turns[m_role].fetch_add(1, std::memory_order_relaxed);
		static auto last = std::chrono::steady_clock::now(); // under the turn lock
		if (now - last > std::chrono::seconds(2)) {
			const double seconds = std::chrono::duration<double>(now - last).count();
			last                 = now;
			const auto ms        = [&](std::atomic<uint64_t>& value) {
                return static_cast<double>(value.exchange(0, std::memory_order_relaxed)) / 1e6 / seconds;
			};
			const double hold0 = ms(g_diag_turn_hold_ns[0]), wait0 = ms(g_diag_turn_wait_ns[0]);
			const double hold1 = ms(g_diag_turn_hold_ns[1]), wait1 = ms(g_diag_turn_wait_ns[1]);
			std::fprintf(stderr,
			             "[diag] thread split 2s (ms/s): graphics thread holds the renderer %.0f, waits for it %.0f (%llu turns); "
			             "compute thread holds it %.0f, waits for it %.0f (%llu turns); handed over between packets: "
			             "%llu times by the graphics thread, %llu by the compute thread; handed over during GPU waits: %llu "
			             "times, %.0f ms/s; GPU waits holding the renderer: graphics %.0f, compute %.0f ms/s\n",
			             hold0, wait0, static_cast<unsigned long long>(g_diag_turns[0].exchange(0)), hold1, wait1,
			             static_cast<unsigned long long>(g_diag_turns[1].exchange(0)),
			             static_cast<unsigned long long>(g_diag_turn_yields[0].exchange(0)),
			             static_cast<unsigned long long>(g_diag_turn_yields[1].exchange(0)),
			             static_cast<unsigned long long>(g_diag_pauses.exchange(0)),
			             static_cast<double>(g_diag_pause_ns.exchange(0)) / 1e6 / seconds,
			             static_cast<double>(DiagTakeWaitWithRenderer(0)) / 1e6 / seconds,
			             static_cast<double>(DiagTakeWaitWithRenderer(1)) / 1e6 / seconds);
		}
		m_gpu->m_turn.Unlock();
	}
	TurnScope(const TurnScope&)            = delete;
	TurnScope& operator=(const TurnScope&) = delete;

	GuestGpu*                             m_gpu;
	uint32_t                              m_role;
	std::chrono::steady_clock::time_point m_begin;
};

GuestGpu::~GuestGpu() {
	Shutdown();
}

void GuestGpu::Shutdown() {
	std::lock_guard shutdown_lock(m_shutdown_mutex);
	if (m_shutdown_complete) {
		return;
	}
	{
		Common::LockGuard lock(m_queue_mutex);
		m_accepting = false;
		m_stopping  = true;
		m_work_available.SignalAll();
	}
	if (m_compute_thread.joinable()) {
		m_compute_thread.join();
	}
	if (m_thread.joinable()) {
		m_thread.join();
	}
	m_shutdown_complete = true;
}

bool GuestGpu::IsStopping() {
	Common::LockGuard lock(m_queue_mutex);
	return m_stopping;
}

void GuestGpu::SendCommand(Common::UniqueFunction<void>&& command) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	if (m_pipelined) {
		if (g_cp_gpu != nullptr) {
			// From the command processor thread: in operation order.
			m_gfx_cp->EmitHostCommand(std::move(command));
			return;
		}
		// From any other thread: before the execution thread's next operation, as the GPU thread runs commands
		// between two packets without a pipeline.
		{
			Common::LockGuard lock(m_queue_mutex);
			EXIT_IF(!m_accepting);
		}
		{
			std::lock_guard lock(m_urgent_mutex);
			m_urgent_commands.push_back(std::move(command));
			m_urgent_pending.fetch_add(1, std::memory_order_release);
		}
		(m_resolving ? m_resolved : m_operations).Interrupt();
		if (m_exec2) {
			// Either lane may be the one that can take the renderer, and it may sleep waiting for its turn.
			m_resolved1.Interrupt();
			m_exec_handover.fetch_add(1, std::memory_order_seq_cst);
			m_exec_handover.notify_all();
		}
		return;
	}
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	m_commands.push_back(std::move(command));
	m_pending_commands.fetch_add(1, std::memory_order_release);
	if (m_split) {
		m_work_available.SignalAll();
	} else {
		m_work_available.Signal();
	}
}

void GuestGpu::ProcessCommands() {
	while (m_pending_commands.load(std::memory_order_acquire) != 0) {
		Common::UniqueFunction<void> command;
		{
			Common::LockGuard lock(m_queue_mutex);
			// Thread split: the other thread may have taken the command since the count was read.
			if (m_split && m_commands.empty()) return;
			EXIT_IF(m_commands.empty());
			command = std::move(m_commands.front());
			m_commands.pop_front();
			EXIT_IF(m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
		}
		command();
	}
}

void GuestGpu::SendCommandSyncFast(Common::UniqueFunction<bool>&& fast, Common::UniqueFunction<void>&& full) {
	EXIT_IF(!fast || !full);
	if (IsGpuThread()) {
		full();
		return;
	}
	if (m_pipelined && g_cp_gpu != nullptr) {
		// The command processor read memory the GPU wrote: the operations emitted so far may write it too.
		ExecuteSync(std::move(full));
		return;
	}
	auto request  = std::make_shared<FastRequest>();
	request->fast = std::move(fast);
	{
		std::scoped_lock lock(m_fast_mutex);
		m_fast.push_back(request);
		m_pending_fast.fetch_add(1, std::memory_order_release);
	}
	SendCommand([this, request, operation = std::move(full)]() mutable {
		if (!request->claimed) {
			request->claimed = true;
			operation();
			request->done.release();
		}
		// Requests the full path finished leave the fast queue here when nothing served it.
		std::scoped_lock lock(m_fast_mutex);
		while (!m_fast.empty() && m_fast.front()->claimed) {
			m_fast.pop_front();
			m_pending_fast.fetch_sub(1, std::memory_order_acq_rel);
		}
	});
	request->done.acquire();
}

void GuestGpu::ServiceFastRequests() {
	while (m_pending_fast.load(std::memory_order_acquire) != 0) {
		std::shared_ptr<FastRequest> request;
		{
			std::scoped_lock lock(m_fast_mutex);
			if (m_fast.empty()) return;
			request = std::move(m_fast.front());
			m_fast.pop_front();
			m_pending_fast.fetch_sub(1, std::memory_order_acq_rel);
		}
		if (request->claimed) continue;
		if (request->fast()) {
			request->claimed = true;
			request->done.release();
		}
	}
}

void GuestGpu::SendCommandSync(Common::UniqueFunction<void>&& command) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	if (m_pipelined && g_cp_gpu != nullptr) {
		ExecuteSync(std::move(command));
		return;
	}
	std::binary_semaphore done {0};
	SendCommand([operation = std::move(command), &done]() mutable {
		operation();
		done.release();
	});
	done.acquire();
}

void GuestGpu::Submit(std::span<const uint32_t> commands) {
	if (commands.empty()) {
		return;
	}
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 0;
	submission.commands = commands;
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitCompute(uint32_t queue, std::span<const uint32_t> commands) {
	EXIT_IF(commands.empty());

	EXIT_NOT_IMPLEMENTED(queue < ComputeQueueBase || queue >= ComputeQueueBase + ComputeQueueCount);

	const auto compute_queue = queue - ComputeQueueBase;
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 1 + compute_queue;
	submission.commands = commands;
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitFlipPreparation(uint64_t request_id) {
	Submission submission;
	submission.type            = SubmissionType::FlipPreparation;
	submission.queue_id        = 0;
	submission.flip_request_id = request_id;
	Enqueue(std::move(submission));
}

void GuestGpu::SuspendPoint() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	// Do not hold a queue lock while waiting: asynchronous work may be needed to
	// process the preceding graphics frame. The first point returns immediately.
	m_suspend_point_ready.acquire();
	Submission submission;
	submission.type = SubmissionType::SuspendPoint;
	Enqueue(std::move(submission));
	m_done_num++;
}

int GuestGpu::GetFrameNum() const {
	return m_done_num;
}

CommandProcessor& GuestGpu::GetProcessor(uint32_t queue_id) {
	if (queue_id == 0) {
		return *m_gfx_cp;
	}
	auto& processor = m_compute_cp[queue_id - 1];
	if (processor == nullptr) {
		processor = std::make_unique<CommandProcessor>(m_renderer, ComputeQueueBase + queue_id - 1);
		if (m_pipelined) processor->AttachPipeline(this);
	}
	return *processor;
}

void CommandProcessor::Reset() {
	m_sh_ctx.Reset();
	m_ucfg.Reset();
	m_ctx.Reset();
	m_saved_ctx.reset();
	m_index_type_and_size              = 0;
	m_index_buffer_size                = 0;
	m_index_base_addr                  = 0;
	m_num_instances.value              = 1;
	m_num_instances.sequence++;
	m_ctx_dirty = m_ucfg_dirty = m_sh_ctx_dirty = true;
	m_predicate_skip                   = false;
	m_draw_indirect_args_base_addr     = 0;
	m_dispatch_indirect_args_base_addr = 0;
}

// Pops a pushed context, then resets the register state the operation bits name.
void CommandProcessor::ResetQueue(uint32_t op) {
	m_ctx_dirty = m_ucfg_dirty = m_sh_ctx_dirty = true;
	if ((op & Pm4::ResetQueueOp::PopContext) != 0 && m_saved_ctx.has_value()) {
		ApplyContextStateOperation(ContextStateOperation::Pop);
	}
	if ((op & Pm4::ResetQueueOp::CxState) != 0) {
		m_ctx.Reset();
	}
	if ((op & Pm4::ResetQueueOp::ShState) != 0) {
		m_sh_ctx.Reset();
	}
	if ((op & Pm4::ResetQueueOp::UcState) != 0) {
		m_ucfg.Reset();
	}
}

void CommandProcessor::ApplyContextStateOperation(ContextStateOperation operation) {
	m_ctx_dirty = true;
	switch (operation) {
		case ContextStateOperation::Clear: m_ctx.Reset(); break;
		case ContextStateOperation::Push:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			break;
		case ContextStateOperation::Pop:
			EXIT_IF(!m_saved_ctx.has_value());
			m_ctx = *m_saved_ctx;
			m_saved_ctx.reset();
			break;
		case ContextStateOperation::PushClear:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			m_ctx.Reset();
			break;
	}
}

// Staged pipeline, first stage (design and parts of the code ported from the KytyPS5-GTA fork: TheCruZ, taken from
// simnJS/KytyPS5-GTA, GPL-2.0). Every effect of a command buffer on the renderer or on what the guest sees is an
// OPERATION: the packet handlers (the decode side) only make and emit them, the Execute* functions (the execution
// side) are the only ones that touch the renderer. Without a pipeline an operation executes when it is emitted, on
// the same thread and with the live registers: exactly what the handlers did themselves before. A pipelined GPU
// (GuestGpu, start-up switch) queues them for its execution thread, draws and dispatches with register snapshots.
size_t GpuPipelineDepth() noexcept {
	static const size_t depth = [] {
		size_t value = 256;
		if (GpuLanesPreset()) value = 8192; // (both lanes are to have work at once)
		if (const char* text = std::getenv("KYTY_PIPE_DEPTH"); text != nullptr) value = std::strtoull(text, nullptr, 10);
		value = std::bit_ceil(std::min<size_t>(std::max<size_t>(value, 256u), 65536u));
		if (value != 256u) std::fprintf(stderr, "[pipeline] depth %zu operations (KYTY_PIPE_DEPTH)\n", value);
		return value;
	}();
	return depth;
}

GpuOperation CommandProcessor::MakeOperation(GpuOperationKind kind) {
	GpuOperation operation;
	operation.kind            = kind;
	operation.processor       = this;
	operation.num_instances   = m_num_instances;
	operation.end_draw_window = std::exchange(m_end_draw_window, false);
	operation.barrier         = std::exchange(m_emit_barrier, false);
	if (m_pipeline == nullptr) {
		operation.state = {&m_ctx, &m_ucfg, &m_sh_ctx};
	} else if (kind == GpuOperationKind::Callback) {
		// Only draws and dispatches read registers.
		operation.state = m_pipeline->NeutralState();
	} else {
		operation.state = SnapshotState(m_pipeline->NextSequence());
	}
	return operation;
}

template <typename T>
T* CommandProcessor::Snapshot(SnapshotRing<T>& ring, const T& live, bool& dirty, uint64_t sequence) {
	if (dirty || ring.current == SnapshotRing<T>::Size()) {
		if (ring.slots == nullptr) {
			ring.slots    = std::make_unique<typename SnapshotRing<T>::Slot[]>(SnapshotRing<T>::Size());
			ring.last_use = std::make_unique<uint64_t[]>(SnapshotRing<T>::Size());
		}
		// The execution thread publishes an operation's sequence after it stopped reading the operation's
		// snapshots; the wait acquires that.
		m_pipeline->WaitForExecution(ring.last_use[ring.next]);
		ring.slots[ring.next].value = live;
		ring.current                = ring.next;
		ring.next                   = (ring.next + 1) % SnapshotRing<T>::Size();
		dirty                       = false;
	}
	// The operation built from this state is the next one the command processor emits.
	ring.last_use[ring.current] = sequence;
	return &ring.slots[ring.current].value;
}

GpuRegisterState CommandProcessor::SnapshotState(uint64_t sequence) {
	GpuRegisterState state;
	state.context     = Snapshot(m_ctx_snapshots, m_ctx, m_ctx_dirty, sequence);
	state.user_config = Snapshot(m_ucfg_snapshots, m_ucfg, m_ucfg_dirty, sequence);
	state.shaders     = Snapshot(m_sh_ctx_snapshots, m_sh_ctx, m_sh_ctx_dirty, sequence);
	return state;
}

uint64_t CommandProcessor::Emit(GpuOperation&& operation) {
	if (m_pipeline != nullptr) {
		return m_pipeline->EmitOperation(std::move(operation));
	}
	Execute(operation);
	return 0;
}

uint64_t CommandProcessor::EmitCallback(GpuCallback&& callback) {
	auto operation     = MakeOperation(GpuOperationKind::Callback);
	operation.callback = std::move(callback);
	return Emit(std::move(operation));
}

void CommandProcessor::RunOnExecution(GpuCallback&& callback) {
	const auto sequence = EmitCallback(std::move(callback));
	if (m_pipeline != nullptr) m_pipeline->WaitForExecution(sequence);
}

void CommandProcessor::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value) {
	if (m_pipeline != nullptr && size != 0) {
		m_pipeline->NoteGuestWrite(sequence, address, size, value, IsAsyncComputeQueue() ? 1u : 0u);
	}
}

void CommandProcessor::Execute(GpuOperation& operation) {
	EXIT_IF(operation.processor != this);
	t_operation_sequence = operation.sequence;
	if (m_pipeline != nullptr) {
		DiagSetCurrentGuestQueue(static_cast<int>(QueueIndex()));
		if (operation.end_draw_window) m_renderer.GetBufferCache().EndDrawWindow();
		// Binds the operation's registers and begins a command buffer if none is open (without a pipeline
		// BufferInit does both once per submission).
		GetScheduler().Begin(*operation.state.context, *operation.state.user_config, *operation.state.shaders);
	}
	switch (operation.kind) {
		case GpuOperationKind::DrawIndex:
		case GpuOperationKind::DrawAuto:
		case GpuOperationKind::DrawIndirect: {
			// What the resolve thread walked ahead serves the draw's lookups (of an indirect packet: its first draw's).
			auto& executor = m_renderer.GetRenderExecutor();
			if (operation.resolved != nullptr) executor.UseResolvedDraw(operation.resolved);
			if (operation.kind == GpuOperationKind::DrawIndex) {
				ExecuteDrawIndex(operation);
			} else if (operation.kind == GpuOperationKind::DrawAuto) {
				ExecuteDrawAuto(operation);
			} else {
				ExecuteDrawIndirect(operation);
			}
			if (operation.resolved != nullptr) {
				executor.UseResolvedDraw(nullptr);
				RenderExecutor::ReleaseResolvedDraw(operation.resolved);
			}
			break;
		}
		case GpuOperationKind::DispatchDirect: {
			const auto& dispatch = operation.dispatch;
			ExecuteDispatch(operation, dispatch.thread_group_x, dispatch.thread_group_y, dispatch.thread_group_z,
			                dispatch.mode);
			break;
		}
		case GpuOperationKind::DispatchIndirect: ExecuteDispatchIndirect(operation); break;
		case GpuOperationKind::Callback:
			if (operation.callback) {
				operation.callback();
			}
			break;
	}
}

void CommandProcessor::BufferInit() {
	if (m_pipeline != nullptr) {
		// Executing any operation binds its registers and begins a command buffer.
		EmitCallback([this] { m_draws = 0; });
		return;
	}
	m_draws = 0;
	GetScheduler().Begin(m_ctx, m_ucfg, m_sh_ctx);
}

void DiagEmptyFlushes(); // commandScheduler.cpp

void CommandProcessor::BufferFlush() {
	EmitCallback([this] {
		// The end of a guest submission. A command buffer that recorded nothing is not submitted.
		GetScheduler().FlushIfRecorded();
		DiagEmptyFlushes();
		// The occlusion counters reach a guest that polls them without waiting for a later fence.
		m_renderer.GetOcclusionQueries().Publish();
	});
}

void CommandProcessor::BufferWait() {
	BufferInit();
	RunOnExecution([this] { GetScheduler().Finish(); });
}

void CommandProcessor::RunGarbageCollector() {
	EmitCallback([this] { m_renderer.RunGarbageCollector(); });
}

void CommandProcessor::WaitForRewind(bool valid) {
	if (!valid) {
		SuspendPm4();
	}
}

int DiagCurrentGuestQueue(); // [diag] the guest queue being processed (defined below)

namespace {
// [diag] Slots of waits that stalled, and GPU packets writing them.
std::mutex                                  g_diag_slot_mutex;
std::vector<uint64_t>                       g_diag_slots;
const std::chrono::steady_clock::time_point g_diag_t0 = std::chrono::steady_clock::now();

double DiagMs() {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_diag_t0).count();
}

// [diag] Trace of the GPU thread's work by guest queue, for an offline replay as one thread per
// queue. While the file C:/Dev/kyty_trace_on exists, events go to C:/Dev/kyty_trace_queues.txt
// (times in ns since start):
//   S id queue type enqueue start end gpu_wait result block_kind block_addr   one Process() call
//       (type 0 commands, 1 flip, 2 suspend point; result C complete, B blocked on a guest wait)
//   K start end gpu_wait                 a command sent to the GPU thread (label writes, faults)
//   L queue addr size time op            a label or data write issued by a packet
//   D addr time                          the label's deferred operation ran (its host tick is done)
//   W addr time                          the label reached guest memory
//   R queue addr time passed             a guest wait (wait_reg_mem) was evaluated
bool TraceOn() {
	static std::atomic<int64_t> checked {0};
	static std::atomic<bool>    on {false};
	if (const auto now = Common::CoarseNowNs(); now - checked.load(std::memory_order_relaxed) > 1'000'000'000ll) {
		checked.store(now, std::memory_order_relaxed);
		on.store(std::filesystem::exists("C:/Dev/kyty_trace_on"), std::memory_order_relaxed);
	}
	return on.load(std::memory_order_relaxed);
}
uint64_t TraceNs() {
	return static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_diag_t0).count());
}
void TraceLine(const std::string& line) {
	static std::mutex  mutex;
	static std::string text;
	std::scoped_lock   lock {mutex};
	text += line;
	text += '\n';
	if (text.size() < (1u << 18u)) return;
	if (std::FILE* file = std::fopen("C:/Dev/kyty_trace_queues.txt", "ab"); file != nullptr) {
		std::fwrite(text.data(), 1, text.size(), file);
		std::fclose(file);
	}
	text.clear();
}
// GPU thread: the wait for the GPU inside the current call, and what a suspended submission waits for.
uint64_t g_trace_wait_ns    = 0;
uint64_t g_trace_block_addr = 0;
uint32_t g_trace_block_kind = 0; // 1 wait_reg_mem, 2 mem semaphore, 3 occlusion results, 5 other
// Staged pipeline: the trace goes by UNITS. The command processor thread begins a unit with every Process() call,
// behind every guest wait it evaluates, behind every label it notes and behind every wait for the execution; an
// operation carries the unit that emitted it and the execution thread reports its time per unit:
//   P unit id queue type enqueue start end blocked result block_kind block_addr   one Process() call on the
//       command processor thread (blocked: of it waiting for the execution thread - a full queue, WaitForExecution)
//   X unit queue first_seq last_seq start end busy gpu_wait count   the unit's operations on the execution thread
//   N seq unit addr size known       a guest write of up to 8 bytes noted for operation seq (the unit ends with it)
//   E unit seq begin end             the command processor waited for operation seq; unit = the one behind the wait
//   R queue addr time passed unit    unit = the one behind the wait
//   K start end gpu_wait nested      nested = of it operations run inside the command (they are in their X)
std::atomic<uint32_t> g_trace_unit {0};
uint64_t              g_trace_cp_blocked_ns = 0; // command processor thread
struct TraceExecUnit {                           // execution thread
	uint32_t unit  = 0;
	int      queue = -1;
	uint64_t first = 0, last = 0, start = 0, end = 0, busy = 0, wait = 0, count = 0, nested = 0;
	void     Flush() {
		if (count != 0)
			TraceLine(fmt::format("X {} {} {} {} {} {} {} {} {}", unit, queue, first, last, start, end, busy, wait, count));
		count = busy = wait = 0;
	}
	void Add(uint32_t op_unit, int op_queue, uint64_t sequence, uint64_t t0, uint64_t t1, uint64_t gpu_wait) {
		if (count != 0 && op_unit != unit) Flush();
		if (count == 0) {
			unit  = op_unit;
			queue = op_queue;
			first = sequence;
			start = t0;
		}
		last = sequence;
		end  = t1;
		busy += t1 - t0;
		wait += gpu_wait;
		nested += t1 - t0;
		++count;
	}
};
TraceExecUnit g_trace_exec;

void DiagNoteSlot(uint64_t address) {
	std::scoped_lock lock {g_diag_slot_mutex};
	if (std::ranges::find(g_diag_slots, address) == g_diag_slots.end() && g_diag_slots.size() < 64)
		g_diag_slots.push_back(address);
}
} // namespace

void DiagCheckSlotWrite(const char* op, uint64_t dst, uint64_t size, uint64_t value, int queue) {
	if (TraceOn() && size <= 8u)
		TraceLine(fmt::format("L {} {:x} {} {} {}", DiagCurrentGuestQueue(), dst, size, TraceNs(), op));
	std::scoped_lock lock {g_diag_slot_mutex};
	for (const auto slot: g_diag_slots) {
		if (slot >= dst && slot < dst + size) {
			std::fprintf(stderr, "[diag] t=%.0f ms queue 0x%x %s writes wait slot 0x%llx (dst 0x%llx size %llu value 0x%llx)\n",
			             DiagMs(), queue, op, (unsigned long long)slot, (unsigned long long)dst,
			             (unsigned long long)size, (unsigned long long)value);
		}
	}
}

bool TestWaitRegMemValue(uint64_t value, uint64_t ref, uint64_t mask, uint32_t func) {
	switch (func) {
		case 0: return true;
		case 1: return (value & mask) < ref;
		case 2: return (value & mask) <= ref;
		case 3: return (value & mask) == ref;
		case 4: return (value & mask) != ref;
		case 5: return (value & mask) >= ref;
		case 6: return (value & mask) > ref;
		default: EXIT("unknown wait compare function: %" PRIu32 "\n", func);
	}

	return false;
}

namespace {
// Labels written only after their work completed (docs/readback-redesign.md). The command processor
// keeps seeing them at once: all guest queues run on one host queue in order, so a GPU-side wait on
// a label is already satisfied by submission order, as with the immediate label. GPU thread only.
struct QueuedLabel {
	uint64_t value  = 0;
	uint32_t size   = 0;
	uint64_t serial = 0;
};
std::unordered_map<uint64_t, QueuedLabel> g_queued_labels;
uint64_t                                  g_queued_label_serial = 0;
// The map belongs to the GPU thread; a pipelined GPU's command processor thread reads it (ReadLabel).
std::mutex g_queued_labels_mutex;

bool QueuedLabelPending(uint64_t vaddr) {
	std::scoped_lock lock {g_queued_labels_mutex};
	return g_queued_labels.contains(vaddr);
}
void QueuedLabelSet(uint64_t vaddr, uint64_t value, uint32_t size, uint64_t serial) {
	std::scoped_lock lock {g_queued_labels_mutex};
	g_queued_labels[vaddr] = {value, size, serial};
}
// Labels to one address reach the guest in the order the game issued them. A queued label lands when the work in
// front of it has completed; a later label to the same address can be written AT ONCE meanwhile (its bytes lie in a
// range a shader has been bound to write since: ExecuteReleaseMem's immediate path). The queued one must then not
// land on top of it: the older value would stay, and a game that polls the label for the newer one waits for ever
// (Wolverine: the main thread spins on a 64-bit sync counter while loading into gameplay, GPU idle, no error -
// three boots of 2026-12-24). Per address: the newest serial a write at once has overtaken.
std::unordered_map<uint64_t, uint64_t> g_label_overtaken;

// [diag] The last label events, dumped by the heartbeat when the game has stopped submitting (a game that waits
// for a label that never arrives): 'Q' queued, 'L' a queued one landed, 'S' a queued one skipped (overtaken),
// 'I' written at once through the guest mapping, 'B' written at once to the backing store only, 'N' an end-of-pipe
// packet that writes nothing (interrupt only).
struct DiagLabelEvent {
	char     kind = 0;
	int8_t   queue = 0;
	uint8_t  size = 0;
	uint64_t address = 0, value = 0, serial = 0;
	int64_t  ns = 0;
};
std::array<DiagLabelEvent, 8192> g_diag_label_events {};
// [diag] Per label address: the value the last label wrote there (under g_queued_labels_mutex). At the next landing
// and at a stall, guest memory is compared with it: something else changed the label in between, or a queued label
// landed after a later one.
struct DiagLabelLast {
	uint64_t value = 0, serial = 0;
	uint32_t size = 0;
};
std::unordered_map<uint64_t, DiagLabelLast> g_diag_label_last;
void DiagLabelCheck(uint64_t vaddr, uint64_t value, uint32_t size, uint64_t serial, const char* how) {
	static uint32_t  logged = 0;
	std::scoped_lock lock {g_queued_labels_mutex};
	auto&            last = g_diag_label_last[vaddr];
	if (last.size == size && size != 0u) {
		uint64_t now = 0;
		// (0: the game cleared the label itself before it issued the next one.)
		if (logged < 60u && LibKernel::Memory::TryReadBacking(vaddr, &now, size) && now != last.value && now != 0u) {
			++logged;
			std::fprintf(stderr, "[label] 0x%llx holds 0x%llx before label %llu (%s) writes 0x%llx, but the last label (%llu) wrote "
			             "0x%llx: something else wrote it\n", static_cast<unsigned long long>(vaddr),
			             static_cast<unsigned long long>(now), static_cast<unsigned long long>(serial), how,
			             static_cast<unsigned long long>(value), static_cast<unsigned long long>(last.serial),
			             static_cast<unsigned long long>(last.value));
		}
		// A queued label that lands after a later-issued one to its address (serials count the queued labels in the
		// order the game issued them).
		static uint32_t out_of_order = 0;
		if (serial != 0u && last.serial != 0u && serial < last.serial && out_of_order++ < 40u) {
			std::fprintf(stderr, "[label] 0x%llx OUT OF ORDER: label %llu (%s) writes 0x%llx after label %llu wrote 0x%llx\n",
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(serial), how,
			             static_cast<unsigned long long>(value), static_cast<unsigned long long>(last.serial),
			             static_cast<unsigned long long>(last.value));
		}
	}
	last = {value, serial, size};
}
std::atomic<uint32_t>           g_diag_label_next {0};
void DiagLabelEventNote(char kind, uint64_t address, uint64_t value, uint32_t size, uint64_t serial) {
	auto& e = g_diag_label_events[g_diag_label_next.fetch_add(1, std::memory_order_relaxed) % g_diag_label_events.size()];
	e       = {kind, static_cast<int8_t>(DiagCurrentGuestQueue()), static_cast<uint8_t>(size), address, value, serial,
	           Common::CoarseNowNs()};
}
void DiagLabelEventsDump() {
	const auto next = g_diag_label_next.load(std::memory_order_relaxed);
	const auto now  = Common::CoarseNowNs();
	std::fprintf(stderr, "[label] the last label events (newest last; Q queued, L landed, S skipped, I at once, B at once to the "
	             "backing store, N none):\n");
	{
		// What guest memory holds now where labels were written: differences from the last label.
		std::scoped_lock lock {g_queued_labels_mutex};
		uint32_t         shown = 0;
		for (const auto& [vaddr, last]: g_diag_label_last) {
			uint64_t held = 0;
			if (last.size == 0u || !LibKernel::Memory::TryReadBacking(vaddr, &held, last.size) || held == last.value) continue;
			if (shown++ < 40u)
				std::fprintf(stderr, "[label]   0x%llx holds 0x%llx now, the last label (%llu) wrote 0x%llx\n",
				             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(held),
				             static_cast<unsigned long long>(last.serial), static_cast<unsigned long long>(last.value));
		}
		std::fprintf(stderr, "[label]   %u of %zu label addresses do not hold their last label's value; %zu labels are still queued\n",
		             shown, g_diag_label_last.size(), g_queued_labels.size());
		for (const auto& [vaddr, queued]: g_queued_labels)
			std::fprintf(stderr, "[label]   still queued: 0x%llx <- 0x%llx (label %llu)\n", static_cast<unsigned long long>(vaddr),
			             static_cast<unsigned long long>(queued.value), static_cast<unsigned long long>(queued.serial));
	}
	const auto count = std::min<uint32_t>(next, 1500u);
	for (uint32_t i = next - count; i != next; ++i) {
		const auto& e = g_diag_label_events[i % g_diag_label_events.size()];
		std::fprintf(stderr, "[label]   %c q%d 0x%llx <- 0x%llx (%u bytes) label %llu, %.1f ms ago\n", e.kind, e.queue,
		             static_cast<unsigned long long>(e.address), static_cast<unsigned long long>(e.value), e.size,
		             static_cast<unsigned long long>(e.serial), static_cast<double>(now - e.ns) / 1e6);
	}
}
std::atomic<uint64_t>                  g_diag_labels_overtaken {0}, g_diag_labels_skipped {0};
// [diag] Commands a waiting command ran in front of later arrivals (GuestGpu::ExecuteWhile).
std::atomic<uint64_t>                  g_diag_urgent_kept_order {0};

// A label is written to guest memory at once: queued labels to the address issued before it are void.
void QueuedLabelOvertaken(uint64_t vaddr, uint64_t value) {
	std::scoped_lock lock {g_queued_labels_mutex};
	const auto       found = g_queued_labels.find(vaddr);
	if (found == g_queued_labels.end()) return;
	static uint32_t logged = 0;
	if (logged++ < 24u)
		std::fprintf(stderr, "[label] 0x%llx: value 0x%llx is written at once while value 0x%llx (label %llu) is still queued; the "
		             "queued one will not land\n", static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(value),
		             static_cast<unsigned long long>(found->second.value), static_cast<unsigned long long>(found->second.serial));
	g_diag_labels_overtaken.fetch_add(1, std::memory_order_relaxed);
	g_label_overtaken[vaddr] = g_queued_label_serial;
	g_queued_labels.erase(found);
}
// A queued label is about to land: false if a later label was written at once since (it must not be written).
// Otherwise the caller writes it now.
bool QueuedLabelLands(uint64_t vaddr, uint64_t serial, uint64_t value, uint32_t size) {
	std::scoped_lock lock {g_queued_labels_mutex};
	if (const auto overtaken = g_label_overtaken.find(vaddr); overtaken != g_label_overtaken.end() && serial <= overtaken->second) {
		g_diag_labels_skipped.fetch_add(1, std::memory_order_relaxed);
		DiagLabelEventNote('S', vaddr, value, size, serial);
		return false;
	}
	DiagLabelEventNote('L', vaddr, value, size, serial);
	if (const auto found = g_queued_labels.find(vaddr); found != g_queued_labels.end() && found->second.serial == serial) {
		g_queued_labels.erase(found);
	}
	return true;
}

template <typename T>
T ReadLabel(const T* addr) {
	// (Read before the lock: the read may fault and wait for the GPU thread, which takes the lock for its labels.)
	T                value = *addr;
	std::scoped_lock lock {g_queued_labels_mutex};
	if (g_queued_labels.empty()) return value;
	auto*      bytes = reinterpret_cast<uint8_t*>(&value);
	const auto base  = reinterpret_cast<uint64_t>(addr);
	for (uint64_t at = base - 4u; at < base + sizeof(T); at += 4u) {
		const auto found = g_queued_labels.find(at);
		if (found == g_queued_labels.end()) continue;
		for (uint32_t i = 0; i < found->second.size; ++i) {
			const auto byte = at + i;
			if (byte >= base && byte < base + sizeof(T))
				bytes[byte - base] = static_cast<uint8_t>(found->second.value >> (8u * i));
		}
	}
	return value;
}
} // namespace

// Guest memory a wait or a condition reads. A pipelined command processor runs ahead of the execution: a write
// of an operation that has not executed yet counts with its value when the command processor knows it (labels,
// WRITE_DATA), and is waited for otherwise.
template <typename T>
T CommandProcessor::ReadDecision(const T* addr) {
	if (m_pipeline != nullptr) {
		// (Two lanes: what the queue emits next was decided on this memory - see GpuOperation::sync_point.)
		m_pipeline->NoteDecision(IsAsyncComputeQueue() ? 1u : 0u);
		T value {};
		if (m_pipeline->PendingWriteValue(reinterpret_cast<uint64_t>(addr), &value, sizeof(T), IsAsyncComputeQueue() ? 1u : 0u)) {
			return value;
		}
	}
	return ReadLabel(addr);
}

template <typename T>
T CommandProcessor::ReadDecisionValue(uint64_t address) {
	if (m_pipeline == nullptr) return *reinterpret_cast<const volatile T*>(address);
	return ReadDecision(reinterpret_cast<const T*>(address));
}
template uint32_t CommandProcessor::ReadDecisionValue<uint32_t>(uint64_t);
template uint64_t CommandProcessor::ReadDecisionValue<uint64_t>(uint64_t);

template <typename T>
void CommandProcessor::WaitRegMem(uint32_t func, const T* addr, T ref, T mask, uint32_t wait_op) {
	EXIT_IF(addr == nullptr);
	if ((wait_op & ~1u) != 0) {
		EXIT("unsupported wait_reg_mem operation: 0x%08" PRIx32 "\n", wait_op);
	}

	// [diag] Report a wait that keeps failing: the queue stops here until the value arrives.
	// Tracked per address: queues sharing the GPU thread may each wait on their own value.
	// Blocked queues are retried about every 100 ms, so a gap of over a second means the
	// earlier wait at this address was satisfied and this is a new one.
	struct DiagWait {
		uint64_t                              ref = 0;
		std::chrono::steady_clock::time_point since;
		std::chrono::steady_clock::time_point last_seen;
		std::chrono::steady_clock::time_point reported;
	};
	thread_local std::unordered_map<const void*, DiagWait> diag_waits;
	// [diag] trace: every guest wait, also the ones that pass at once (R queue addr time passed).
	if (TraceOn())
		TraceLine(fmt::format("R {} {:x} {} {} {}", DiagCurrentGuestQueue(), reinterpret_cast<uint64_t>(addr), TraceNs(),
		                      TestWaitRegMemValue(ReadDecision(addr), ref, mask, func) ? 1 : 0,
		                      m_pipeline != nullptr ? g_trace_unit.fetch_add(1, std::memory_order_relaxed) + 1 : 0u));
	if (TestWaitRegMemValue(ReadDecision(addr), ref, mask, func)) {
		if (const auto found = diag_waits.find(addr); found != diag_waits.end()) {
			const auto waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - found->second.since).count();
			if (waited > 0.5) {
				std::fprintf(stderr, "[diag] t=%.0f ms queue 0x%x wait_reg_mem released after %.2f s: addr=%p value=0x%llx\n",
				             DiagMs(), m_interrupt_event_id, waited, static_cast<const void*>(addr),
				             static_cast<unsigned long long>(*addr));
			}
			diag_waits.erase(found);
		}
	} else {
		const auto now = std::chrono::steady_clock::now();
		auto [entry, inserted] = diag_waits.try_emplace(addr);
		auto& diag             = entry->second;
		if (inserted || diag.ref != static_cast<uint64_t>(ref) ||
		    now - diag.last_seen > std::chrono::seconds(1)) {
			diag = {.ref = static_cast<uint64_t>(ref), .since = now, .last_seen = now, .reported = {}};
		}
		diag.last_seen = now;
		if (now - diag.since > std::chrono::milliseconds(500)) DiagNoteSlot(reinterpret_cast<uint64_t>(addr));
		if (now - diag.since > std::chrono::seconds(2) &&
		    now - diag.reported > std::chrono::seconds(5)) {
			diag.reported = now;
			const auto seconds =
			    std::chrono::duration_cast<std::chrono::milliseconds>(now - diag.since).count() / 1000.0;
			std::fprintf(stderr,
			             "[diag] wait_reg_mem stuck %.1f s: addr=%p value=0x%llx ref=0x%llx mask=0x%llx "
			             "func=%u size=%u thread=%zx queue=0x%x backing=%s\n",
			             seconds, static_cast<const void*>(addr),
			             static_cast<unsigned long long>(*addr), static_cast<unsigned long long>(ref),
			             static_cast<unsigned long long>(mask), func, static_cast<unsigned>(sizeof(T) * 8u),
			             std::hash<std::thread::id> {}(std::this_thread::get_id()), m_interrupt_event_id,
			             [&] {
				             T    backing {};
				             if (!LibKernel::Memory::TryReadBacking(reinterpret_cast<uint64_t>(addr), &backing, sizeof(T)))
					             return std::string("unreadable");
				             return fmt::format("0x{:x}{}", static_cast<uint64_t>(backing),
				                                backing == *addr ? "" : " DIFFERS");
			             }().c_str());
			std::fflush(stderr);
		}
		g_trace_block_kind = 1;
		g_trace_block_addr = reinterpret_cast<uint64_t>(addr);
		SuspendPm4();
	}
}

template void CommandProcessor::WaitRegMem<uint32_t>(uint32_t, const uint32_t*, uint32_t, uint32_t,
                                                     uint32_t);
template void CommandProcessor::WaitRegMem<uint64_t>(uint32_t, const uint64_t*, uint64_t, uint64_t,
                                                     uint32_t);

void CommandProcessor::MemSemaphore(uint64_t* counter, bool signal, bool write) {
	if (signal) {
		*counter = write ? 1u : *counter + 1u;
	} else if (*counter == 0) {
		g_trace_block_kind = 2;
		g_trace_block_addr = reinterpret_cast<uint64_t>(counter);
		SuspendPm4();
	} else {
		(*counter)--;
	}
}

void CommandProcessor::WriteData(uint64_t dst, const uint32_t* src, uint32_t dw_num,
                                 uint32_t write_control) {
	DiagCheckSlotWrite("write_data", dst, ((write_control >> 16u) & 0x1u) != 0 ? 4u : dw_num * 4ull,
	                   dw_num > 0 ? src[0] | (dw_num > 1 ? static_cast<uint64_t>(src[1]) << 32u : 0u) : 0u,
	                   m_interrupt_event_id);
	const uint32_t dst_sel = ((write_control >> 30u) & 0x1u) | ((write_control >> 7u) & 0x1eu);
	const bool     write_one_address = ((write_control >> 16u) & 0x1u) != 0;

	switch (dst_sel) {
		case 0:
		case 2:
		case 4:
		case 5:
		case 6: break;
		default: EXIT("unsupported writeData destination selector 0x%02" PRIx32 "\n", dst_sel);
	}

	// The source dwords are in the command buffer, which stays valid until the guest sees a later label.
	const auto sequence =
	    EmitCallback([this, dst, src, dw_num, write_control] { ExecuteWriteData(dst, src, dw_num, write_control); });
	if (dst_sel != 6 && dw_num != 0) {
		if (write_one_address) {
			NoteGuestWrite(sequence, dst, 4u, src + dw_num - 1);
		} else {
			NoteGuestWrite(sequence, dst, uint64_t {dw_num} * 4u, dw_num <= 2u ? src : nullptr);
		}
	}
}

void CommandProcessor::ExecuteWriteData(uint64_t dst, const uint32_t* src, uint32_t dw_num, uint32_t write_control) {
	const uint32_t dst_sel = ((write_control >> 30u) & 0x1u) | ((write_control >> 7u) & 0x1eu);
	const bool     write_one_address = ((write_control >> 16u) & 0x1u) != 0;

	// A GDS destination is a 16-bit DWORD offset.
	if (dst_sel == 6) {
		for (uint32_t i = 0; i < dw_num; i++, dst += !write_one_address) {
			m_renderer.GetBufferCache().FillBuffer((dst & 0xffffu) * 4u, 4u, src[i], true);
		}
		return;
	}

	// Completion labels can be reused immediately; memcpy may write a destination twice.
	// Memory the GPU wrote: a CPU store would fault and wait for the GPU to download the region.
	// Write it on the GPU timeline in command order instead; a later CPU read downloads it.
	auto&      buffers = m_renderer.GetBufferCache();
	const auto span    = write_one_address ? uint64_t {4} : uint64_t {dw_num} * 4u;
	// [diag] A/B switch at run time: the file C:\Dev\kyty_writedata_cpu disables the GPU-side write.
	static std::atomic<int64_t> diag_checked {0};
	static std::atomic<bool>    diag_cpu_write {false};
	if (const auto now = Common::CoarseNowNs();
	    now - diag_checked.load(std::memory_order_relaxed) > 2'000'000'000ll) {
		diag_checked = now;
		diag_cpu_write = std::filesystem::exists("C:/Dev/kyty_writedata_cpu");
	}
	if (!diag_cpu_write && dw_num != 0 && (dst & 3u) == 0 && buffers.IsRegionGpuModified(dst, span)) {
		for (uint32_t i = 0; i < dw_num; i++) {
			buffers.FillBuffer(dst + (write_one_address ? 0u : uint64_t {i} * 4u), 4u, src[i], false);
		}
		return;
	}

	auto* output = reinterpret_cast<volatile uint32_t*>(dst);
	for (uint32_t i = 0; i < dw_num; i++) {
		*output = src[i];
		output += !write_one_address;
	}
}

void CommandProcessor::WriteReferenceClock(uint64_t dst_address, uint32_t num_bytes) {
	if (dst_address == 0 || (num_bytes != sizeof(uint32_t) && num_bytes != sizeof(uint64_t)) ||
	    (dst_address & (num_bytes - 1u)) != 0) {
		EXIT("invalid reference-clock copy, dst=0x%016" PRIx64 " size=%u\n", dst_address,
		     num_bytes);
	}
	const auto sequence = EmitCallback([dst_address, num_bytes] {
		const auto value = Sync::ReadReferenceClock();
		std::memcpy(reinterpret_cast<void*>(dst_address), &value, num_bytes);
		static std::atomic<uint32_t> clock_log_count {0};
		if (clock_log_count.fetch_add(1) < 64) {
			LOGF("\t copy_data reference clock: dst=0x%016" PRIx64 " value=0x%016" PRIx64
			     " size=%u\n",
			     dst_address, value, num_bytes);
		}
	});
	NoteGuestWrite(sequence, dst_address, num_bytes);
}

void CommandProcessor::GetLodStats(volatile uint32_t* dst, uint32_t size, bool reset) {
	const auto sequence = EmitCallback([this, dst, size, reset] {
		auto& counters = m_renderer.GetRenderExecutor().m_mip_stats;
		// Each of up to 256 2-dword slots after the 16-dword header holds the clamped sample count
		// (dword 0 bits 0-23), the slot id (bits 24-31), the unclamped sample count (dword 1 bits 0-23)
		// and the finest mip sampled (bits 24-27, 15 for none). A non-zero header dword 0 then marks
		// the report complete.
		if (dst != nullptr && size >= 64) {
			const auto slots = std::min((size - 64) / 8, 256u);
			for (uint32_t slot = 0; slot < slots; slot++) {
				const auto& counter = counters[slot];
				dst[16 + slot * 2]  = (slot << 24u) | uint32_t {counter.clamped};
				dst[16 + slot * 2 + 1] =
				    (uint32_t {counter.finest_level} << 24u) | uint32_t {counter.unclamped};
			}
			dst[0] = 1;
		}
		if (reset) {
			counters = {};
		}
	});
	if (dst != nullptr && size >= 64) NoteGuestWrite(sequence, reinterpret_cast<uint64_t>(dst), size);
}

void CommandProcessor::DmaData(uint8_t dst_sel, uint64_t dst_address_or_offset, uint8_t src_sel,
                               uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes) {
	DiagCheckSlotWrite(src_sel == 2 ? "dma_data(immediate)" : "dma_data", dst_address_or_offset, num_bytes,
	                   src_address_or_offset_or_immediate, m_interrupt_event_id);
	if (num_bytes == 0) {
		return;
	}
	auto decode_gds = [](uint8_t selector, bool& is_gds) {
		switch (selector) {
			case 0:
			case 3: is_gds = false; return true;
			case 1: is_gds = true; return true;
			default: return false;
		}
	};
	if (dst_sel == 2) {
		// kNowhere discards the GL2 prefetch destination without a guest-visible write.
		if (src_sel != 3) {
			EXIT("unsupported dmaData nowhere source selector 0x%02" PRIx8 "\n", src_sel);
		}
		return;
	}
	bool dst_gds = false;
	if (!decode_gds(dst_sel, dst_gds)) {
		EXIT("unsupported dmaData destination selector 0x%02" PRIx8 "\n", dst_sel);
	}
	bool src_gds = false;
	if (src_sel != 2) {
		if (!decode_gds(src_sel, src_gds)) {
			EXIT("unsupported dmaData source selector 0x%02" PRIx8 "\n", src_sel);
		}
		if (src_gds && dst_gds) {
			EXIT("unsupported dmaData GDS-to-GDS copy\n");
		}
	}
	const auto sequence = EmitCallback([=, this] {
		ExecuteDmaData(dst_gds, dst_address_or_offset, src_sel, src_gds, src_address_or_offset_or_immediate, num_bytes);
	});
	if (!dst_gds) {
		NoteGuestWrite(sequence, dst_address_or_offset, num_bytes);
	}
}

void CommandProcessor::ExecuteDmaData(bool dst_gds, uint64_t dst_address_or_offset, uint8_t src_sel, bool src_gds,
                                      uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes) {
	auto& buffer_cache = m_renderer.GetBufferCache();
	if (src_sel == 2) {
		buffer_cache.FillBuffer(
		    dst_address_or_offset, num_bytes,
		    static_cast<uint32_t>(src_address_or_offset_or_immediate & 0xffffffffu), dst_gds);
		return;
	}
	buffer_cache.CopyBuffer(dst_address_or_offset, src_address_or_offset_or_immediate, num_bytes,
	                        dst_gds, src_gds);
}

void GuestGpu::Enqueue(Submission submission) {
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	static uint64_t diag_ids   = 0;
	submission.diag_id         = ++diag_ids;
	submission.diag_enqueue_ns = TraceNs();
	m_queues[submission.queue_id].push_back(std::move(submission));
	m_submission_count++;
	if (m_split) {
		m_work_available.SignalAll();
	} else {
		m_work_available.Signal();
	}
}

void GuestGpu::WaitForIdle() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	Common::LockGuard lock(m_queue_mutex);
	while (m_processing[0] || m_processing[1] || !m_commands.empty() || m_submission_count != 0 ||
	       m_urgent_pending.load(std::memory_order_acquire) != 0) {
		m_idle.Wait(&m_queue_mutex);
	}
}

void GuestGpu::ThreadRun(void* data) {
	auto* gpu = static_cast<GuestGpu*>(data);
	EXIT_IF(gpu == nullptr);
	KYTY_PROFILER_THREAD("Thread_Gpu");
	if (gpu->m_pipelined) {
		// The execution thread is the GPU thread (ExecutionThread()); this one only parses.
		g_cp_gpu = gpu;
		if (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "GPU: command processor assigned to the core of logical processor {}.\n", processor));
		}
	} else {
		g_gpu_state = gpu;
		SetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);
		SetRendererPause(&GuestGpu::PauseRelease, &GuestGpu::PauseAcquire);
		DiagMarkGpuThread();
		if (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "GPU: command processor assigned to the core of logical processor {}.\n", processor));
		}
	}
	// [diag] Heartbeat: frames presented and what each guest queue holds, every 5 seconds.
	std::thread([gpu] {
		for (;;) {
			std::this_thread::sleep_for(std::chrono::seconds(5));
			std::string queues;
			bool        processing = false;
			size_t      commands   = 0;
			{
				Common::LockGuard lock(gpu->m_queue_mutex);
				if (gpu->m_stopping) return;
				processing = gpu->m_processing[0] || gpu->m_processing[1];
				commands   = gpu->m_commands.size();
				for (uint32_t id = 0; id < QueueCount; id++) {
					const auto& queue = gpu->m_queues[id];
					if (queue.empty()) continue;
					queues += fmt::format(" q{}={}{}{}", id, queue.size(),
					                      queue.front().blocked ? " blocked" : "",
					                      queue.front().type == SubmissionType::FlipPreparation ? " (flip next)" : "");
				}
			}
			const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
			    std::chrono::steady_clock::now().time_since_epoch()).count();
			const auto last   = g_diag_last_flip_ms.load();
			auto& master = gpu->m_renderer.GetCommandScheduler().GetMasterSemaphore();
			master.Refresh();
			std::fprintf(stderr, "[diag] gpu heartbeat: flips=%u last_flip=%.1f s ago busy=%d commands=%zu queues:%s; "
			             "host ticks: %llu submitted, %llu done\n",
			             g_diag_flips.load(), last == 0 ? -1.0 : (now_ms - last) / 1000.0, processing ? 1 : 0,
			             commands, queues.empty() ? " all empty" : queues.c_str(),
			             static_cast<unsigned long long>(master.CurrentTick() - 1u),
			             static_cast<unsigned long long>(master.KnownGpuTick()));
			{
				// [diag] The game has stopped submitting (same tick, all done, nothing queued, three beats): the last
				// label events, once per such stall.
				static uint64_t idle_tick = 0;
				static uint32_t idle_beats = 0;
				const auto      tick       = master.CurrentTick();
				const bool      idle       = !processing && commands == 0 && queues.empty() && master.KnownGpuTick() + 1u >= tick;
				idle_beats                 = idle && tick == idle_tick ? idle_beats + 1u : 0u;
				idle_tick                  = tick;
				if (idle_beats == 3u && tick > 10000u) DiagLabelEventsDump();
			}
			if (const auto kept = g_diag_urgent_kept_order.load(); kept != 0u)
				std::fprintf(stderr, "[diag] commands so far: %llu ran inside a waiting command of their batch, before later arrivals\n",
				             static_cast<unsigned long long>(kept));
			if (const auto overtaken = g_diag_labels_overtaken.load(); overtaken != 0u)
				std::fprintf(stderr, "[diag] labels so far: %llu written at once while an earlier label to the address was queued; "
				             "%llu queued labels did not land on top of them\n", static_cast<unsigned long long>(overtaken),
				             static_cast<unsigned long long>(g_diag_labels_skipped.load()));
			{
				// [diag] Thread split: nothing was given a tick since the last beat although there is work:
				// what each guest queue thread waits for, and the state it waits on.
				static uint64_t last_tick = 0;
				static uint32_t same      = 0;
				const auto      tick      = master.CurrentTick();
				same                      = tick == last_tick && (processing || commands != 0 || !queues.empty()) ? same + 1u : 0u;
				last_tick                 = tick;
				if (gpu->m_split && same >= 2u && same <= 4u) {
					static const char* names[] = {"running", "waiting for the renderer", "handed over, waiting for the GPU",
					                              "handed over, waiting for operations", "handed over, publishing",
					                              "holding the renderer, waiting for the other thread's download window",
					                              "holding the renderer, waiting for operations"};
					std::fprintf(stderr, "[stall] no tick for %u s. graphics thread: %s; compute thread: %s; turn lock: ticket %llu "
					             "served, %llu given\n",
					             same * 5u, names[std::min(SplitMarked(0), 6u)], names[std::min(SplitMarked(1), 6u)],
					             static_cast<unsigned long long>(gpu->m_turn.DiagServing()),
					             static_cast<unsigned long long>(gpu->m_turn.DiagNext()));
					gpu->m_renderer.GetCommandScheduler().DiagStallState();
					DiagDownloadWindowsReport();
				}
			}
			std::fflush(stderr);
		}
	}).detach();

	if (gpu->m_pipelined) {
		gpu->PipelineLoop();
		return;
	}
	ThreadLoop(gpu, 0);
}

void GuestGpu::ComputeThreadRun(void* data) {
	auto* gpu = static_cast<GuestGpu*>(data);
	EXIT_IF(gpu == nullptr);
	KYTY_PROFILER_THREAD("Thread_GpuCompute");
	g_gpu_state       = gpu;
	g_gpu_thread_role = 1;
	g_gpu_recorder    = gpu->m_renderer.GetCommandScheduler().Streams() ? 1u : 0u;
	DiagMarkGpuThread();
	ThreadLoop(gpu, 1);
}

void GuestGpu::ThreadLoop(GuestGpu* gpu, uint32_t role) {
	// The guest queues of this thread: all of them without the split.
	const bool     split          = gpu->m_split;
	const uint32_t first          = split && role == 1u ? 1u : 0u;
	const uint32_t last           = split && role == 0u ? 1u : QueueCount;
	const bool     takes_commands = role == 0u;
	const auto     has_commands   = [&] { return takes_commands && !gpu->m_commands.empty(); };
	const auto     has_submissions = [&] {
        if (!split) return gpu->m_submission_count != 0;
        for (uint32_t id = first; id < last; id++) {
            if (!gpu->m_queues[id].empty()) return true;
        }
        return false;
	};
	const auto all_idle = [&] { return gpu->m_commands.empty() && gpu->m_submission_count == 0; };
	for (;;) {
		Submission                   submission;
		Common::UniqueFunction<void> command;
		bool                         should_stop  = false;
		bool                         run_commands = false;
		uint64_t                     wake_wait    = 0;
		{
			Common::LockGuard lock(gpu->m_queue_mutex);
			while (!has_commands() && !has_submissions() && !gpu->m_stopping) {
				gpu->m_processing[role] = false;
				gpu->m_idle.SignalAll();
				gpu->m_work_available.Wait(&gpu->m_queue_mutex);
			}
			if (gpu->m_stopping && !has_commands() && !has_submissions()) {
				gpu->m_processing[role] = false;
				gpu->m_idle.SignalAll();
				should_stop = true;
			} else if (split && has_commands()) {
				// Commands run in the order they were sent. The compute thread runs them too (between its
				// packets), so this thread takes its turn first and only then takes them from the queue.
				run_commands            = true;
				gpu->m_processing[role] = true;
			} else if (has_commands()) {
				command = std::move(gpu->m_commands.front());
				gpu->m_commands.pop_front();
				EXIT_IF(gpu->m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
				gpu->m_processing[role] = true;
			} else {
				int            selected_queue = -1;
				const uint32_t own            = last - first;
				for (uint32_t offset = 0; offset < own; offset++) {
					const auto id = first + (gpu->m_next_queue[role] + offset) % own;
					if (!gpu->m_queues[id].empty() && gpu->SubmissionReady(gpu->m_queues[id].front())) {
						selected_queue = static_cast<int>(id);
						break;
					}
				}
				if (selected_queue < 0) {
					// A queue that yielded and nothing else to run: wait for its tick (below, unlocked).
					for (uint32_t id = first; id < last; id++) {
						const auto& queue = gpu->m_queues[id];
						if (!queue.empty() && !queue.front().blocked && queue.front().wake_tick != 0 &&
						    (wake_wait == 0 || queue.front().wake_tick < wake_wait))
							wake_wait = queue.front().wake_tick;
					}
				}
				if (selected_queue < 0 && wake_wait != 0) {
					gpu->m_processing[role] = true;
				} else if (selected_queue < 0) {
					gpu->m_processing[role] = false;
					if (split) gpu->m_idle.SignalAll();
					gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 100);
					for (uint32_t id = first; id < last; id++) {
						auto& queue = gpu->m_queues[id];
						if (!queue.empty()) {
							queue.front().blocked = false;
						}
					}
					continue;
				}
				if (selected_queue >= 0) {
					auto& queue = gpu->m_queues[static_cast<uint32_t>(selected_queue)];
					submission  = std::move(queue.front());
					queue.pop_front();
					gpu->m_submission_count--;
					gpu->m_next_queue[role] = (static_cast<uint32_t>(selected_queue) - first + 1) % own;
					gpu->m_processing[role] = true;
				}
			}
		}
		if (wake_wait != 0) {
			const TurnScope turn(gpu, role);
			const auto      start = std::chrono::steady_clock::now();
			gpu->m_renderer.GetCommandScheduler().Wait(wake_wait);
			g_diag_yield_waits.fetch_add(1);
			g_diag_yield_wait_ns.fetch_add(static_cast<uint64_t>(
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
			continue;
		}
		if (should_stop) {
			if (role == 0u) {
				const TurnScope turn(gpu, role);
				gpu->m_gfx_cp->BufferWait();
			}
			g_gpu_state = nullptr;
			return;
		}

		if (run_commands) {
			{
				const TurnScope turn(gpu, role);
				Common::DebugCounters::ScopedTimer busy(Common::DebugCounters::Counter::GpuThreadBusyNs);
				const auto diag_start = std::chrono::steady_clock::now();
				gpu->ProcessCommands();
				DiagAddGpuThreadWork(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				    std::chrono::steady_clock::now() - diag_start).count()));
			}
			Common::LockGuard lock(gpu->m_queue_mutex);
			gpu->m_processing[role] = false;
			if (all_idle()) {
				gpu->m_idle.SignalAll();
			}
			continue;
		}

		if (command) {
			{
				const TurnScope turn(gpu, role);
				Common::DebugCounters::ScopedTimer busy(
				    Common::DebugCounters::Counter::GpuThreadBusyNs);
				const auto diag_start = std::chrono::steady_clock::now();
				const auto trace_start = TraceNs();
				g_trace_wait_ns        = 0;
				command();
				if (TraceOn()) TraceLine(fmt::format("K {} {} {}", trace_start, TraceNs(), g_trace_wait_ns));
				DiagAddGpuThreadWork(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				    std::chrono::steady_clock::now() - diag_start).count()));
			}

			Common::LockGuard lock(gpu->m_queue_mutex);
			gpu->m_processing[role] = false;
			if (all_idle()) {
				gpu->m_idle.SignalAll();
			}
			continue;
		}

		const bool complete = [&] {
			const TurnScope turn(gpu, role);
			Common::DebugCounters::ScopedTimer busy(
			    Common::DebugCounters::Counter::GpuThreadBusyNs);
			const auto diag_start = std::chrono::steady_clock::now();
			const auto trace_start = TraceNs();
			g_trace_wait_ns        = 0;
			g_trace_block_kind     = 0;
			g_trace_block_addr     = 0;
			const bool done        = submission.queue_id == 0 ? ProcessGraphicsQueue(gpu, submission)
			                                                  : ProcessComputeQueue(gpu, submission);
			if (TraceOn())
				TraceLine(fmt::format("S {} {} {} {} {} {} {} {} {} {:x}", submission.diag_id, submission.queue_id,
				                      static_cast<int>(submission.type), submission.diag_enqueue_ns, trace_start, TraceNs(),
				                      g_trace_wait_ns, done ? 'C' : 'B', done ? 0u : std::max(g_trace_block_kind, 1u) + (g_trace_block_kind == 0u ? 4u : 0u),
				                      g_trace_block_addr));
			DiagAddGpuThreadWork(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			    std::chrono::steady_clock::now() - diag_start).count()));
			return done;
		}();

		Common::LockGuard lock(gpu->m_queue_mutex);
		if (!complete) {
			// Suspended for a queue yield: runnable again when its tick is done. Otherwise a guest wait.
			submission.wake_tick = submission.execution.TakeWakeTick();
			submission.blocked   = submission.wake_tick == 0;
			gpu->m_queues[submission.queue_id].push_front(std::move(submission));
			gpu->m_submission_count++;
		} else {
			for (auto& queue: gpu->m_queues) {
				if (!queue.empty()) {
					queue.front().blocked = false;
				}
			}
			// The other thread's queue may have waited for what this submission did.
			if (split) gpu->m_work_available.SignalAll();
		}
		gpu->m_processing[role] = false;
		if (all_idle()) {
			gpu->m_idle.SignalAll();
		}
	}
}

// [diag] The guest queue whose submission the GPU thread is processing, and submissions per queue.
// Per thread: with the thread split each thread works on its own queues.
static thread_local int g_diag_current_queue = -1;
int DiagCurrentGuestQueue() {
	return g_diag_current_queue;
}
static void DiagSetCurrentGuestQueue(int queue) {
	g_diag_current_queue = queue;
}

// [diag] The GPU thread's waits for the GPU by the guest queue being processed, and how much of that
// time another guest queue had a submission ready to run (what a queue that yields while it waits
// could give the other one). Called by MasterSemaphore::Wait around its wait.
bool DiagGuestQueueOtherReady() {
	using QueueCountType = decltype(GuestGpu::QueueCount);
	const QueueCountType QueueCount = GuestGpu::QueueCount;
	if (g_gpu_state == nullptr || !GuestGpu::IsGpuThread()) return false;
	const auto current = g_diag_current_queue;
	Common::LockGuard lock(g_gpu_state->m_queue_mutex);
	for (uint32_t id = 0; id < QueueCount; id++) {
		if (static_cast<int>(id) != current && !g_gpu_state->m_queues[id].empty() &&
		    g_gpu_state->SubmissionReady(g_gpu_state->m_queues[id].front())) return true;
	}
	return false;
}

// A submission can run when no guest wait blocks it and, after a queue yield, its host tick is done.
bool GuestGpu::SubmissionReady(Submission& submission) {
	if (submission.blocked) return false;
	if (submission.wake_tick != 0) {
		if (!m_renderer.GetCommandScheduler().IsFree(submission.wake_tick)) return false;
		submission.wake_tick = 0;
	}
	return true;
}

// Queue yield (SrtWalker.h). OPT-IN: only with the file C:/Dev/kyty_queueyield_on, and only while
// another guest queue has a submission ready to work on. It renders correctly but gains nothing in
// Wolverine (2026-12-20, two variants, same-session A/B): when the compute queue waits for the GPU,
// the graphics queue soon blocks on a guest wait for that same compute work, so the time saved as
// "waiting" comes back as an idle GPU thread; and whatever the other queue records meanwhile goes
// onto the one host queue ahead of the yielded queue's next dispatch. Kept as the base for running
// guest queues on host queues of their own.
static bool QueueYieldPossible() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_queueyield_on");
	}
	return on && DiagGuestQueueOtherReady();
}
void DiagNoteGuestQueueWait(uint64_t ns, bool other_ready) {
	if (!GuestGpu::IsGpuThread()) return;
	struct Stat {
		uint64_t waits = 0, ns = 0, ready_waits = 0, ready_ns = 0, long_ready_ns = 0;
	};
	static std::array<Stat, 3> stats {}; // graphics, compute, outside a submission
	static auto                last = std::chrono::steady_clock::now();
	const auto queue = g_diag_current_queue;
	auto&      stat  = stats[queue == 0 ? 0u : queue > 0 ? 1u : 2u];
	stat.waits++;
	stat.ns += ns;
	g_trace_wait_ns += ns;
	if (other_ready) {
		stat.ready_waits++;
		stat.ready_ns += ns;
		if (ns > 200'000u) stat.long_ready_ns += ns;
	}
	if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
		const char* names[] = {"graphics", "compute", "no submission"};
		std::string text;
		for (size_t i = 0; i < stats.size(); ++i)
			text += fmt::format(" [{}: {} waits {:.1f} ms; other queue ready in {} of them, {:.1f} ms ({:.1f} ms in waits over 0.2 ms)]",
			                    names[i], stats[i].waits, static_cast<double>(stats[i].ns) / 1e6, stats[i].ready_waits,
			                    static_cast<double>(stats[i].ready_ns) / 1e6, static_cast<double>(stats[i].long_ready_ns) / 1e6);
		std::fprintf(stderr, "[diag] gpu waits by guest queue 2s:%s\n", text.c_str());
		stats = {};
		last  = now;
	}
}

uint64_t DiagThreadCycles(); // [diag] bufferCache.cpp: cycles the calling thread has run
uint64_t DiagCycleCounter(); // [diag] bufferCache.cpp: the cycle counter now

namespace {
// [diag] The GPU thread's time by guest queue: wall time inside Process() and the CPU time the thread
// actually ran in it (thread cycle counter, so waits and preemption do not count). The rest of the
// interval is the thread outside Process(): commands sent to it, deferred operations, idle.
struct DiagQueueCpu {
	struct Entry {
		uint64_t wall_ns = 0, cycles = 0, calls = 0;
	};
	std::array<Entry, 3>                  queues {}; // graphics, compute, other
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
	uint64_t                              last_tsc = 0, last_thread_cycles = 0;
};
DiagQueueCpu g_diag_queue_cpu;

struct DiagQueueCpuScope {
	explicit DiagQueueCpuScope(uint32_t queue)
	    : m_queue(queue == 0u ? 0u : 1u), m_begin(std::chrono::steady_clock::now()), m_cycles(DiagThreadCycles()) {}
	~DiagQueueCpuScope() {
		auto&      d   = g_diag_queue_cpu;
		const auto now = std::chrono::steady_clock::now();
		auto&      e   = d.queues[m_queue];
		e.wall_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - m_begin).count());
		const auto thread_cycles = DiagThreadCycles();
		e.cycles += thread_cycles - m_cycles;
		e.calls++;
		if (now - d.last < std::chrono::seconds(2)) return;
		const auto tsc     = DiagCycleCounter();
		const auto wall_ns = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - d.last).count());
		if (d.last_tsc != 0u && tsc > d.last_tsc) {
			const double cycles_per_ms = static_cast<double>(tsc - d.last_tsc) / (wall_ns / 1e6);
			const double seconds       = wall_ns / 1e9;
			const double thread_ms     = static_cast<double>(thread_cycles - d.last_thread_cycles) / cycles_per_ms;
			const double in_process_ms = static_cast<double>(d.queues[0].cycles + d.queues[1].cycles) / cycles_per_ms;
			std::fprintf(stderr,
			             "[diag] gpu thread by guest queue 2s (ms/s): graphics %.0f on the CPU of %.0f in its submissions (%llu); "
			             "compute %.0f on the CPU of %.0f (%llu); outside submissions %.0f on the CPU; thread total %.0f on the CPU\n",
			             static_cast<double>(d.queues[0].cycles) / cycles_per_ms / seconds,
			             static_cast<double>(d.queues[0].wall_ns) / 1e6 / seconds, static_cast<unsigned long long>(d.queues[0].calls),
			             static_cast<double>(d.queues[1].cycles) / cycles_per_ms / seconds,
			             static_cast<double>(d.queues[1].wall_ns) / 1e6 / seconds, static_cast<unsigned long long>(d.queues[1].calls),
			             (thread_ms - in_process_ms) / seconds, thread_ms / seconds);
		}
		d.queues             = {};
		d.last               = now;
		d.last_tsc           = tsc;
		d.last_thread_cycles = thread_cycles;
	}
	uint32_t                              m_queue;
	std::chrono::steady_clock::time_point m_begin;
	uint64_t                              m_cycles;
};
} // namespace

// [diag] Not inlined and not tail calls: each stays on the stack as its queue's frame.
__declspec(noinline) bool GuestGpu::ProcessGraphicsQueue(GuestGpu* gpu, Submission& submission) {
	volatile bool done = gpu->Process(submission);
	return done;
}
__declspec(noinline) bool GuestGpu::ProcessComputeQueue(GuestGpu* gpu, Submission& submission) {
	volatile bool done = gpu->Process(submission);
	return done;
}

bool GuestGpu::Process(Submission& submission) {
	auto& cp = GetProcessor(submission.queue_id);
	g_diag_current_queue = static_cast<int>(submission.queue_id);
	const DiagQueueCpuScope diag_queue_cpu(submission.queue_id);
	{
		static std::array<uint64_t, 8> counts {};
		static auto                    last = std::chrono::steady_clock::now();
		counts[std::min<uint32_t>(submission.queue_id, 7u)]++;
		if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] guest submissions 2s: graphics %llu, compute queues %llu %llu %llu %llu\n",
			             (unsigned long long)counts[0], (unsigned long long)counts[1], (unsigned long long)counts[2],
			             (unsigned long long)counts[3], (unsigned long long)counts[4]);
			std::fprintf(stderr, "[diag] queue yields 2s: %llu dispatch packets suspended; %llu times nothing else could run and "
			             "the GPU thread waited for the tick (%.1f ms)\n",
			             (unsigned long long)g_diag_yield_suspends.exchange(0), (unsigned long long)g_diag_yield_waits.exchange(0),
			             static_cast<double>(g_diag_yield_wait_ns.exchange(0)) / 1e6);
			counts = {};
			last   = now;
		}
	}

	cp.BufferInit();
	bool complete = true;

	switch (submission.type) {
		case SubmissionType::Commands:
			complete =
			    cp.Process(submission.execution, submission.commands) == Pm4ProcessResult::Complete;
			if (submission.execution.MadeProgress()) {
				cp.BufferFlush();
			}
			break;
		case SubmissionType::FlipPreparation:
			g_diag_flips.fetch_add(1);
			g_diag_last_flip_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
			    std::chrono::steady_clock::now().time_since_epoch()).count());
			cp.PrepareCpuFlip(submission.flip_request_id);
			break;
		case SubmissionType::SuspendPoint:
			// Age caches at the frame boundary, not once per command list.
			cp.RunGarbageCollector();
			cp.BufferFlush();
			cp.Reset();
			// Like completion labels, the point has executed once the CP has submitted every
			// packet before it, without waiting for the host GPU.
			cp.EmitHostCommand([this] { m_suspend_point_ready.release(); });
			break;
	}

	return complete;
}

// The register state a draw look-ahead scan changes and restores.
struct CommandProcessor::ScanState {
	HW::Context    ctx;
	HW::UserConfig ucfg;
	HW::Shader     sh_ctx;
	uint32_t       index_type_and_size              = 0;
	uint32_t       index_buffer_size                = 0;
	uint64_t       index_base_addr                  = 0;
	uint64_t       draw_indirect_args_base_addr     = 0;
	uint64_t       dispatch_indirect_args_base_addr = 0;
	GpuNumInstances num_instances;
};

CommandProcessor::CommandProcessor(RenderContext& renderer, int interrupt_event_id)
    : m_renderer(renderer), m_interrupt_event_id(interrupt_event_id) {}
CommandProcessor::~CommandProcessor() = default;

namespace {
bool ScanDrawOp(uint32_t opcode) {
	switch (opcode) {
		case Pm4::IT_DRAW_INDIRECT:
		case Pm4::IT_DRAW_INDEX_INDIRECT:
		case Pm4::IT_DRAW_INDIRECT_MULTI:
		case Pm4::IT_DRAW_INDEX_INDIRECT_MULTI:
		case Pm4::IT_DRAW_INDEX_2:
		case Pm4::IT_DRAW_INDEX_OFFSET_2:
		case Pm4::IT_DRAW_INDEX_MULTI_INST:
		case Pm4::IT_DRAW_INDEX_AUTO: return true;
		default: return false;
	}
}

// Packets that only change the processor's registers (the scan runs them, then restores the state).
bool ScanRegisterOp(uint32_t opcode, const uint32_t* packet) {
	switch (opcode) {
		case Pm4::IT_SET_CONTEXT_REG:
		case Pm4::IT_SET_SH_REG:
		case Pm4::IT_SET_CONTEXT_REG_INDIRECT:
		case Pm4::IT_SET_SH_REG_INDIRECT:
		case Pm4::IT_SET_UCONFIG_REG_INDIRECT:
		case Pm4::IT_INDEX_BASE:
		case Pm4::IT_INDEX_BUFFER_SIZE:
		case Pm4::IT_INDEX_TYPE:
		case Pm4::IT_NUM_INSTANCES:
		case Pm4::IT_SET_BASE: return true;
		// Tagged driver operations (flips, queue resets) arrive as writes of this register.
		case Pm4::IT_SET_UCONFIG_REG:
		case Pm4::IT_SET_UCONFIG_REG_INDEX: return packet[1] != Pm4::SQ_THREAD_TRACE_USERDATA_2;
		default: return false;
	}
}
} // namespace

void CommandProcessor::ScanDrawWindow(std::span<const uint32_t> commands, uint32_t offset_dw) {
	constexpr uint32_t MaxDraws = 160, MaxPackets = 8192;
	auto&              cache    = m_renderer.GetPipelineCache();
	cache.BeginDrawScan();
	if (!m_scan_state) {
		m_scan_state = std::make_unique<ScanState>(ScanState {m_ctx, m_ucfg, m_sh_ctx});
	} else {
		m_scan_state->ctx    = m_ctx;
		m_scan_state->ucfg   = m_ucfg;
		m_scan_state->sh_ctx = m_sh_ctx;
	}
	auto& saved                            = *m_scan_state;
	saved.index_type_and_size              = m_index_type_and_size;
	saved.index_buffer_size                = m_index_buffer_size;
	saved.index_base_addr                  = m_index_base_addr;
	saved.draw_indirect_args_base_addr     = m_draw_indirect_args_base_addr;
	saved.dispatch_indirect_args_base_addr = m_dispatch_indirect_args_base_addr;
	saved.num_instances                    = m_num_instances;

	m_scan              = true;
	const auto total_dw = static_cast<uint32_t>(commands.size());
	uint32_t   offset   = offset_dw;
	uint32_t   draws    = 0;
	uint32_t   diag_end = 0x100u; // [diag] what ended the window: an opcode, 0x100 a limit or the buffer's end
	for (uint32_t packets = 0; offset < total_dw && draws < MaxDraws && packets < MaxPackets && !cache.DrawScanFull();
	     ++packets) {
		const auto* const packet    = commands.data() + offset;
		const auto        header    = packet[0];
		const auto        remaining = total_dw - offset;
		if (header == 0x80000000u || Pm4::PacketSizeDw(header) == 1u) {
			offset++;
			continue;
		}
		if (remaining < 2u) break;
		const auto length = KYTY_PM4_LEN(header);
		if (length > remaining) break;
		const auto opcode = (header >> 8u) & 0xffu;
		if ((header & 1u) != 0 && ShouldSkipPredicatedPackets()) {
			offset += length;
			continue;
		}
		if (opcode == Pm4::IT_NOP || opcode == Pm4::IT_PRIME_UTCL2) {
			// Padding and markers; other custom packets act on more than registers.
			const auto r = KYTY_PM4_R(header);
			if (opcode == Pm4::IT_NOP && r != Pm4::R_ZERO && r != Pm4::R_PUSH_MARKER && r != Pm4::R_POP_MARKER) {
				diag_end = 0x200u + r;
				break;
			}
			offset += length;
			continue;
		}
		const bool draw = ScanDrawOp(opcode);
		if (!draw && !ScanRegisterOp(opcode, packet)) {
			diag_end = opcode;
			break;
		}
		const auto handler = g_cp_op_func[opcode];
		if (handler == nullptr) break;
		const auto packet_dw = handler(*this, header & ~1u, packet + 1, remaining, total_dw) + 1u;
		if (packet_dw > remaining) break;
		offset += packet_dw;
		draws += draw ? 1u : 0u;
	}
	m_scan = false;

	m_ctx                              = saved.ctx;
	m_ucfg                             = saved.ucfg;
	m_sh_ctx                           = saved.sh_ctx;
	m_index_type_and_size              = saved.index_type_and_size;
	m_index_buffer_size                = saved.index_buffer_size;
	m_index_base_addr                  = saved.index_base_addr;
	m_draw_indirect_args_base_addr     = saved.draw_indirect_args_base_addr;
	m_dispatch_indirect_args_base_addr = saved.dispatch_indirect_args_base_addr;
	m_num_instances                    = saved.num_instances;
	m_ctx_dirty = m_ucfg_dirty = m_sh_ctx_dirty = true;
	m_scan_begin                       = commands.data() + offset_dw;
	m_scan_end                         = commands.data() + offset;
	cache.EndDrawScan();
	{
		// [diag] Window sizes and what ends them, per 2 s.
		static std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>> ends; // reason -> windows, draws
		static uint64_t windows = 0, total_draws = 0, single = 0;
		static auto     last = std::chrono::steady_clock::now();
		auto& e = ends[diag_end];
		e.first++;
		e.second += draws;
		windows++;
		total_draws += draws;
		single += draws <= 1u ? 1u : 0u;
		if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
			std::string text;
			for (const auto& [reason, counts]: ends)
				text += fmt::format(" [{}0x{:02x}: {} windows, {} draws]", reason >= 0x200u ? "nop r=" : reason == 0x100u ? "limit " : "op ",
				                    reason & 0xffu, counts.first, counts.second);
			std::fprintf(stderr, "[diag] draw scan windows 2s: %llu windows, %llu draws, %llu with one draw; ended by:%s\n",
			             (unsigned long long)windows, (unsigned long long)total_draws, (unsigned long long)single, text.c_str());
			ends.clear();
			windows = total_draws = single = 0;
			last = now;
		}
	}
}

Pm4ProcessResult CommandProcessor::Process(Pm4Execution&             execution,
                                           std::span<const uint32_t> commands) {
	KYTY_PROFILER_BLOCK("CommandProcessor::Process");
	EXIT_IF(g_current_execution != nullptr);
	EXIT_IF(commands.size() > UINT32_MAX);
	if (execution.m_buffer_stack.empty() && !commands.empty()) {
		execution.m_buffer_stack.push_back({commands});
	}
	execution.m_suspended     = false;
	execution.m_made_progress = false;

	struct ExecutionScope {
		explicit ExecutionScope(Pm4Execution& execution) { g_current_execution = &execution; }
		~ExecutionScope() { g_current_execution = nullptr; }
	} execution_scope(execution);

	ProcessPm4(execution);
	return execution.m_buffer_stack.empty() ? Pm4ProcessResult::Complete
	                                        : Pm4ProcessResult::Blocked;
}

void CommandProcessor::ProcessIndirectBuffer(std::span<const uint32_t> commands, bool chain) {
	EXIT_IF(g_current_execution == nullptr);
	EXIT_IF(!g_current_execution->m_next_buffer.empty());
	g_current_execution->m_next_buffer = commands;
	g_current_execution->m_chain       = chain;
}

void CommandProcessor::SuspendPm4() {
	EXIT_IF(g_current_execution == nullptr);
	g_current_execution->m_suspended = true;
}

void CommandProcessor::ProcessPm4(Pm4Execution& execution) {
	const bool debug_dump = graphics_debug_dump_enabled();
	while (!execution.m_buffer_stack.empty()) {
		if (g_gpu_state != nullptr) {
			// Thread split: between two packets nothing of this queue is half recorded.
			g_gpu_state->YieldTurn();
			ServeFastRequests();
			g_gpu_state->ProcessCommands();
		}
		auto& cursor = execution.m_buffer_stack.back();
		if (cursor.offset_dw == cursor.commands.size()) {
			execution.m_buffer_stack.pop_back();
			continue;
		}

		const auto* const packet        = cursor.commands.data() + cursor.offset_dw;
		const auto        total_dw      = static_cast<uint32_t>(cursor.commands.size());
		const auto        remaining_dw  = total_dw - cursor.offset_dw;
		const auto        packet_header = packet[0];
		const auto        opcode        = (packet_header >> 8u) & 0xffu;

		if (packet_header == 0x80000000u || Pm4::PacketSizeDw(packet_header) == 1u) {
			cursor.offset_dw++;
			execution.m_made_progress = true;
			continue;
		}

		EXIT_NOT_IMPLEMENTED(remaining_dw < 2);

		if (debug_dump) {
			LOGF("CP packet: offset=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " op=0x%02" PRIx32
			     " len=%" PRIu32 "\n",
			     cursor.offset_dw, packet_header, opcode, KYTY_PM4_LEN(packet_header));
		}

		if ((packet_header & 1u) != 0 && ShouldSkipPredicatedPackets()) {
			auto packet_dw = KYTY_PM4_LEN(packet_header);
			EXIT_NOT_IMPLEMENTED(packet_dw > remaining_dw);
			cursor.offset_dw += packet_dw;
			execution.m_made_progress = true;
			continue;
		}

		auto handler = g_cp_op_func[opcode];

		// Draw look-ahead: outside the packets the last scan covered, the next draw starts a new one.
		if (m_scan_end != nullptr && !(packet >= m_scan_begin && packet < m_scan_end)) {
			m_scan_begin = m_scan_end = nullptr;
		}
		if (m_scan_end == nullptr && m_pipeline == nullptr && ScanDrawOp(opcode) && !debug_dump &&
		    PipelineCache::DrawPrewalkEnabled()) {
			ScanDrawWindow(cursor.commands, cursor.offset_dw);
		}

		if (handler == nullptr) {
			const auto offset = cursor.offset_dw;
			LOGF("unknown PM4 packet: data=0x%016" PRIx64 ", num_dw=%" PRIu32
			     ", offset=0x%05" PRIx32 ", current=0x%016" PRIx64 "\n",
			     reinterpret_cast<uint64_t>(packet - offset), total_dw, offset,
			     reinterpret_cast<uint64_t>(packet));
			const auto  dump_begin = (offset > 8 ? offset - 8 : 0);
			const auto  dump_end   = std::min<uint32_t>(total_dw, offset + 16);
			auto* const base       = packet - offset;
			for (uint32_t i = dump_begin; i < dump_end; i++) {
				LOGF("\t%05" PRIx32 "%s %08" PRIx32 "\n", i, (i == offset ? ":" : " "), base[i]);
			}
			EXIT("unknown op\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32 "\n", offset, packet_header);
		}

		if (!g_cp_op_keeps_draw_window[opcode]) {
			if (m_pipeline != nullptr) {
				m_end_draw_window = true; // (the next operation ends it when it executes)
			} else {
				m_renderer.GetBufferCache().EndDrawWindow();
			}
		}
		g_diag_cb_opcode = opcode;
		g_diag_cb_op     = "";
		if (m_pipeline == nullptr) CommandBufferNotePacket(opcode);
		if (Common::DiagTimingOn()) {
			// [diag] What the guest issues between two compute dispatches: the packets (and event types)
			// since the last dispatch, by how often each combination occurs, per 2 s.
			static std::array<uint8_t, 256>                  seen {};
			static uint64_t                                  events = 0;
			static std::unordered_map<std::string, uint64_t> combos;
			static auto                                      last = std::chrono::steady_clock::now();
			if (opcode == Pm4::IT_DISPATCH_DIRECT || opcode == Pm4::IT_DISPATCH_INDIRECT) {
				std::string key = opcode == Pm4::IT_DISPATCH_DIRECT ? "direct after" : "indirect after";
				for (uint32_t op = 0; op < 256u; ++op)
					if (seen[op] != 0u) key += fmt::format(" {:02x}", op);
				if (events != 0u) {
					key += " events";
					for (uint32_t e = 0; e < 64u; ++e)
						if ((events >> e) & 1u) key += fmt::format(" {}", e);
				}
				combos[key]++;
				seen.fill(0u);
				events = 0;
				if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
					std::vector<std::pair<uint64_t, std::string>> top;
					for (const auto& [text, count]: combos) top.emplace_back(count, text);
					std::ranges::sort(top, std::greater<>());
					std::string text;
					for (size_t i = 0; i < top.size() && i < 8u; ++i) text += fmt::format(" [{}x {}]", top[i].first, top[i].second);
					std::fprintf(stderr, "[diag] between compute dispatches 2s (packet opcodes in hex):%s\n", text.c_str());
					combos.clear();
					last = now;
				}
			} else {
				seen[opcode] = 1u;
				if (opcode == Pm4::IT_EVENT_WRITE) events |= uint64_t {1} << (packet[1] & 0x3fu);
			}
		}
		const auto packet_dw =
		    handler(*this, packet_header & ~1u, packet + 1, remaining_dw, total_dw) + 1;
		EXIT_IF(packet_dw > remaining_dw);
		if (execution.m_suspended) {
			return;
		}
		cursor.offset_dw += packet_dw;
		execution.m_made_progress = true;
		if (!execution.m_next_buffer.empty()) {
			// Chains and taken branches reuse the fetcher; only calls retain a return cursor.
			if (execution.m_chain) {
				cursor = {execution.m_next_buffer};
			} else {
				execution.m_buffer_stack.push_back({execution.m_next_buffer});
			}
			execution.m_next_buffer = {};
		}
	}
}

void CommandProcessor::SetIndexType(uint32_t index_type_and_size) {
	m_index_type_and_size = index_type_and_size & 0x3u;
}

void CommandProcessor::SetIndexBaseAddress(uint64_t index_base_addr) {
	m_index_base_addr = index_base_addr;
}

void CommandProcessor::SetIndexBufferSize(uint32_t index_buffer_size) {
	m_index_buffer_size = index_buffer_size;
}

void CommandProcessor::SetDrawIndirectArgsBaseAddress(uint64_t draw_indirect_args_base_addr) {
	m_draw_indirect_args_base_addr = draw_indirect_args_base_addr;
}

void CommandProcessor::SetDispatchIndirectArgsBaseAddress(
    uint64_t dispatch_indirect_args_base_addr) {
	m_dispatch_indirect_args_base_addr = dispatch_indirect_args_base_addr;
}

void CommandProcessor::SetNumInstances(uint32_t num_instances) {
	if (num_instances == 0) {
		num_instances = 1;
	}

	m_num_instances.value = num_instances;
	m_num_instances.sequence++;
}

// Execution side. An indirect draw executed after the last NUM_INSTANCES packet at the operation's place in the
// stream left its last record's instance count, read here when a later draw inherits it.
uint32_t CommandProcessor::ResolveNumInstances(const GpuOperation& operation) {
	if (m_exec_instances_valid && m_exec_instances_sequence == operation.num_instances.sequence) {
		if (m_exec_instances_addr != 0) {
			m_exec_instances      = *reinterpret_cast<const uint32_t*>(m_exec_instances_addr);
			m_exec_instances_addr = 0;
		}
		return m_exec_instances;
	}
	return operation.num_instances.value;
}

void CommandProcessor::SetPredication(uint32_t condition, uint32_t op, uint32_t wait_op,
                                      const volatile void* address) {
	uint64_t value = 0;

	switch (op) {
		case 0x00:
			m_predicate_skip = false;
			return;
		case 0x01: {
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			RunOnExecution([this] { m_renderer.GetOcclusionQueries().Publish(); });
			// One begin/end pair per DB; bit 63 marks each counter ready.
			constexpr uint64_t ready_bit = 1ull << 63u;
			const auto* results = reinterpret_cast<const volatile uint64_t*>(address);
			for (uint32_t db = 0; db < 16u; db++) {
				const auto begin = results[db * 2u];
				const auto end   = results[db * 2u + 1u];
				if ((begin & end & ready_bit) == 0) {
					if (wait_op == 0) {
						g_trace_block_kind = 3;
						g_trace_block_addr = reinterpret_cast<uint64_t>(address);
						SuspendPm4();
					} else {
						m_predicate_skip = false;
					}
					return;
				}
				value += end - begin;
			}
		} break;
		case 0x03:
			// The wait selector applies only to Z-pass query readiness.
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			if (m_pipeline != nullptr) m_pipeline->WaitForExecution();
			value = *reinterpret_cast<const volatile uint64_t*>(address);
			break;
		default: EXIT("unknown predication op: 0x%08" PRIx32 "\n", op);
	}
	switch (condition) {
		case 0x00: m_predicate_skip = (value != 0); break;
		case 0x01: m_predicate_skip = (value == 0); break;
		default: EXIT("unknown predication condition: 0x%08" PRIx32 "\n", condition);
	}
}

// Submits the recorded work every N draws so the host GPU starts before a long buffer ends.
void CommandProcessor::CountDraw() {
	if (m_flush_draws == 0) {
		return;
	}
	if (m_draws == m_flush_draws) {
		GetScheduler().Flush();
		m_draws = 0;
	}
	m_draws++;
}

void CommandProcessor::DrawIndex(DrawIndexArgs args) {
	if (m_scan) {
		m_renderer.GetRenderExecutor().ScanDraw(CurrentBuffer(), {});
		return;
	}
	args.index_type_and_size = m_index_type_and_size;
	auto operation           = MakeOperation(GpuOperationKind::DrawIndex);
	operation.draw_index     = args;
	Emit(std::move(operation));
}

void CommandProcessor::ExecuteDrawIndex(const GpuOperation& operation) {
	CountDraw();
	auto args = operation.draw_index;
	if (args.instance_count == 0) {
		args.instance_count = ResolveNumInstances(operation);
	}
	m_renderer.GetRenderExecutor().DrawIndex(CurrentBuffer(), args);
}

const void* CommandProcessor::IndexAddress(uint64_t base, uint32_t type_and_size, uint32_t first_index) {
	uint64_t index_size = 0;
	switch (type_and_size) {
		case 0: index_size = 2; break;
		case 1: index_size = 4; break;
		case 2: index_size = 1; break;
		default: EXIT("unknown index_type_and_size: %u\n", type_and_size);
	}
	return reinterpret_cast<const void*>(base + first_index * index_size);
}

const void* CommandProcessor::IndexAddress(uint32_t first_index) const {
	return IndexAddress(m_index_base_addr, m_index_type_and_size, first_index);
}

void CommandProcessor::DrawIndexOffset(uint32_t index_offset, uint32_t index_count) {
	DrawIndex({.index_count = index_count, .index_addr = IndexAddress(index_offset)});
}

static void PatchLiveIndirectDrawOffsets(CommandProcessor& cp, IndirectDrawRegisters registers,
                                     uint32_t vertex_offset, uint32_t instance_offset,
                                     uint32_t first_index, uint32_t draw_index) {
	const auto write = [&](uint32_t location, uint32_t value) {
		if (location == Pm4::SH_NOP) {
			return;
		}
		EXIT_NOT_IMPLEMENTED(location >= Pm4::SH_NUM ||
		                     g_hw_sh_indirect_func[location] == nullptr);
		g_hw_sh_indirect_func[location](cp, location, value);
	};
	write(registers.vertex_offset, vertex_offset);
	write(registers.instance_offset, instance_offset);
	write(registers.index_offset, first_index);
	write(registers.draw_index, draw_index);
}

// Writes the GS user-data slots the packet patches; false when the shaders cannot read the
// offsets from GPU records: a first-index or subdraw-index destination, or another stage's
// user data.
static bool IndirectDrawOffsets(IndirectDrawRegisters registers, ShaderIndirectOffsets& offsets) {
	if (registers.index_offset != Pm4::SH_NOP || registers.draw_index != Pm4::SH_NOP) {
		return false;
	}
	for (const auto [location, slot]: {std::pair {registers.vertex_offset, &offsets.vertex},
	                                   std::pair {registers.instance_offset, &offsets.instance}}) {
		if (location == Pm4::SH_NOP) {
			continue;
		}
		const uint32_t index = location - Pm4::SPI_SHADER_USER_DATA_GS_0;
		if (index >= HW::UserSgprInfo::SGPRS_MAX) {
			return false;
		}
		*slot = static_cast<uint8_t>(index);
	}
	return true;
}

void CommandProcessor::DrawIndirectMulti(uint32_t data_offset, uint32_t max_count_or_count,
                                         const volatile uint32_t* count_addr,
                                         uint32_t stride_in_bytes, IndirectDrawRegisters registers,
                                         uint32_t draw_initiator, bool indexed) {
	if (m_scan) {
		// Records the GPU reads queue one walk per stage; records the CPU patches into registers
		// have their own user data each and are left to the draws.
		DrawIndirectArgs records {m_draw_indirect_args_base_addr + data_offset, 1u, stride_in_bytes};
		if (m_draw_indirect_args_base_addr != 0 && IndirectDrawOffsets(registers, records.offsets) &&
		    (!indexed || m_index_buffer_size != 0)) {
			m_renderer.GetRenderExecutor().ScanDraw(CurrentBuffer(), records);
		}
		return;
	}
	EXIT_NOT_IMPLEMENTED((draw_initiator & ~0x20u) != (indexed ? 0u : 2u));
	EXIT_NOT_IMPLEMENTED(m_draw_indirect_args_base_addr == 0);
	// The guest records match Vulkan's indirect commands byte for byte.
	EXIT_NOT_IMPLEMENTED((stride_in_bytes & 3u) != 0 ||
	                     stride_in_bytes < (indexed ? sizeof(vk::DrawIndexedIndirectCommand)
	                                                : sizeof(vk::DrawIndirectCommand)));

	auto operation          = MakeOperation(GpuOperationKind::DrawIndirect);
	operation.draw_indirect = {.args_base         = m_draw_indirect_args_base_addr,
	                           .data_offset       = data_offset,
	                           .max_count         = max_count_or_count,
	                           .count_addr        = count_addr,
	                           .stride            = stride_in_bytes,
	                           .index_buffer_size = m_index_buffer_size,
	                           .index_type        = m_index_type_and_size,
	                           .indexed           = indexed,
	                           .index_base        = m_index_base_addr,
	                           .registers         = registers};
	Emit(std::move(operation));
}

static bool PatchUserSgpr(HW::Shader& shaders, uint32_t location, uint32_t value) {
	const auto in = [location](uint32_t base) { return location >= base && location < base + 32u; };
	if (in(Pm4::SPI_SHADER_USER_DATA_GS_0)) {
		const auto id = location - Pm4::SPI_SHADER_USER_DATA_GS_0;
		if (shaders.GetVs().gs_user_sgpr.value[id] == value) return false;
		shaders.SetGsUserSgpr(id, value);
		return true;
	}
	if (in(Pm4::SPI_SHADER_USER_DATA_HS_0)) {
		const auto id = location - Pm4::SPI_SHADER_USER_DATA_HS_0;
		if (shaders.GetVs().hs_user_sgpr.value[id] == value) return false;
		shaders.SetHsUserSgpr(id, value);
		return true;
	}
	if (in(Pm4::SPI_SHADER_USER_DATA_PS_0)) {
		const auto id = location - Pm4::SPI_SHADER_USER_DATA_PS_0;
		if (shaders.GetPs().ps_user_sgpr.value[id] == value) return false;
		shaders.SetPsUserSgpr(id, value);
		return true;
	}
	EXIT("unsupported indirect draw offset register 0x%" PRIx32 "\n", location);
	return false;
}

// Writes the offsets of one draw of an indirect packet to the user SGPRs the packet names, as the CP does
// before the draw. Without a pipeline the registers are the live ones. A pipelined operation carries a register
// snapshot shared with other operations: a copy is patched and bound for this draw.
void CommandProcessor::PatchIndirectDrawOffsets(const GpuOperation& operation, uint32_t vertex_offset,
                                                uint32_t instance_offset, uint32_t first_index, uint32_t draw_index) {
	const auto& registers = operation.draw_indirect.registers;
	if (m_pipeline == nullptr) {
		PatchLiveIndirectDrawOffsets(*this, registers, vertex_offset, instance_offset, first_index, draw_index);
		return;
	}
	if (registers.vertex_offset == Pm4::SH_NOP && registers.instance_offset == Pm4::SH_NOP &&
	    registers.index_offset == Pm4::SH_NOP && registers.draw_index == Pm4::SH_NOP) {
		return;
	}
	if (m_indirect_shaders == nullptr) {
		m_indirect_shaders = std::make_unique<HW::Shader>();
	}
	*m_indirect_shaders = *operation.state.shaders;
	for (const auto& [location, value]: {std::pair {registers.vertex_offset, vertex_offset},
	                                     std::pair {registers.instance_offset, instance_offset},
	                                     std::pair {registers.index_offset, first_index},
	                                     std::pair {registers.draw_index, draw_index}}) {
		if (location != Pm4::SH_NOP) {
			PatchUserSgpr(*m_indirect_shaders, location, value);
		}
	}
	GetScheduler().Begin(*operation.state.context, *operation.state.user_config, *m_indirect_shaders);
}

// The arguments are read when the draw executes: earlier GPU work may produce them.
void CommandProcessor::ExecuteDrawIndirect(const GpuOperation& operation) {
	CountDraw();
	const auto& indirect = operation.draw_indirect;
	const auto  draw_count = indirect.count_addr == nullptr
	                             ? indirect.max_count
	                             : std::min(uint32_t {*indirect.count_addr}, indirect.max_count);
	if (draw_count == 0) {
		return;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, draw_count);

	auto&      executor  = m_renderer.GetRenderExecutor();
	const auto args_addr = indirect.args_base + indirect.data_offset;
	const bool indexed   = indirect.indexed;
	// NUM_INSTANCES keeps the last draw's instance count.
	m_exec_instances_addr = args_addr + static_cast<uint64_t>(draw_count - 1) * indirect.stride +
	                        offsetof(vk::DrawIndirectCommand, instanceCount);
	m_exec_instances_sequence = operation.num_instances.sequence;
	m_exec_instances_valid    = true;
	// The GPU reads the records if the shaders allow; the VS prolog removes Vulkan's bases
	// from the index VGPRs and copies them only to the user SGPRs the packet patches.
	DrawIndirectArgs records {args_addr, draw_count, indirect.stride};
	if (IndirectDrawOffsets(indirect.registers, records.offsets)) {
		if (!indexed && executor.DrawAuto(CurrentBuffer(), {.indirect = records})) {
			return;
		}
		if (indexed && indirect.index_buffer_size != 0 &&
		    executor.DrawIndex(CurrentBuffer(),
		                       {.index_count         = indirect.index_buffer_size,
		                        .index_addr          = IndexAddress(indirect.index_base, indirect.index_type, 0),
		                        .index_type_and_size = indirect.index_type,
		                        .indirect            = records})) {
			return;
		}
	}

	const uint32_t max_indices = indirect.index_buffer_size != 0 ? indirect.index_buffer_size : UINT32_MAX;
	g_diag_cpu_record_draws.fetch_add(draw_count, std::memory_order_relaxed);
	// The resolve thread resolved the first draws of the packet one by one (Execute set the first's resolution).
	void* resolved = operation.resolved;
	for (uint32_t i = 0; i < draw_count; i++) {
		if (i != 0 && operation.resolved != nullptr) {
			resolved = RenderExecutor::NextResolvedDraw(resolved);
			executor.UseResolvedDraw(resolved);
		}
		const auto addr = args_addr + static_cast<uint64_t>(i) * indirect.stride;
		if (!indexed) {
			const auto& args = *reinterpret_cast<const vk::DrawIndirectCommand*>(addr);
			PatchIndirectDrawOffsets(operation, args.firstVertex, args.firstInstance, 0, i);
			executor.DrawAuto(CurrentBuffer(), {.vertex_count   = args.vertexCount,
			                                    .instance_count = args.instanceCount,
			                                    .first_vertex   = args.firstVertex,
			                                    .first_instance = args.firstInstance,
			                                    .offset_source  = DrawOffsetSource::IndirectArgs});
			continue;
		}

		const auto& args = *reinterpret_cast<const vk::DrawIndexedIndirectCommand*>(addr);
		PatchIndirectDrawOffsets(operation, static_cast<uint32_t>(args.vertexOffset), args.firstInstance,
		                         args.firstIndex, i);
		executor.DrawIndex(CurrentBuffer(),
		                   {.index_count = std::min(args.indexCount, max_indices),
		                    .index_addr  = IndexAddress(indirect.index_base, indirect.index_type, args.firstIndex),
		                    .instance_count      = args.instanceCount,
		                    .index_type_and_size = indirect.index_type,
		                    .base_vertex         = args.vertexOffset,
		                    .first_instance      = args.firstInstance,
		                    .offset_source       = DrawOffsetSource::IndirectArgs});
	}
}

// A dispatch this large runs until Windows resets the driver (seen: 823 x 434298 x 24622 groups from
// arguments read on the CPU). Real dispatches stay far below this.
// [diag] Opt-in (KYTY_DIAG_DISPATCH_GUARD=1), not a fix: skips and explains absurd dispatch sizes.
static bool DispatchGuardEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DIAG_DISPATCH_GUARD");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}

static bool DispatchSizeAbsurd(uint32_t x, uint32_t y, uint32_t z, uint32_t mode) {
	if (!DispatchGuardEnabled()) return false;
	// In double: three 32-bit factors overflow a 64-bit product.
	const double count   = static_cast<double>(x) * static_cast<double>(y) * static_cast<double>(z);
	const bool   threads = (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	return count > (threads ? 17179869184.0 : 67108864.0);
}

void DiagAddressWritersNear(uint64_t address);            // [diag] renderCompute.cpp
bool GpuThreadDimsEnabled();                              // renderCompute.cpp
void DiagBindingsNear(uint64_t address, uint64_t size);   // [diag] descriptors.cpp

void CommandProcessor::DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y,
                                      uint32_t thread_group_z, uint32_t mode) {
	GetShCtx().SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	auto operation     = MakeOperation(GpuOperationKind::DispatchDirect);
	operation.dispatch = {.thread_group_x = thread_group_x,
	                      .thread_group_y = thread_group_y,
	                      .thread_group_z = thread_group_z,
	                      .mode           = mode};
	Emit(std::move(operation));
}

void CommandProcessor::ExecuteDispatch(const GpuOperation& operation, uint32_t thread_group_x, uint32_t thread_group_y,
                                       uint32_t thread_group_z, uint32_t mode) {
	if (DispatchSizeAbsurd(thread_group_x, thread_group_y, thread_group_z, mode)) {
		static uint32_t logged = 0;
		if (logged++ < 32u)
			std::fprintf(stderr, "[diag] SKIPPED absurd dispatch (%u, %u, %u) mode 0x%x cs 0x%llx\n", thread_group_x,
			             thread_group_y, thread_group_z, mode,
			             static_cast<unsigned long long>(operation.state.shaders->GetCs().cs_regs.data_addr));
		return;
	}
	// The queue yield suspends the packet being processed: not with a pipeline, where that packet is long past.
	const bool yields = m_pipeline == nullptr;
	if (yields) ShaderRecompiler::IR::SrtWalkerArmYield(QueueYieldPossible());
	m_renderer.GetRenderExecutor().DispatchDirect(CurrentBuffer(), thread_group_x, thread_group_y,
	                                              thread_group_z, mode, IsAsyncComputeQueue());
	if (yields) YieldAfterDispatch();
}

// After a dispatch: its walk was abandoned for a queue yield, so this packet runs again once the
// host tick it waits for is done (GuestGpu::ThreadRun works on another queue meanwhile).
void CommandProcessor::YieldAfterDispatch() {
	ShaderRecompiler::IR::SrtWalkerArmYield(false);
	uint64_t tick = 0;
	if (!ShaderRecompiler::IR::SrtWalkerTakeYield(tick)) return;
	EXIT_IF(g_current_execution == nullptr);
	g_current_execution->m_wake_tick = tick;
	g_diag_yield_suspends.fetch_add(1);
	SuspendPm4();
}

void CommandProcessor::ProcessPssr(const Pssr::Request& request) {
	EXIT_NOT_IMPLEMENTED(IsAsyncComputeQueue());
	EmitCallback([this, request] { m_renderer.GetRenderExecutor().ProcessPssr(CurrentBuffer(), request); });
}

void CommandProcessor::DispatchIndirect(uint64_t args_addr, uint32_t mode) {
	EXIT_NOT_IMPLEMENTED(args_addr == 0 || (args_addr & 3u) != 0);
	GetShCtx().SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	auto operation     = MakeOperation(GpuOperationKind::DispatchIndirect);
	operation.dispatch = {.mode = mode, .args_addr = args_addr};
	Emit(std::move(operation));
}

// The arguments are read when the dispatch executes: earlier GPU work may produce them.
void CommandProcessor::ExecuteDispatchIndirect(const GpuOperation& operation) {
	const auto args_addr = operation.dispatch.args_addr;
	const auto mode      = operation.dispatch.mode;
	if ((mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0 && !GpuThreadDimsEnabled()) {
		vk::DispatchIndirectCommand args;
		{
			const BufferCache::DiagReadSite site("emu-cp-indirect-args");
			LibKernel::Memory::ReadGuestMemory(args_addr, &args, sizeof(args));
		}
		if (DispatchSizeAbsurd(args.x, args.y, args.z, mode)) {
			// [diag] Is this what the GPU wrote, or a stale CPU copy?
			static uint32_t logged = 0;
			if (logged++ < 16u) {
				auto& buffers = m_renderer.GetBufferCache();
				std::fprintf(stderr, "[diag] absurd indirect dispatch args at 0x%llx: CPU read (%u, %u, %u)\n",
				             static_cast<unsigned long long>(args_addr), args.x, args.y, args.z);
				buffers.DiagDescribe(args_addr, sizeof(args));
				vk::DispatchIndirectCommand gpu {};
				if (buffers.DiagReadGpuBuffer(args_addr, sizeof(gpu), &gpu)) {
					std::fprintf(stderr, "[diag]   GPU buffer holds (%u, %u, %u)%s\n", gpu.x, gpu.y, gpu.z,
					             (gpu.x != args.x || gpu.y != args.y || gpu.z != args.z) ? " -> STALE CPU READ" : "");
				}
				DiagAddressWritersNear(args_addr);
				DiagBindingsNear(args_addr, sizeof(args));
				std::fflush(stderr);
			}
		}
		ExecuteDispatch(operation, args.x, args.y, args.z, mode);
		return;
	}
	const bool yields = m_pipeline == nullptr;
	if (yields) ShaderRecompiler::IR::SrtWalkerArmYield(QueueYieldPossible());
	m_renderer.GetRenderExecutor().DispatchIndirect(CurrentBuffer(), args_addr, mode,
	                                                IsAsyncComputeQueue());
	if (yields) YieldAfterDispatch();
}

void CommandProcessor::DrawIndexAuto(DrawAutoArgs args) {
	if (m_scan) {
		m_renderer.GetRenderExecutor().ScanDraw(CurrentBuffer(), {});
		return;
	}
	auto operation      = MakeOperation(GpuOperationKind::DrawAuto);
	operation.draw_auto = args;
	Emit(std::move(operation));
}

void CommandProcessor::ExecuteDrawAuto(const GpuOperation& operation) {
	CountDraw();
	auto args = operation.draw_auto;
	if (args.instance_count == 0) {
		args.instance_count = ResolveNumInstances(operation);
	}
	m_renderer.GetRenderExecutor().DrawAuto(CurrentBuffer(), args);
}

void CommandProcessor::WaitFlipDone(const uint64_t* label) {
	BufferFlush();
	if (m_pipeline != nullptr) m_pipeline->WaitForExecution();

	m_renderer.GetVideoOut().WaitFlipDone(label);
}

void CommandProcessor::ReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address,
                                  uint64_t data, uint32_t interrupt_context_id,
                                  bool gl2_writeback) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::ReleaseMem()\n"
		     "\t data_sel           = %" PRIu32 "\n"
		     "\t interrupt_selector = %" PRIu32 "\n"
		     "\t address            = 0x%016" PRIx64 "\n"
		     "\t data               = 0x%016" PRIx64 "\n"
		     "\t interrupt_context  = 0x%08" PRIx32 "\n",
		     data_sel, interrupt_selector, reinterpret_cast<uint64_t>(address), data,
		     interrupt_context_id);
	}

	DiagCheckSlotWrite("release_mem", reinterpret_cast<uint64_t>(address), data_sel == 1 ? 4u : 8u, data,
	                   m_interrupt_event_id);
	// QueuedInterrupt: kNone, kOnly, kAfterWriteConfirm, kDataAfterWriteConfirm, kSendIntCtx.
	EXIT_NOT_IMPLEMENTED(interrupt_selector > 4);
	const auto sequence = EmitCallback([=, this] {
		ExecuteReleaseMem(data_sel, interrupt_selector, address, data, interrupt_context_id, gl2_writeback);
	});
	// The label it writes, for the waits the command processor decides before it executed (as ExecuteReleaseMem
	// decides whether there is one).
	if (address != nullptr && interrupt_selector != 4 && (interrupt_selector != 1 || IsAsyncComputeQueue())) {
		const auto vaddr = reinterpret_cast<uint64_t>(address);
		switch (data_sel) {
			case 1: {
				const auto value = static_cast<uint32_t>(data);
				NoteGuestWrite(sequence, vaddr, sizeof(value), &value);
				break;
			}
			case 2: NoteGuestWrite(sequence, vaddr, sizeof(data), &data); break;
			case 3: NoteGuestWrite(sequence, vaddr, sizeof(data)); break;
			case 5: NoteGuestWrite(sequence, vaddr, std::max<uint64_t>(4u, (static_cast<uint32_t>(data) >> 16u) * 4ull)); break;
			default: break;
		}
	}
}

void CommandProcessor::ExecuteReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address, uint64_t data,
                                         uint32_t interrupt_context_id, bool gl2_writeback) {
	const bool interrupt = (interrupt_selector != 0 && interrupt_selector != 3);
	// kSendIntCtx has no label, and kOnly writes none on graphics queues.
	if (address == nullptr || interrupt_selector == 4 ||
	    (interrupt_selector == 1 && !IsAsyncComputeQueue())) {
		data_sel = 0;
	}
	// A GL2 writeback makes GPU writes CPU-visible even without a signal.
	if (gl2_writeback) {
		ExecuteWriteBackImages();
	}
	if (data_sel == 0 && !interrupt) {
		return;
	}
	if (data_sel == 0) DiagLabelEventNote('N', reinterpret_cast<uint64_t>(address), data, 0, interrupt_selector);

	// Dumped occlusion counters are written before any end-of-pipe signal reaches the guest.
	m_renderer.GetOcclusionQueries().Publish();

	// Honest labels (docs/readback-redesign.md): the label, and then the interrupt, reach the guest
	// once the work in front of it completed and its GPU-written results are published.
	if ((data_sel == 1 || data_sel == 2 || data_sel == 3) &&
	    (BufferCache::HonestLabelsEnabled() || QueuedLabelPending(reinterpret_cast<uint64_t>(address)))) {
		const auto vaddr   = reinterpret_cast<uint64_t>(address);
		const auto size    = data_sel == 1 ? uint32_t {4} : uint32_t {8};
		auto&      buffers = m_renderer.GetBufferCache();
		if (GuestRange {vaddr, size}.Valid() && !buffers.IsRegionGpuModified(vaddr, size)) {
			const uint64_t value  = data_sel == 1 ? static_cast<uint32_t>(data)
			                        : data_sel == 2 ? data : Sync::ReadReferenceClock();
			const auto     batch  = buffers.RecordReadback();
			const auto     collect = buffers.RecordTrackedCollect(); // 0 unless phase 3b is on
			const auto     lazy   = buffers.RecordLazyScan();        // 0 unless lazy protection is on
			const auto     serial = ++g_queued_label_serial;
			QueuedLabelSet(vaddr, value, size, serial);
			DiagLabelEventNote('Q', vaddr, value, size, serial);
			GetScheduler().DeferLabelOperation(
			    [&renderer = m_renderer, batch, collect, lazy, vaddr, size, value, data_sel, serial, interrupt,
			     event_id = m_interrupt_event_id, interrupt_context_id] {
				    auto& gpu = renderer.GetGpu();
				    if (gpu.IsStopping()) return;
				    if (TraceOn()) TraceLine(fmt::format("D {:x} {}", vaddr, TraceNs()));
				    gpu.SendCommand([&renderer, batch, collect, lazy, vaddr, size, value, data_sel, serial, interrupt,
				                     event_id, interrupt_context_id] {
					    renderer.GetBufferCache().PublishReadback(batch);
					    renderer.GetBufferCache().PublishTrackedCollect(collect);
					    renderer.GetBufferCache().PublishLazyScan(lazy);
					    const uint64_t written = data_sel == 3 ? Sync::ReadReferenceClock() : value;
					    // (Not on top of a later label that was written at once: QueuedLabelOvertaken.)
					    DiagLabelCheck(vaddr, written, size, serial, "queued");
					    if (QueuedLabelLands(vaddr, serial, written, size)) std::memcpy(reinterpret_cast<void*>(vaddr), &written, size);
					    DiagIdleSignal();
					    if (TraceOn()) TraceLine(fmt::format("W {:x} {}", vaddr, TraceNs()));
					    if (interrupt) renderer.TriggerInterrupt(event_id, interrupt_context_id);
				    });
			    });
			return;
		}
	}

	// A label beside GPU-written bytes goes to the backing store, so they are not downloaded.
	// Other labels go through the guest mapping: its fault keeps a clean cached copy current and
	// downloads GPU-written bytes under the label before the store.
	// Lazy protection: written pages are protected before any other signal reaches the guest.
	if (data_sel != 0) m_renderer.GetBufferCache().LazyScanNow();
	// Second host queue, overlap: this label reaches the guest now, whatever its queue's GPU work.
	if (data_sel != 0 || interrupt) OverlapNoteImmediateLabel();
	const auto write_label = [this, address](const void* value, uint64_t size) {
		const auto vaddr   = reinterpret_cast<uint64_t>(address);
		auto&      buffers = m_renderer.GetBufferCache();
		{
			uint64_t now = 0;
			std::memcpy(&now, value, std::min<uint64_t>(size, sizeof(now)));
			QueuedLabelOvertaken(vaddr, now);
		}
		uint64_t noted = 0;
		std::memcpy(&noted, value, std::min<uint64_t>(size, sizeof(noted)));
		DiagLabelCheck(vaddr, noted, static_cast<uint32_t>(size), 0, "at once");
		if (!GuestRange {vaddr, size}.Valid() || !buffers.IsRegionGpuModified(vaddr, size) ||
		    buffers.HasGpuDirtyBytes(vaddr, size) ||
		    !LibKernel::Memory::TryWriteBacking(vaddr, value, size)) {
			std::memcpy(address, value, size);
			DiagLabelEventNote('I', vaddr, noted, static_cast<uint32_t>(size), 0);
		} else {
			DiagLabelEventNote('B', vaddr, noted, static_cast<uint32_t>(size), 0);
			DiagCheckSlotWrite("release_mem(label to backing store only)", vaddr, size, 0, m_interrupt_event_id);
		}
	};
	// EndOfPipeData: kNone, kImmediate32b, kImmediate64b, kRefClk; 5 reads GDS.
	switch (data_sel) {
		case 0: break;
		case 1: {
			const auto value = static_cast<uint32_t>(data);
			write_label(&value, sizeof(value));
			break;
		}
		case 3: data = Sync::ReadReferenceClock(); [[fallthrough]];
		case 2: write_label(&data, sizeof(data)); break;
		case 5: {
			GetScheduler().Finish();
			const auto gds = static_cast<uint32_t>(data);
			Sync::ReadGds(*m_renderer.GetBufferCache().GetGdsBuffer(),
			              static_cast<uint32_t*>(address), gds & 0xffffu, gds >> 16u);
			break;
		}
		default: EXIT("unknown release_mem data selector: %" PRIu32 "\n", data_sel);
	}

	// GuestGpu::Process's end-of-slice flush submits the work this interrupt waits on.
	if (interrupt) {
		if (const auto lazy = data_sel == 0 ? m_renderer.GetBufferCache().RecordLazyScan() : 0; lazy != 0) {
			// Lazy protection: the pages the work wrote are protected before the interrupt.
			GetScheduler().DeferLabelOperation(
			    [&renderer = m_renderer, lazy, event_id = m_interrupt_event_id, interrupt_context_id] {
				    auto& gpu = renderer.GetGpu();
				    if (gpu.IsStopping()) return;
				    gpu.SendCommand([&renderer, lazy, event_id, interrupt_context_id] {
					    renderer.GetBufferCache().PublishLazyScan(lazy);
					    renderer.TriggerInterrupt(event_id, interrupt_context_id);
					    DiagIdleSignal();
				    });
			    });
			return;
		}
		GetScheduler().DeferLabelOperation(
		    [&renderer = m_renderer, event_id = m_interrupt_event_id, interrupt_context_id] {
			    renderer.TriggerInterrupt(event_id, interrupt_context_id);
			    DiagIdleSignal();
		    });
	}
}

void CommandProcessor::WriteBackImages() {
	EmitCallback([this] { ExecuteWriteBackImages(); });
}

void CommandProcessor::ExecuteWriteBackImages() {
	// GPU-written images are copied back without holding any signal: a held signal exposes the host
	// GPU's speed. Guest accesses to them wait for the copies.
	if (m_renderer.GetTextureCache().WriteBackImages()) {
		GetScheduler().Flush();
	}
}

void CommandProcessor::TriggerEvent(uint32_t event_type, uint32_t event_index,
                                    uint64_t event_address) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::TriggerEvent()\n"
		     "\t event_type  = 0x%08" PRIx32 "\n"
		     "\t event_index = 0x%08" PRIx32 "\n"
		     "\t address     = 0x%016" PRIx64 "\n",
		     event_type, event_index, event_address);
	}
	const auto sequence =
	    EmitCallback([=, this] { ExecuteTriggerEvent(event_type, event_index, event_address); });
	// An occlusion-counter dump writes its 16 begin/end pairs.
	if (event_type == 0x00000039 && event_address != 0) {
		NoteGuestWrite(sequence, event_address, 16u * 2u * sizeof(uint64_t));
	}
}

void CommandProcessor::ExecuteTriggerEvent(uint32_t event_type, uint32_t event_index, uint64_t event_address) {
	const auto valid_cache_event_index = event_index == 0x00000000 || event_index == 0x00000007;
	// Partial flushes and cache writebacks only order GPU work, which the renderer's resource
	// barriers already order.
	switch (event_type) {
		// CsPartialFlush: what follows sees what the compute dispatches before it wrote. They are
		// batched without barriers (ComputeBatchDispatch), so this is where the guest's sync lands.
		case 0x00000007:
			if (DiagSeqOn()) DiagSeq("G guest CS_PARTIAL_FLUSH (batch %s)", ComputeBatchPending() ? "open" : "not open");
			if (ComputeBatchPending() && GetScheduler().Active()) {
				const ComputeBatchScope scope; // taking the handle must not close the batch
				ComputeBatchSync(GetScheduler().Current().Handle());
			}
			break;
		// GsPartialFlush, PsPartialFlush.
		case 0x0000000f:
		case 0x00000010: break;
		// CbDbDataWritebackInvalidate, CbDataWritebackInvalidate, DbDataWritebackInvalidate,
		// DbMetadataWritebackInvalidate, CbMetadataWritebackInvalidate.
		case 0x00000016:
		case 0x00000031:
		case 0x0000002a:
		case 0x0000002c:
		case 0x0000002e:
			if (!valid_cache_event_index) {
				EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type,
				     event_index);
			}
			break;
		case 0x0000000d:
		case 0x0000000e:
		case 0x00000012:
		case 0x00000017:
		case 0x00000018:
		case 0x00000019:
		case 0x0000001a:
		case 0x0000001b:
		case 0x00000038:
		case 0x0000003a:
			LOGF("\t temporary: ignoring unsupported event_write type 0x%08" PRIx32
			     ", index 0x%08" PRIx32 "\n",
			     event_type, event_index);
			break;
		case 0x00000039: {
			if (event_index != 0x00000001 || event_address == 0 || (event_address & 0x7u) != 0) {
				EXIT("invalid occlusion-counter dump: index=0x%08" PRIx32 ", address=0x%016" PRIx64
				     "\n",
				     event_index, event_address);
			}
			if (auto& queries = m_renderer.GetOcclusionQueries(); queries.Enabled()) {
				queries.Dump(event_address);
				break;
			}
			static std::once_flag warning_once;
			std::call_once(warning_once, [] {
				std::printf("Warning: game uses occlusion queries, which are treated as always "
				            "visible without --occlusion-queries; GPU usage may be higher and FPS "
				            "may be lower.\n");
			});

			// Without host occlusion queries, publish an always-visible result. The PS5 layout
			// contains one interleaved begin/end pair per DB, and bit 63 marks a result ready.
			constexpr uint64_t ready_bit    = 1ull << 63u;
			constexpr uint64_t counter_mask = ready_bit - 1u;
			auto*              results      = reinterpret_cast<volatile uint64_t*>(event_address);
			const auto         value        = ready_bit | m_synthetic_occlusion_counter;
			for (uint32_t db = 0; db < 16u; db++) {
				results[db * 2u] = value;
			}
			m_synthetic_occlusion_counter = (m_synthetic_occlusion_counter + 1u) & counter_mask;
			break;
		}
		default:
			EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type, event_index);
	}
}

void CommandProcessor::Flip(int handle, int index, int flip_mode, int64_t flip_arg) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::Flip()\n");
	}
	EmitCallback([=, this] {
		m_renderer.GetOcclusionQueries().Publish();
		m_renderer.GetPipelineCache().DiagFrameEnd();

		auto& command = CurrentBuffer();
		auto  request = Sync::PrepareVideoOutFlip(command, handle, index, flip_mode, flip_arg);
		GetScheduler().DeferPriorityOperation(
		    [&renderer = m_renderer, request] { renderer.GetVideoOut().CompleteFlip(request); });
		GetScheduler().Flush();
	});
}

void CommandProcessor::PrepareCpuFlip(uint64_t request_id) {
	EmitCallback([this, request_id] {
		auto& command = CurrentBuffer();
		m_renderer.GetVideoOut().PrepareFlip(request_id, command);
		GetScheduler().DeferPriorityOperation(
		    [this, request_id] { m_renderer.GetVideoOut().CompleteFlip(request_id); });
		GetScheduler().Flush();
	});
}

// ---- Pipelined GPU (staged pipeline, first stage; ported from the KytyPS5-GTA fork and adapted) ----

// Two execution lanes, free order (stage 2A): run-time file C:/Dev/kyty_exec2free_on. Command processor thread.
static bool Exec2Free() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = GpuLanesPreset() || std::filesystem::exists("C:/Dev/kyty_exec2free_on");
	}
	return on;
}
static std::atomic<uint64_t> g_diag_exec2_free_ops {0}, g_diag_exec2_synced {0};
// [diag] "sync points 2s": by what CommandScheduler::DiagOpenWork said when the sync point reached its lane.
static std::array<std::atomic<uint64_t>, 4> g_diag_sync_points {};

uint64_t GuestGpu::EmitOperation(GpuOperation&& operation) {
	const auto sequence = ++m_emitted;
	operation.sequence  = sequence;
	if (m_exec2) {
		const uint32_t lane = operation.processor == m_gfx_cp.get() ? 0u : 1u;
		if (operation.barrier || !Exec2Free()) {
			operation.after = m_last_emitted[1u - lane];
			// (A host command acts on everything emitted before it.)
			operation.sync_point = operation.barrier;
		} else {
			operation.after = m_sync_after[lane];
			// The first operation after a guest synchronisation with the other queue.
			operation.sync_point = m_sync_after[lane] != m_sync_emitted[lane] || m_sync_decided[lane];
			m_sync_emitted[lane] = m_sync_after[lane];
			g_diag_exec2_free_ops.fetch_add(1, std::memory_order_relaxed);
		}
		m_sync_decided[lane] = false;
		m_last_emitted[lane] = sequence;
	}
	if (DiagIdleOn()) {
		operation.diag_enqueue_ns = g_diag_idle_cur_enqueue_ns;
		operation.diag_pick_ns    = g_diag_idle_cur_pick_ns;
		operation.diag_emit_ns    = TraceNs();
	}
	if (TraceOn()) {
		operation.diag_unit = g_trace_unit.load(std::memory_order_relaxed);
		const auto begin    = TraceNs();
		m_operations.Push(std::move(operation));
		g_trace_cp_blocked_ns += TraceNs() - begin;
	} else {
		m_operations.Push(std::move(operation));
	}
	g_diag_pipe_emitted.fetch_add(1, std::memory_order_relaxed);
	return sequence;
}

void GuestGpu::WaitForExecution(uint64_t sequence) {
	// [diag] queue trace: a wait of the command processor thread for the execution thread.
	if (g_cp_gpu != nullptr && m_executed.Load() < sequence && TraceOn()) {
		const auto begin = TraceNs();
		m_executed.WaitFor(sequence);
		const auto end = TraceNs();
		g_trace_cp_blocked_ns += end - begin;
		TraceLine(fmt::format("E {} {} {} {}", g_trace_unit.fetch_add(1, std::memory_order_relaxed) + 1, sequence, begin, end));
		return;
	}
	m_executed.WaitFor(sequence);
}

// Two execution lanes: a write is in guest memory once ITS lane executed it, whatever the other lane still owes.
bool GuestGpu::WriteExecuted(const GuestWrite& write) const {
	return m_lane_done[write.lane].load(std::memory_order_acquire) >= write.sequence;
}

void GuestGpu::ForgetExecutedWrites() {
	// Executed writes are in guest memory now (or, labels, in the queued labels the command processor reads).
	if (m_exec2) {
		while (m_pending_count != 0 && WriteExecuted(m_pending_writes[m_pending_first])) {
			m_pending_first = (m_pending_first + 1) % PendingWriteCapacity;
			m_pending_count--;
		}
		return;
	}
	const auto executed = m_executed.Load();
	while (m_pending_count != 0 && m_pending_writes[m_pending_first].sequence <= executed) {
		m_pending_first = (m_pending_first + 1) % PendingWriteCapacity;
		m_pending_count--;
	}
}

void GuestGpu::NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value, uint32_t lane) {
	if (size <= 8u && TraceOn()) {
		TraceLine(fmt::format("N {} {} {:x} {} {}", sequence, g_trace_unit.fetch_add(1, std::memory_order_relaxed), address, size,
		                      value != nullptr ? 1 : 0));
	}
	ForgetExecutedWrites();
	if (m_exec2 ? m_lane_done[lane & 1u].load(std::memory_order_acquire) >= sequence : sequence <= m_executed.Load()) {
		return;
	}
	if (m_pending_count == PendingWriteCapacity) {
		WaitForExecution(m_pending_writes[m_pending_first].sequence);
		ForgetExecutedWrites();
	}
	auto& write = m_pending_writes[(m_pending_first + m_pending_count) % PendingWriteCapacity];
	write       = {.sequence = sequence, .address = address, .size = size};
	write.lane  = static_cast<uint8_t>(lane & 1u);
	if (value != nullptr && size <= sizeof(write.value)) {
		write.known = true;
		std::memcpy(write.value, value, size);
	}
	m_pending_count++;
}

bool GuestGpu::PendingWriteValue(uint64_t address, void* value, size_t size, uint32_t lane) {
	ForgetExecutedWrites();
	const auto begin = address;
	const auto end   = begin + size;
	// The newest pending write that overlaps the range decides; older ones execute before it.
	for (size_t i = m_pending_count; i-- > 0;) {
		const auto& write = m_pending_writes[(m_pending_first + i) % PendingWriteCapacity];
		if (write.address >= end || write.address + write.size <= begin) {
			continue;
		}
		// (Two lanes: one that executed behind an older one of the other lane is in memory - the guest may have
		// written the address again since.)
		if (m_exec2 && WriteExecuted(write)) {
			continue;
		}
		if (write.known && write.address <= begin && end <= write.address + write.size) {
			std::memcpy(value, write.value + (begin - write.address), size);
			// Two lanes: what this queue emits from here on was decided on that write, so it comes after it.
			if (m_exec2 && write.lane != (lane & 1u) && write.sequence > m_sync_after[lane & 1u]) {
				m_sync_after[lane & 1u] = write.sequence;
				g_diag_exec2_synced.fetch_add(1, std::memory_order_relaxed);
			}
			return true;
		}
		// The value is only known once the write executed.
		WaitForExecution(write.sequence);
		return false;
	}
	return false;
}

void GuestGpu::ExecuteSync(Common::UniqueFunction<void>&& command) {
	m_gfx_cp->EmitHostCommand(std::move(command));
	WaitForExecution();
}

void GuestGpu::RunUrgentCommands() {
	std::vector<Common::UniqueFunction<void>> commands;
	{
		std::lock_guard lock(m_urgent_mutex);
		commands.swap(m_urgent_commands);
	}
	if (commands.empty()) return;
	DiagSetCurrentGuestQueue(-1);
	const bool     trace        = TraceOn();
	const uint64_t trace_begin  = trace ? TraceNs() : 0;
	const uint64_t trace_wait   = g_trace_wait_ns;
	const uint64_t trace_nested = g_trace_exec.nested;
	const auto count = commands.size();
	m_urgent_running = true;
	m_urgent_batch   = static_cast<uint32_t>(count);
	m_urgent_now     = std::move(commands);
	// (A command that waits may run the ones behind it itself: ExecuteWhile.)
	for (m_urgent_next = 0; m_urgent_next < m_urgent_now.size();) {
		auto command = std::move(m_urgent_now[m_urgent_next++]);
		command();
	}
	m_urgent_now.clear();
	if (trace)
		TraceLine(fmt::format("K {} {} {} {}", trace_begin, TraceNs(), g_trace_wait_ns - trace_wait,
		                      g_trace_exec.nested - trace_nested));
	m_urgent_next    = 0;
	m_urgent_running = false;
	m_urgent_batch   = 0;
	g_diag_pipe_urgent.fetch_add(count, std::memory_order_relaxed);
	m_urgent_pending.fetch_sub(static_cast<uint32_t>(count), std::memory_order_release);
	// A label may have reached the guest: queues blocked on a wait retry, and whoever waits for an idle GPU looks.
	Common::LockGuard lock(m_queue_mutex);
	m_work_available.SignalAll();
	m_idle.SignalAll();
}

bool GuestGpu::PeekOperation(uint32_t n, UpcomingOperation& out) {
	auto& operations       = m_exec2 && t_exec_lane == 1u ? m_resolved1 : m_resolving ? m_resolved : m_operations;
	const auto* const next = operations.PeekAt(n);
	if (next == nullptr) return false;
	// Two execution lanes: only what follows the running operation with no operation of the other lane between.
	if (m_exec2 && next->sequence != t_operation_sequence + n + 1u) return false;
	out          = {};
	out.sequence = next->sequence;
	if (next->kind != GpuOperationKind::DispatchDirect && next->kind != GpuOperationKind::DispatchIndirect) return true;
	if (next->state.shaders == nullptr) return true;
	out.dispatch  = true;
	out.indirect  = next->kind == GpuOperationKind::DispatchIndirect;
	out.mode      = next->dispatch.mode;
	out.args_addr = next->dispatch.args_addr;
	const auto& regs  = next->state.shaders->GetCs().cs_regs;
	out.group_size[0] = regs.num_thread_x;
	out.group_size[1] = regs.num_thread_y;
	out.group_size[2] = regs.num_thread_z;
	return true;
}

bool GpuPeekOperation(uint32_t n, UpcomingOperation& out) {
	return t_pipeline_execution && g_gpu_state != nullptr && g_gpu_state->PeekOperation(n, out);
}

uint64_t GpuOperationSequence() {
	return t_pipeline_execution ? t_operation_sequence : 0u;
}

bool GpuLanesPreset() {
	static const bool on = [] {
		// On by default (user, 2026-12-26; the old file C:/Dev/kyty_lanes_on is not needed any more). It stands on the
		// recording thread, the pipeline and the resolve thread, and does not go with the old thread split by guest
		// queue or the shared async queue (which turn those off).
		if (!StageOn("C:/Dev/kyty_lanes_off", "KYTY_LANES")) return false;
		std::error_code ec;
		return StageOn("C:/Dev/kyty_recordthread_off", "KYTY_RECORD_THREAD") && StageOn("C:/Dev/kyty_pipeline_off", "KYTY_PIPELINE") &&
		       StageOn("C:/Dev/kyty_resolve_off", "KYTY_RESOLVE") && !std::filesystem::exists("C:/Dev/kyty_threadsplit_on", ec) &&
		       !std::filesystem::exists("C:/Dev/kyty_asyncqueue_on", ec);
	}();
	return on;
}

bool GpuLanesHandOver() {
	if (!GpuLanesPreset()) return false;
	static int64_t checked = 0; // read and written with the renderer
	static bool    on      = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		std::error_code ec;
		on = !std::filesystem::exists("C:/Dev/kyty_lanes_handover_off", ec);
	}
	return on;
}

bool GpuExecStreams() {
	return g_gpu_exec_streams.load(std::memory_order_relaxed);
}

bool GpuPipelined() {
	return g_gpu_pipelined.load(std::memory_order_relaxed);
}

// [diag] Not inlined and not tail calls: each stays on the stack as its guest queue's frame on the execution thread
// (sampling profiles by queue: focus ExecuteGraphicsQueueOperation / ExecuteComputeQueueOperation).
// External and with bodies that differ, so the linker neither drops their names nor folds them into one.
std::atomic<uint64_t> g_diag_queue_operations[2];
__declspec(noinline) void ExecuteGraphicsQueueOperation(GpuOperation& operation) {
	operation.processor->Execute(operation);
	g_diag_queue_operations[0].fetch_add(1, std::memory_order_relaxed);
}
__declspec(noinline) void ExecuteComputeQueueOperation(GpuOperation& operation) {
	operation.processor->Execute(operation);
	g_diag_queue_operations[1].fetch_add(3, std::memory_order_relaxed);
}

void GuestGpu::ExecuteWhile(const std::function<bool()>& waiting, const std::function<void()>& before_commands) {
	EXIT_IF(!m_urgent_running || m_executing_nested);
	m_executing_nested = true;
	auto&    operations = m_exec2 && t_exec_lane == 1u ? m_resolved1 : m_resolving ? m_resolved : m_operations;
	uint32_t count      = 0;
	while (waiting()) {
		// The commands behind the caller's in its batch come first, in their order. They used to run after
		// everything below - after commands that arrived LATER - and commands are not all independent: the labels of
		// the GPU's finished work land as commands, and a label that lands after a newer one to the same address
		// leaves the older value there. Wolverine polls such a label (a 64-bit sync counter) while it loads: the
		// counter went backwards and the game waited for ever, GPU idle, no error (2026-12-24: 89 older labels
		// landed after 35 newer ones behind a game fault that waited here).
		if (m_urgent_next < m_urgent_now.size()) {
			before_commands();
			DiagSetCurrentGuestQueue(-1);
			uint64_t ran = 0;
			while (m_urgent_next < m_urgent_now.size()) {
				auto command = std::move(m_urgent_now[m_urgent_next++]);
				command();
				++ran;
			}
			g_diag_urgent_kept_order.fetch_add(ran, std::memory_order_relaxed);
			Common::LockGuard lock(m_queue_mutex);
			m_work_available.SignalAll();
			m_idle.SignalAll();
			continue;
		}
		// Commands other threads sent since: they must not stand behind the caller's (other game faults would
		// wait for as long as these operations take).
		if (m_urgent_pending.load(std::memory_order_acquire) != m_urgent_batch) {
			std::vector<Common::UniqueFunction<void>> commands;
			{
				std::lock_guard lock(m_urgent_mutex);
				commands.swap(m_urgent_commands);
			}
			if (!commands.empty()) {
				before_commands();
				DiagSetCurrentGuestQueue(-1);
				for (auto& command: commands) {
					command();
				}
				g_diag_pipe_urgent.fetch_add(commands.size(), std::memory_order_relaxed);
				m_urgent_pending.fetch_sub(static_cast<uint32_t>(commands.size()), std::memory_order_release);
				Common::LockGuard lock(m_queue_mutex);
				m_work_available.SignalAll();
				m_idle.SignalAll();
				continue;
			}
		}
		if (m_pending_fast.load(std::memory_order_relaxed) != 0) ServeFastRequests();
		// Not into an operation that is known to wait for the GPU itself (a split dispatch's census): the
		// caller's command would stay open for as long.
		const auto* const next = operations.TryPeek();
		if (next == nullptr) break;
		// Two execution lanes: not past an operation of the other lane.
		if (m_exec2 && m_lane_done[1u - t_exec_lane].load(std::memory_order_acquire) < next->after) break;
		if ((next->kind == GpuOperationKind::DispatchDirect || next->kind == GpuOperationKind::DispatchIndirect) &&
		    next->state.shaders != nullptr && RenderExecutor::DispatchWaits(next->state.shaders->GetCs().cs_regs.data_addr)) {
			break;
		}
		auto operation = operations.TryPop();
		if (!operation) break;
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
		operation.reset();
		if (m_exec2) {
			m_lane_done[t_exec_lane].store(sequence, std::memory_order_seq_cst);
			const auto* const following = operations.TryPeek();
			m_lane_next[t_exec_lane].store(following != nullptr ? following->sequence : 0u, std::memory_order_release);
			PublishPrefix();
		} else {
			m_executed.Publish(sequence);
		}
		if ((++count & 15u) == 0u) m_executed.Notify();
	}
	m_executed.Notify();
	DiagSetCurrentGuestQueue(-1);
	m_executing_nested = false;
}

// The GPU thread of a pipelined GPU: it owns the renderer and executes the operations in the order the command
// processor thread emitted them. Commands other threads send run before its next operation.
void GuestGpu::ExecutionThread() {
	KYTY_PROFILER_THREAD("Thread_GpuExecute");
	g_gpu_state          = this;
	t_pipeline_execution = true;
	SetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);
	DiagMarkGpuThread();
	if (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {
		Log::WriteToConsoleAndLog(
		    fmt::format("GPU: execution thread assigned to the core of logical processor {}.\n", processor));
	}
	// Waking the command processor costs a fence: publish every operation, but only look for a waiter now and
	// then and before sleeping.
	constexpr uint32_t NotifyInterval = 16;
	uint32_t           unnotified     = 0;
	// [diag] The thread's working time: from the first work after an idle wait to the next idle wait.
	bool       busy = false;
	auto       busy_since  = std::chrono::steady_clock::now();
	auto       diag_last   = busy_since;
	uint64_t   diag_busy_ns = 0;
	const auto begin_busy = [&] {
		if (!busy) {
			busy       = true;
			busy_since = std::chrono::steady_clock::now();
		}
	};
	const auto end_busy = [&] {
		if (!busy) return;
		busy           = false;
		const auto now = std::chrono::steady_clock::now();
		const auto ns  = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - busy_since).count());
		DiagAddGpuThreadWork(ns);
		diag_busy_ns += ns;
		if (now - diag_last > std::chrono::seconds(2)) {
			const double seconds = std::chrono::duration<double>(now - diag_last).count();
			diag_last            = now;
			std::fprintf(stderr,
			             "[diag] pipeline 2s: command processor thread %.0f ms/s in submissions, %llu operations emitted; "
			             "execution thread busy %.0f ms/s, %llu commands from other threads\n",
			             static_cast<double>(g_diag_pipe_cp_ns.exchange(0)) / 1e6 / seconds,
			             static_cast<unsigned long long>(g_diag_pipe_emitted.exchange(0)),
			             static_cast<double>(diag_busy_ns) / 1e6 / seconds,
			             static_cast<unsigned long long>(g_diag_pipe_urgent.exchange(0)));
			diag_busy_ns = 0;
			if (m_resolving) {
				const auto take = [](std::atomic<uint64_t>& value) { return static_cast<unsigned long long>(value.exchange(0)); };
				std::fprintf(stderr,
				             "[diag] resolve by kind 2s: indexed %llu (%llu resolved), auto %llu (%llu), indirect GPU-read %llu "
				             "(%llu), indirect CPU-read %llu packets (%llu draws resolved); draws executed from CPU-read records (any mode) "
				             "%llu\n",
				             take(g_diag_resolve_kind[0]), take(g_diag_resolve_got[0]), take(g_diag_resolve_kind[1]),
				             take(g_diag_resolve_got[1]), take(g_diag_resolve_kind[2]), take(g_diag_resolve_got[2]),
				             take(g_diag_resolve_kind[3]), take(g_diag_resolve_got[3]), take(g_diag_cpu_record_draws));
			}
		}
	};
	uint32_t since_break = 0;
	auto&    operations  = m_resolving ? m_resolved : m_operations;
	// [diag] KYTY_DIAG_IDLE=1: the idle gaps (see g_diag_idle_signal_ns).
	struct IdleDiag {
		uint64_t gaps = 0, total_ns = 0, urgent_ns = 0;
		uint64_t part_ns[5] {};  // signal landing, guest, command processor pick-up, parsing, resolve + wake
		uint64_t place[4] {};    // enqueued inside the gap, enqueued before / taken inside, taken before, taken up again
		uint64_t place_ns[4] {};
		uint64_t length[5] {};   // < 50 us, < 200 us, < 1 ms, < 5 ms, longer
		uint64_t length_ns[5] {};
		uint64_t kind[6] {};
	} idle;
	const bool idle_on     = DiagIdleOn();
	uint64_t   idle_since  = 0, idle_urgent = 0, idle_last = idle_on ? TraceNs() : 0;
	const auto idle_end    = [&](const GpuOperation& operation) {
		const uint64_t t0 = idle_since, t1 = TraceNs();
		idle_since        = 0;
		const bool again  = operation.diag_enqueue_ns == 0;
		const auto pick   = operation.diag_pick_ns;
		const auto enq    = again ? pick : operation.diag_enqueue_ns;
		const auto signal = g_diag_idle_signal_ns.load(std::memory_order_relaxed);
		const auto clamp  = [&](uint64_t value, uint64_t low) { return std::min(std::max(value, low), t1); };
		const auto b1     = clamp(signal > t0 && signal <= enq ? signal : t0, t0);
		const auto b2     = clamp(enq, b1);
		const auto b3     = clamp(pick, b2);
		const auto b4     = clamp(operation.diag_emit_ns, b3);
		idle.gaps++;
		idle.total_ns += t1 - t0;
		idle.urgent_ns += idle_urgent;
		idle_urgent = 0;
		idle.part_ns[0] += b1 - t0;
		idle.part_ns[1] += b2 - b1;
		idle.part_ns[2] += b3 - b2;
		idle.part_ns[3] += b4 - b3;
		idle.part_ns[4] += t1 - b4;
		const auto place = again ? 3u : enq > t0 ? 0u : pick > t0 ? 1u : 2u;
		idle.place[place]++;
		idle.place_ns[place] += t1 - t0;
		const auto us     = (t1 - t0) / 1000u;
		const auto bucket = us < 50u ? 0u : us < 200u ? 1u : us < 1000u ? 2u : us < 5000u ? 3u : 4u;
		idle.length[bucket]++;
		idle.length_ns[bucket] += t1 - t0;
		idle.kind[std::min<uint32_t>(static_cast<uint32_t>(operation.kind), 5u)]++;
		if (t1 - t0 > 1'000'000ull) DiagTraceIdleGap(t1 - t0, t1 - std::min(signal, t1), t1 - std::min(enq, t1));
		if (t1 - idle_last < 2'000'000'000ull) return;
		const double seconds = static_cast<double>(t1 - idle_last) / 1e9;
		idle_last            = t1;
		const auto ms        = [&](uint64_t ns) { return static_cast<double>(ns) / 1e6 / seconds; };
		std::fprintf(stderr,
		             "[diag] exec idle 2s: %llu gaps %.0f ms/s (commands from other threads ran inside for %.0f): until a label "
		             "or interrupt reached the guest %.0f, guest until its submission %.0f, command processor takes it %.0f, "
		             "parses to the first operation %.0f, resolve thread + wake %.0f ms/s | submission enqueued inside the gap "
		             "%llu (%.0f ms/s), enqueued before but taken inside %llu (%.0f), taken before %llu (%.0f), taken up again "
		             "%llu (%.0f) | gaps by length: under 50 us %llu (%.0f ms/s), under 200 us %llu (%.0f), under 1 ms %llu "
		             "(%.0f), under 5 ms %llu (%.0f), longer %llu (%.0f) | first operation: draws %llu, dispatches %llu, other "
		             "%llu | arrived while the command processor waited for the execution thread to run dry: %llu, %.0f ms/s\n",
		             static_cast<unsigned long long>(idle.gaps), ms(idle.total_ns), ms(idle.urgent_ns), ms(idle.part_ns[0]),
		             ms(idle.part_ns[1]), ms(idle.part_ns[2]), ms(idle.part_ns[3]), ms(idle.part_ns[4]),
		             static_cast<unsigned long long>(idle.place[0]), ms(idle.place_ns[0]),
		             static_cast<unsigned long long>(idle.place[1]), ms(idle.place_ns[1]),
		             static_cast<unsigned long long>(idle.place[2]), ms(idle.place_ns[2]),
		             static_cast<unsigned long long>(idle.place[3]), ms(idle.place_ns[3]),
		             static_cast<unsigned long long>(idle.length[0]), ms(idle.length_ns[0]),
		             static_cast<unsigned long long>(idle.length[1]), ms(idle.length_ns[1]),
		             static_cast<unsigned long long>(idle.length[2]), ms(idle.length_ns[2]),
		             static_cast<unsigned long long>(idle.length[3]), ms(idle.length_ns[3]),
		             static_cast<unsigned long long>(idle.length[4]), ms(idle.length_ns[4]),
		             static_cast<unsigned long long>(idle.kind[0] + idle.kind[1] + idle.kind[2]),
		             static_cast<unsigned long long>(idle.kind[3] + idle.kind[4]), static_cast<unsigned long long>(idle.kind[5]),
		             static_cast<unsigned long long>(g_diag_idle_drain_count.exchange(0)), ms(g_diag_idle_drain_ns.exchange(0)));
		idle = {};
	};
	for (;;) {
		if (m_urgent_pending.load(std::memory_order_acquire) != 0) {
			begin_busy();
			const auto urgent_begin = idle_since != 0 ? TraceNs() : uint64_t {0};
			RunUrgentCommands();
			if (idle_since != 0) idle_urgent += TraceNs() - urgent_begin;
		}
		if (m_pending_fast.load(std::memory_order_relaxed) != 0) ServeFastRequests(); // (with its run-time switch)
		auto operation = operations.TryPop();
		if (!operation) {
			m_executed.Notify();
			unnotified = 0;
			end_busy();
			since_break = 0;
			if (idle_on && idle_since == 0) idle_since = TraceNs();
			operation   = operations.Pop();
			if (!operation) {
				if (operations.IsStopped()) {
					break;
				}
				// Interrupted for commands from other threads.
				continue;
			}
		}
		if (idle_since != 0) idle_end(*operation);
		begin_busy();
		// [diag] A thread that never runs out of operations still reports now and then.
		if (++since_break >= 4096u) {
			since_break = 0;
			end_busy();
			begin_busy();
		}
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
		if (++unnotified >= NotifyInterval) {
			m_executed.Notify();
			unnotified = 0;
		}
	}
	m_executed.Notify();
	g_gpu_state = nullptr;
}

// Two execution threads (m_exec2). A lane executes the operations of its guest queues in the order the command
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
			// "handed to the lane", then "handed out", then pushes.)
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
	if (lane == 1u) {
		// The compute lane is the renderer's second guest queue thread: a register binding of its own, and with two
		// command streams its second recorder (command buffer, executor, lookup state, programs).
		g_gpu_thread_role = 1;
		g_gpu_recorder    = m_exec_streams ? 1u : 0u;
	}
	SetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);
	if (m_exec_streams) SetRendererPause(&GuestGpu::PauseRelease, &GuestGpu::PauseAcquire);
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
	uint64_t diag_command_turns = 0, diag_ahead = 0, diag_yields = 0, diag_lock_ns = 0, diag_empty_ns = 0;
	const auto report = [&](uint64_t now) {
		if (now - diag_last < 2'000'000'000ull) return;
		const double seconds = static_cast<double>(now - diag_last) / 1e9;
		diag_last            = now;
		std::fprintf(stderr,
		             "[diag] exec lane %u 2s: %llu operations in %llu turns (%llu ended to let the other lane in), holding the "
		             "renderer %.0f ms/s, waiting for it %.0f ms/s, waiting for an operation of the other lane %.0f ms/s in "
		             "%llu waits, %llu turns for commands of other threads only; %llu operations ran ahead of an older one of "
		             "the other lane; no operation queued %.0f ms/s\n",
		             lane, static_cast<unsigned long long>(diag_ops), static_cast<unsigned long long>(diag_turns),
		             static_cast<unsigned long long>(diag_yields), static_cast<double>(diag_hold_ns) / 1e6 / seconds,
		             static_cast<double>(diag_lock_ns) / 1e6 / seconds, static_cast<double>(diag_wait_ns) / 1e6 / seconds,
		             static_cast<unsigned long long>(diag_waits), static_cast<unsigned long long>(diag_command_turns),
		             static_cast<unsigned long long>(diag_ahead), static_cast<double>(diag_empty_ns) / 1e6 / seconds);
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
			{
				uint64_t at[4];
				for (uint32_t i = 0; i < 4u; ++i) at[i] = g_diag_sync_points[i].exchange(0);
				std::fprintf(stderr,
				             "[diag] sync points 2s: %llu operations that follow a guest synchronisation with the other queue (or are "
				             "host commands) reached a lane; the other lane's command buffer still held unsubmitted work at %llu "
				             "of them (at %llu of those this lane's buffer held work too)\n",
				             static_cast<unsigned long long>(at[0] + at[1] + at[2] + at[3]),
				             static_cast<unsigned long long>(at[1] + at[3]), static_cast<unsigned long long>(at[3]));
			}
		}
		diag_ops = diag_turns = diag_hold_ns = diag_wait_ns = diag_waits = diag_command_turns = diag_ahead = diag_yields = 0;
		diag_lock_ns = diag_empty_ns = 0;
	};
	for (;;) {
		if ((m_urgent_pending.load(std::memory_order_acquire) != 0 || m_pending_fast.load(std::memory_order_relaxed) != 0) &&
		    m_turn.TryLock()) {
			const auto begin = TraceNs();
			if (m_exec_streams) m_renderer.GetCommandScheduler().FlushOtherStream();
			serve();
			// (What the commands recorded does not stay behind in a recorder whose lane may go idle.)
			if (m_exec_streams) m_renderer.GetCommandScheduler().SettleRecorder();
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
			const auto empty_begin = TraceNs();
			next = operations.WaitPeek();
			diag_empty_ns += TraceNs() - empty_begin;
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
		// Two command streams: a lane that takes the renderer settles the order with the other recorder's buffer.
		if (m_exec_streams) m_renderer.GetCommandScheduler().FlushOtherStream();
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
			if (next->sync_point && m_exec_streams) {
				// A guest synchronisation of the two queues: what this lane records from here on comes after the other
				// lane's work up to `after` - which that lane has executed (the wait above), but which may still sit in
				// its command buffer. In the "first" policy the tick order sends that buffer ahead. Ordered by conflict
				// nothing did (shader accesses of the two queues do not conflict; that is left to the game's waits, and
				// this IS the game's wait): the buffer is submitted now.
				auto& scheduler = m_renderer.GetCommandScheduler();
				g_diag_sync_points[scheduler.DiagOpenWork() & 3u].fetch_add(1, std::memory_order_relaxed);
				if (scheduler.OverlapPolicy()) scheduler.Conflict("a guest synchronisation");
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
			if (m_pause_back.load(std::memory_order_relaxed) != 0u) {
				++diag_yields;
				break;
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
		// Two command streams: a lane with nothing more to do leaves no reserved tick or recorded work behind.
		if (m_exec_streams && next == nullptr) m_renderer.GetCommandScheduler().SettleRecorder();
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

// Between the command processor thread and the execution thread: resolves what the draws that come up will need
// (RenderExecutor::ResolveDrawAhead) from their register snapshots, which stay valid until the draws executed,
// and forwards every operation in order.
void GuestGpu::ResolveThread() {
	KYTY_PROFILER_THREAD("Thread_GpuResolve");
	// A set of per-thread state of its own (register bindings, lookup state, executor), apart from the execution
	// lanes': it records nothing, so it has no role or recorder among them.
	g_gpu_resolve_thread = true;
	if (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {
		Log::WriteToConsoleAndLog(
		    fmt::format("GPU: resolve thread assigned to the core of logical processor {}.\n", processor));
	}
	auto& executor = m_renderer.GetRenderExecutor();
	for (;;) {
		auto operation = m_operations.TryPop();
		if (!operation) {
			if (m_exec2) {
				// Out of operations: whatever the lanes saw of the routing while they went idle, the prefix is published
				// once more from the final state before this thread sleeps.
				PublishPrefix();
				m_executed.Notify();
			}
			operation = m_operations.Pop();
			if (!operation) {
				if (m_operations.IsStopped()) {
					break;
				}
				continue;
			}
		}
		const auto& state = operation->state;
		switch (operation->kind) {
			case GpuOperationKind::DrawIndex:
			case GpuOperationKind::DrawAuto: {
				operation->resolved = executor.ResolveDrawAhead(*state.context, *state.user_config, *state.shaders, nullptr);
				const auto kind = operation->kind == GpuOperationKind::DrawIndex ? 0u : 1u;
				g_diag_resolve_kind[kind].fetch_add(1, std::memory_order_relaxed);
				if (operation->resolved != nullptr) g_diag_resolve_got[kind].fetch_add(1, std::memory_order_relaxed);
				break;
			}
			case GpuOperationKind::DrawIndirect: {
				// Resolved for the offsets the GPU-read records give the shaders; draws that read their records on
				// the CPU patch the registers instead and walk themselves.
				const auto&           indirect = operation->draw_indirect;
				ShaderIndirectOffsets offsets;
				if (indirect.args_base != 0 && IndirectDrawOffsets(indirect.registers, offsets) &&
				    (!indirect.indexed || indirect.index_buffer_size != 0)) {
					operation->resolved =
					    executor.ResolveDrawAhead(*state.context, *state.user_config, *state.shaders, &offsets);
					g_diag_resolve_kind[2].fetch_add(1, std::memory_order_relaxed);
					if (operation->resolved != nullptr) g_diag_resolve_got[2].fetch_add(1, std::memory_order_relaxed);
				} else if (indirect.args_base != 0) {
					// The CPU reads the records and patches each draw's offsets into registers: the first draws
					// of the packet are resolved as the execution will see them, from the records as they are
					// now. A record that changes until then changes the user data, and its walk is not used.
					g_diag_resolve_kind[3].fetch_add(1, std::memory_order_relaxed);
					constexpr uint32_t MaxDraws  = 64;
					const auto         readable  = [](uint64_t address, uint64_t size) {
                        return !ShaderRecompiler::IR::SrtWalkerGpuDirty(address) &&
                               !ShaderRecompiler::IR::SrtWalkerGpuDirty(address + size - 1u);
					};
					uint32_t count = indirect.max_count;
					if (indirect.count_addr != nullptr) {
						const auto address = reinterpret_cast<uint64_t>(indirect.count_addr);
						count = readable(address, 4u) ? std::min(uint32_t {*indirect.count_addr}, count) : 0u;
					}
					const auto& registers = indirect.registers;
					const auto  args_addr = indirect.args_base + indirect.data_offset;
					void*       last      = nullptr;
					for (uint32_t i = 0; i < std::min(count, MaxDraws); i++) {
						const auto addr = args_addr + uint64_t {i} * indirect.stride;
						const auto size = indirect.indexed ? sizeof(vk::DrawIndexedIndirectCommand) : sizeof(vk::DrawIndirectCommand);
						if (!readable(addr, size)) break;
						uint32_t vertex_offset = 0, instance_offset = 0, first_index = 0;
						if (indirect.indexed) {
							const auto& args = *reinterpret_cast<const vk::DrawIndexedIndirectCommand*>(addr);
							vertex_offset    = static_cast<uint32_t>(args.vertexOffset);
							instance_offset  = args.firstInstance;
							first_index      = args.firstIndex;
						} else {
							const auto& args = *reinterpret_cast<const vk::DrawIndirectCommand*>(addr);
							vertex_offset    = args.firstVertex;
							instance_offset  = args.firstInstance;
						}
						// As CommandProcessor::PatchIndirectDrawOffsets patches the snapshot for the draw.
						HW::Shader patched = *state.shaders;
						for (const auto& [location, value]: {std::pair {registers.vertex_offset, vertex_offset},
						                                     std::pair {registers.instance_offset, instance_offset},
						                                     std::pair {registers.index_offset, first_index},
						                                     std::pair {registers.draw_index, i}}) {
							if (location != Pm4::SH_NOP) {
								PatchUserSgpr(patched, location, value);
							}
						}
						auto* const resolved = executor.ResolveDrawAhead(*state.context, *state.user_config, patched, nullptr);
						if (resolved == nullptr) break;
						g_diag_resolve_got[3].fetch_add(1, std::memory_order_relaxed);
						if (last == nullptr) {
							operation->resolved = resolved;
						} else {
							RenderExecutor::LinkResolvedDraw(last, resolved);
						}
						last = resolved;
					}
				}
				break;
			}
			default: break;
		}
		if (m_exec2) {
			// "Handed to the lane", then "handed out", THEN the push (PublishPrefix reads them against each other). With
			// "handed out" stored after the push, a lane that executed the operation at once computed its frontier from
			// the old value, published a prefix one operation short and went to sleep: nobody published again, and a
			// command processor that waited for this operation waited for ever (the loading deadlock, 2026-12-26).
			const auto     sequence = operation->sequence;
			const uint32_t lane     = operation->processor != m_gfx_cp.get() ? 1u : 0u;
			m_lane_pushed[lane].store(sequence, std::memory_order_seq_cst);
			m_routed.store(sequence, std::memory_order_seq_cst);
			(lane != 0u ? m_resolved1 : m_resolved).Push(std::move(*operation));
		} else {
			m_resolved.Push(std::move(*operation));
		}
	}
	m_resolved.Stop();
	m_resolved1.Stop();
}

void GuestGpu::StopExecution() {
	m_operations.Stop();
	if (m_resolver.joinable()) {
		m_resolver.join();
	}
	if (m_executor.joinable()) {
		m_executor.join();
	}
	if (m_executor1.joinable()) {
		m_executor1.join();
	}
}

// The command processor thread of a pipelined GPU: takes the guest queues' submissions in turn, as ThreadLoop
// does, and emits their operations. Commands other threads send do not come here (SendCommand).
void GuestGpu::PipelineLoop() {
	for (;;) {
		Submission submission;
		bool       should_stop = false;
		bool       drain       = false;
		{
			Common::LockGuard lock(m_queue_mutex);
			drain = m_submission_count == 0 && !m_stopping;
		}
		if (drain) {
			// The GPU is idle once the execution thread ran every operation too. Only this thread emits
			// operations, so none can follow the wait until it finds work.
			if (DiagIdleOn()) g_diag_idle_drain_begin_ns = TraceNs();
			WaitForExecution();
			if (DiagIdleOn()) g_diag_idle_drain_end_ns = TraceNs();
		}
		drain = false;
		{
			Common::LockGuard lock(m_queue_mutex);
			while (m_submission_count == 0 && !m_stopping) {
				m_processing[0] = false;
				m_idle.SignalAll();
				m_work_available.Wait(&m_queue_mutex);
			}
			if (m_stopping && m_submission_count == 0) {
				m_processing[0] = false;
				m_idle.SignalAll();
				should_stop = true;
			} else {
				int selected_queue = -1;
				for (uint32_t offset = 0; offset < QueueCount; offset++) {
					const auto id = (m_next_queue[0] + offset) % QueueCount;
					if (!m_queues[id].empty() && !m_queues[id].front().blocked) {
						selected_queue = static_cast<int>(id);
						break;
					}
				}
				if (selected_queue < 0) {
					// Every queue waits for guest memory. An operation that has not executed yet may write it:
					// retry once they all executed. Otherwise a completion or the game writes it: retry when
					// something happens (commands from other threads signal), at the latest after 100 ms.
					drain = m_executed.Load() < m_emitted;
					if (!drain) {
						m_processing[0] = false;
						m_idle.SignalAll();
						m_work_available.WaitFor(&m_queue_mutex, 100);
					}
					for (auto& queue: m_queues) {
						if (!queue.empty()) {
							queue.front().blocked = false;
						}
					}
					if (!drain) continue;
				} else {
					auto& queue = m_queues[static_cast<uint32_t>(selected_queue)];
					submission  = std::move(queue.front());
					queue.pop_front();
					m_submission_count--;
					m_next_queue[0] = (static_cast<uint32_t>(selected_queue) + 1) % QueueCount;
					m_processing[0] = true;
				}
			}
		}
		if (drain) {
			WaitForExecution();
			continue;
		}
		if (should_stop) {
			m_gfx_cp->BufferWait();
			StopExecution();
			g_cp_gpu = nullptr;
			return;
		}

		if (DiagIdleOn()) {
			g_diag_idle_cur_enqueue_ns = submission.diag_enqueue_ns;
			g_diag_idle_cur_pick_ns    = TraceNs();
			if (const auto enqueued = submission.diag_enqueue_ns;
			    enqueued > g_diag_idle_drain_begin_ns && enqueued < g_diag_idle_drain_end_ns) {
				g_diag_idle_drain_count.fetch_add(1, std::memory_order_relaxed);
				g_diag_idle_drain_ns.fetch_add(g_diag_idle_drain_end_ns - enqueued, std::memory_order_relaxed);
			}
		}
		const bool     trace       = TraceOn();
		const uint64_t trace_start = trace ? TraceNs() : 0;
		const uint32_t trace_unit  = trace ? g_trace_unit.fetch_add(1, std::memory_order_relaxed) + 1 : 0u;
		if (trace) {
			g_trace_block_kind    = 0;
			g_trace_block_addr    = 0;
			g_trace_cp_blocked_ns = 0;
		}
		const auto start    = std::chrono::steady_clock::now();
		const bool complete = submission.queue_id == 0 ? ProcessGraphicsQueue(this, submission)
		                                               : ProcessComputeQueue(this, submission);
		if (trace)
			TraceLine(fmt::format("P {} {} {} {} {} {} {} {} {} {} {:x}", trace_unit, submission.diag_id, submission.queue_id,
			                      static_cast<int>(submission.type), submission.diag_enqueue_ns, trace_start, TraceNs(),
			                      g_trace_cp_blocked_ns, complete ? 'C' : 'B',
			                      complete ? 0u : std::max(g_trace_block_kind, 1u) + (g_trace_block_kind == 0u ? 4u : 0u),
			                      g_trace_block_addr));
		g_diag_pipe_cp_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                                std::chrono::steady_clock::now() - start).count()),
		                            std::memory_order_relaxed);

		Common::LockGuard lock(m_queue_mutex);
		if (!complete) {
			submission.blocked = true;
			if (DiagIdleOn()) submission.diag_enqueue_ns = 0; // [diag] taken up again later
			m_queues[submission.queue_id].push_front(std::move(submission));
			m_submission_count++;
		} else {
			for (auto& queue: m_queues) {
				if (!queue.empty()) {
					queue.front().blocked = false;
				}
			}
		}
		// Stays processing until the operations executed: see the idle check above.
	}
}

bool GuestGpu::IsCommandProcessorThread() noexcept {
	return g_cp_gpu != nullptr;
}

bool GuestGpu::IsGpuThread() noexcept {
	return g_gpu_state != nullptr;
}

} // namespace Libs::Graphics
