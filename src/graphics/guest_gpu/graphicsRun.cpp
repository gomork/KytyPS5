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
	// Staged pipeline, last stage: Vulkan recording and submission on a thread of their own (start-up
	// switch; first version: not with the thread split, and not with the compute-only queue lane).
	if (std::filesystem::exists("C:/Dev/kyty_recordthread_on")) {
		if (m_split || std::filesystem::exists("C:/Dev/kyty_asyncqueue_on")) {
			std::fprintf(stderr, "[record] recording thread NOT started: the thread split or the compute-only queue lane is on\n");
		} else {
			std::fprintf(stderr, "[record] recording thread ON: commands are recorded into a stream, replayed and submitted "
			                     "by a thread of their own\n");
			renderer.GetCommandScheduler().EnableRecordingThread();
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
		on      = std::filesystem::exists("C:/Dev/kyty_threadsplit_pause");
	}
	return on;
}
} // namespace

bool GuestGpu::PauseRelease() {
	auto* gpu = g_gpu_state;
	if (gpu == nullptr || !gpu->m_split || !PauseOn()) return false;
	t_pause_begin = std::chrono::steady_clock::now();
	gpu->m_turn.Unlock();
	return true;
}

void GuestGpu::PauseAcquire() {
	auto* gpu = g_gpu_state;
	gpu->m_turn.Lock();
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
	m_num_instances                    = 1;
	m_num_instances_addr               = 0;
	m_predicate_skip                   = false;
	m_draw_indirect_args_base_addr     = 0;
	m_dispatch_indirect_args_base_addr = 0;
}

// Pops a pushed context, then resets the register state the operation bits name.
void CommandProcessor::ResetQueue(uint32_t op) {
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

void CommandProcessor::BufferInit() {
	m_draws = 0;
	GetScheduler().Begin(m_ctx, m_ucfg, m_sh_ctx);
}

void DiagEmptyFlushes(); // commandScheduler.cpp

void CommandProcessor::BufferFlush() {
	// The end of a guest submission. A command buffer that recorded nothing is not submitted.
	GetScheduler().FlushIfRecorded();
	DiagEmptyFlushes();
	// The occlusion counters reach a guest that polls them without waiting for a later fence.
	m_renderer.GetOcclusionQueries().Publish();
}

void CommandProcessor::BufferWait() {
	BufferInit();
	GetScheduler().Finish();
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

template <typename T>
T ReadLabel(const T* addr) {
	T value = *addr;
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
		TraceLine(fmt::format("R {} {:x} {} {}", DiagCurrentGuestQueue(), reinterpret_cast<uint64_t>(addr), TraceNs(),
		                      TestWaitRegMemValue(ReadLabel(addr), ref, mask, func) ? 1 : 0));
	if (TestWaitRegMemValue(ReadLabel(addr), ref, mask, func)) {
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
	const auto value = Sync::ReadReferenceClock();
	std::memcpy(reinterpret_cast<void*>(dst_address), &value, num_bytes);
	static std::atomic<uint32_t> clock_log_count {0};
	if (clock_log_count.fetch_add(1) < 64) {
		LOGF("\t copy_data reference clock: dst=0x%016" PRIx64 " value=0x%016" PRIx64
		     " size=%u\n",
		     dst_address, value, num_bytes);
	}
}

void CommandProcessor::GetLodStats(volatile uint32_t* dst, uint32_t size, bool reset) {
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
	auto& buffer_cache = m_renderer.GetBufferCache();
	if (src_sel == 2) {
		buffer_cache.FillBuffer(
		    dst_address_or_offset, num_bytes,
		    static_cast<uint32_t>(src_address_or_offset_or_immediate & 0xffffffffu), dst_gds);
		return;
	}
	bool src_gds = false;
	if (!decode_gds(src_sel, src_gds)) {
		EXIT("unsupported dmaData source selector 0x%02" PRIx8 "\n", src_sel);
	}
	if (src_gds && dst_gds) {
		EXIT("unsupported dmaData GDS-to-GDS copy\n");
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
	while (m_processing[0] || m_processing[1] || !m_commands.empty() || m_submission_count != 0) {
		m_idle.Wait(&m_queue_mutex);
	}
}

void GuestGpu::ThreadRun(void* data) {
	auto* gpu = static_cast<GuestGpu*>(data);
	EXIT_IF(gpu == nullptr);
	KYTY_PROFILER_THREAD("Thread_Gpu");
	g_gpu_state = gpu;
	SetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);
	SetRendererPause(&GuestGpu::PauseRelease, &GuestGpu::PauseAcquire);
	DiagMarkGpuThread();
	if (const auto processor = Common::Thread::ReserveCoreForCurrentThread(); processor >= 0) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "GPU: command processor assigned to the core of logical processor {}.\n", processor));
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
			m_renderer.RunGarbageCollector();
			cp.BufferFlush();
			cp.Reset();
			// Like completion labels, the point has executed once the CP has submitted every
			// packet before it, without waiting for the host GPU.
			m_suspend_point_ready.release();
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
	uint32_t       num_instances                    = 1;
	uint64_t       num_instances_addr               = 0;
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
	saved.num_instances_addr               = m_num_instances_addr;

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
	m_num_instances_addr               = saved.num_instances_addr;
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
		if (m_scan_end == nullptr && ScanDrawOp(opcode) && !debug_dump && PipelineCache::DrawPrewalkEnabled()) {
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
			m_renderer.GetBufferCache().EndDrawWindow();
		}
		g_diag_cb_opcode = opcode;
		g_diag_cb_op     = "";
		CommandBufferNotePacket(opcode);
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

	m_num_instances      = num_instances;
	m_num_instances_addr = 0;
}

uint32_t CommandProcessor::NumInstances() {
	if (m_num_instances_addr != 0) {
		m_num_instances      = *reinterpret_cast<const uint32_t*>(m_num_instances_addr);
		m_num_instances_addr = 0;
	}
	return m_num_instances;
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
			m_renderer.GetOcclusionQueries().Publish();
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
	CountDraw();
	args.index_type_and_size = m_index_type_and_size;
	if (args.instance_count == 0) {
		args.instance_count = NumInstances();
	}
	m_renderer.GetRenderExecutor().DrawIndex(CurrentBuffer(), args);
}

const void* CommandProcessor::IndexAddress(uint32_t first_index) const {
	uint64_t index_size = 0;
	switch (m_index_type_and_size) {
		case 0: index_size = 2; break;
		case 1: index_size = 4; break;
		case 2: index_size = 1; break;
		default: EXIT("unknown index_type_and_size: %u\n", m_index_type_and_size);
	}
	return reinterpret_cast<const void*>(m_index_base_addr + first_index * index_size);
}

void CommandProcessor::DrawIndexOffset(uint32_t index_offset, uint32_t index_count) {
	DrawIndex({.index_count = index_count, .index_addr = IndexAddress(index_offset)});
}

static void PatchIndirectDrawOffsets(CommandProcessor& cp, IndirectDrawRegisters registers,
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
	CountDraw();
	EXIT_NOT_IMPLEMENTED((draw_initiator & ~0x20u) != (indexed ? 0u : 2u));
	EXIT_NOT_IMPLEMENTED(m_draw_indirect_args_base_addr == 0);
	// The guest records match Vulkan's indirect commands byte for byte.
	EXIT_NOT_IMPLEMENTED((stride_in_bytes & 3u) != 0 ||
	                     stride_in_bytes < (indexed ? sizeof(vk::DrawIndexedIndirectCommand)
	                                                : sizeof(vk::DrawIndirectCommand)));

	const auto draw_count = count_addr == nullptr
	                            ? max_count_or_count
	                            : std::min(uint32_t {*count_addr}, max_count_or_count);
	if (draw_count == 0) {
		return;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, draw_count);

	auto&      executor  = m_renderer.GetRenderExecutor();
	const auto args_addr = m_draw_indirect_args_base_addr + data_offset;
	// NUM_INSTANCES keeps the last draw's instance count.
	m_num_instances_addr = args_addr + static_cast<uint64_t>(draw_count - 1) * stride_in_bytes +
	                       offsetof(vk::DrawIndirectCommand, instanceCount);
	// The GPU reads the records if the shaders allow; the VS prolog removes Vulkan's bases
	// from the index VGPRs and copies them only to the user SGPRs the packet patches.
	DrawIndirectArgs records {args_addr, draw_count, stride_in_bytes};
	if (IndirectDrawOffsets(registers, records.offsets)) {
		if (!indexed && executor.DrawAuto(CurrentBuffer(), {.indirect = records})) {
			return;
		}
		if (indexed && m_index_buffer_size != 0 &&
		    executor.DrawIndex(CurrentBuffer(), {.index_count         = m_index_buffer_size,
		                                         .index_addr          = IndexAddress(0),
		                                         .index_type_and_size = m_index_type_and_size,
		                                         .indirect            = records})) {
			return;
		}
	}

	const uint32_t max_indices = m_index_buffer_size != 0 ? m_index_buffer_size : UINT32_MAX;
	for (uint32_t i = 0; i < draw_count; i++) {
		const auto addr = args_addr + static_cast<uint64_t>(i) * stride_in_bytes;
		if (!indexed) {
			const auto& args = *reinterpret_cast<const vk::DrawIndirectCommand*>(addr);
			PatchIndirectDrawOffsets(*this, registers, args.firstVertex, args.firstInstance, 0, i);
			executor.DrawAuto(CurrentBuffer(), {.vertex_count   = args.vertexCount,
			                                    .instance_count = args.instanceCount,
			                                    .first_vertex   = args.firstVertex,
			                                    .first_instance = args.firstInstance,
			                                    .offset_source  = DrawOffsetSource::IndirectArgs});
			continue;
		}

		const auto& args = *reinterpret_cast<const vk::DrawIndexedIndirectCommand*>(addr);
		PatchIndirectDrawOffsets(*this, registers, static_cast<uint32_t>(args.vertexOffset),
		                         args.firstInstance, args.firstIndex, i);
		executor.DrawIndex(CurrentBuffer(), {.index_count = std::min(args.indexCount, max_indices),
		                                     .index_addr  = IndexAddress(args.firstIndex),
		                                     .instance_count      = args.instanceCount,
		                                     .index_type_and_size = m_index_type_and_size,
		                                     .base_vertex         = args.vertexOffset,
		                                     .first_instance      = args.firstInstance,
		                                     .offset_source = DrawOffsetSource::IndirectArgs});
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
	if (DispatchSizeAbsurd(thread_group_x, thread_group_y, thread_group_z, mode)) {
		static uint32_t logged = 0;
		if (logged++ < 32u)
			std::fprintf(stderr, "[diag] SKIPPED absurd dispatch (%u, %u, %u) mode 0x%x cs 0x%llx\n", thread_group_x,
			             thread_group_y, thread_group_z, mode,
			             static_cast<unsigned long long>(m_sh_ctx.GetCs().cs_regs.data_addr));
		return;
	}
	m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	ShaderRecompiler::IR::SrtWalkerArmYield(QueueYieldPossible());
	m_renderer.GetRenderExecutor().DispatchDirect(CurrentBuffer(), thread_group_x, thread_group_y,
	                                              thread_group_z, mode, IsAsyncComputeQueue());
	YieldAfterDispatch();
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
	m_renderer.GetRenderExecutor().ProcessPssr(CurrentBuffer(), request);
}

void CommandProcessor::DispatchIndirect(uint64_t args_addr, uint32_t mode) {
	EXIT_NOT_IMPLEMENTED(args_addr == 0 || (args_addr & 3u) != 0);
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
		DispatchDirect(args.x, args.y, args.z, mode);
		return;
	}
	m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	ShaderRecompiler::IR::SrtWalkerArmYield(QueueYieldPossible());
	m_renderer.GetRenderExecutor().DispatchIndirect(CurrentBuffer(), args_addr, mode,
	                                                IsAsyncComputeQueue());
	YieldAfterDispatch();
}

void CommandProcessor::DrawIndexAuto(DrawAutoArgs args) {
	if (m_scan) {
		m_renderer.GetRenderExecutor().ScanDraw(CurrentBuffer(), {});
		return;
	}
	CountDraw();
	if (args.instance_count == 0) {
		args.instance_count = NumInstances();
	}
	m_renderer.GetRenderExecutor().DrawAuto(CurrentBuffer(), args);
}

void CommandProcessor::WaitFlipDone(const uint64_t* label) {
	BufferFlush();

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
	const bool interrupt = (interrupt_selector != 0 && interrupt_selector != 3);
	// kSendIntCtx has no label, and kOnly writes none on graphics queues.
	if (address == nullptr || interrupt_selector == 4 ||
	    (interrupt_selector == 1 && !IsAsyncComputeQueue())) {
		data_sel = 0;
	}
	// A GL2 writeback makes GPU writes CPU-visible even without a signal.
	if (gl2_writeback) {
		WriteBackImages();
	}
	if (data_sel == 0 && !interrupt) {
		return;
	}

	// Dumped occlusion counters are written before any end-of-pipe signal reaches the guest.
	m_renderer.GetOcclusionQueries().Publish();

	// Honest labels (docs/readback-redesign.md): the label, and then the interrupt, reach the guest
	// once the work in front of it completed and its GPU-written results are published.
	if ((data_sel == 1 || data_sel == 2 || data_sel == 3) &&
	    (BufferCache::HonestLabelsEnabled() || g_queued_labels.contains(reinterpret_cast<uint64_t>(address)))) {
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
			g_queued_labels[vaddr] = {value, size, serial};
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
					    std::memcpy(reinterpret_cast<void*>(vaddr), &written, size);
					    if (TraceOn()) TraceLine(fmt::format("W {:x} {}", vaddr, TraceNs()));
					    if (const auto found = g_queued_labels.find(vaddr);
					        found != g_queued_labels.end() && found->second.serial == serial) {
						    g_queued_labels.erase(found);
					    }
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
		if (!GuestRange {vaddr, size}.Valid() || !buffers.IsRegionGpuModified(vaddr, size) ||
		    buffers.HasGpuDirtyBytes(vaddr, size) ||
		    !LibKernel::Memory::TryWriteBacking(vaddr, value, size)) {
			std::memcpy(address, value, size);
		} else {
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
				    });
			    });
			return;
		}
		GetScheduler().DeferLabelOperation(
		    [&renderer = m_renderer, event_id = m_interrupt_event_id, interrupt_context_id] {
			    renderer.TriggerInterrupt(event_id, interrupt_context_id);
		    });
	}
}

void CommandProcessor::WriteBackImages() {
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

	const auto valid_cache_event_index = event_index == 0x00000000 || event_index == 0x00000007;
	// Partial flushes and cache writebacks only order GPU work, which the renderer's resource
	// barriers already order.
	switch (event_type) {
		// CsPartialFlush: what follows sees what the compute dispatches before it wrote. They are
		// batched without barriers (ComputeBatchDispatch), so this is where the guest's sync lands.
		case 0x00000007:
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
	m_renderer.GetOcclusionQueries().Publish();
	m_renderer.GetPipelineCache().DiagFrameEnd();

	auto& command = CurrentBuffer();
	auto  request = Sync::PrepareVideoOutFlip(command, handle, index, flip_mode, flip_arg);
	GetScheduler().DeferPriorityOperation(
	    [&renderer = m_renderer, request] { renderer.GetVideoOut().CompleteFlip(request); });
	GetScheduler().Flush();
}

void CommandProcessor::PrepareCpuFlip(uint64_t request_id) {
	auto& command = CurrentBuffer();
	m_renderer.GetVideoOut().PrepareFlip(request_id, command);
	GetScheduler().DeferPriorityOperation(
	    [this, request_id] { m_renderer.GetVideoOut().CompleteFlip(request_id); });
	GetScheduler().Flush();
}

bool GuestGpu::IsGpuThread() noexcept {
	return g_gpu_state != nullptr;
}

} // namespace Libs::Graphics
