#include "graphics/host_gpu/renderer/commandScheduler.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/sync.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <vector>
#include <cstring>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vk_mem_alloc.h>

namespace Libs::Graphics {

static thread_local CommandScheduler* g_deferred_callback_scheduler = nullptr;

uint64_t PresentedFramesTotal(); // swapchain.cpp

namespace {
// [diag] Frame breakdown: GPU busy time from timestamps at the start and end of every command buffer
// (the union of their intervals, so overlap counts once), with the GPU thread's split into idle,
// working and waiting on the GPU; "[diag] frame breakdown 2s". Off with KYTY_DIAG_FRAME=0.
struct DiagFrame {
	vk::Device                                    device;
	vk::QueryPool                                 pool;
	double                                        period_ns = 1.0;
	static constexpr uint32_t                     Slots     = 4096;
	uint32_t                                      next      = 0;
	std::deque<uint32_t>                          pending;
	std::unordered_map<VkCommandBuffer, uint32_t> open;
	uint64_t                                      last_end      = 0;
	double                                        busy_ms       = 0.0;
	double                                        max_buffer_ms = 0.0;
	uint64_t                                      buffers       = 0;
	uint64_t                                      submits       = 0;
	uint64_t                                      frames0       = 0;
	std::chrono::steady_clock::time_point         last          = std::chrono::steady_clock::now();
};
std::mutex            g_frame_mutex;
DiagFrame*            g_frame         = nullptr;
thread_local bool     g_is_gpu_thread = false;
std::atomic<uint64_t> g_gpu_thread_work_ns {0};
std::atomic<uint64_t> g_gpu_thread_wait_ns {0};

bool DiagFrameOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DIAG_FRAME");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

void DiagFrameCollect(DiagFrame& f, bool all) {
	while (!f.pending.empty()) {
		const auto              slot = f.pending.front();
		std::array<uint64_t, 4> data {}; // begin, availability, end, availability
		const auto result = f.device.getQueryPoolResults(f.pool, slot * 2u, 2u, sizeof(data), data.data(),
		                                                 2u * sizeof(uint64_t),
		                                                 vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
		const bool ready = (result == vk::Result::eSuccess || result == vk::Result::eNotReady) && data[1] != 0u &&
		                   data[3] != 0u;
		if (!ready && !all) break;
		f.pending.pop_front();
		if (!ready || data[2] < data[0]) continue;
		const auto begin = std::max(data[0], f.last_end);
		if (data[2] > begin) f.busy_ms += static_cast<double>(data[2] - begin) * f.period_ns / 1e6;
		f.max_buffer_ms = std::max(f.max_buffer_ms, static_cast<double>(data[2] - data[0]) * f.period_ns / 1e6);
		f.last_end      = std::max(f.last_end, data[2]);
		f.buffers++;
	}
}

// Epoch of shader clocks. Shaders' S_MEMREALTIME reads the host GPU's device clock (100 MHz), while
// RELEASE_MEM/COPY_DATA reference-clock values come from the CPU clock; their epochs differ, so a
// deadline the game derives from a CPU-side timestamp looked far in the future to a shader (Wolverine's
// frame pacer CS 0x46a9dd4051711346 then spun its whole cap, 8-33 ms per frame). Moving the reference
// clock to the GPU epoch instead stalled the level load (CPU-side code relates it to CPU time), so
// shaders add the offset (shader data, Bindings::clock_offset_dword). Every
// command buffer starts with a timestamp; the reference clock just before its submission minus that
// timestamp is a lower bound of (reference - GPU clock), within microseconds when the GPU was idle. The
// offset is the maximum over the last 30 s, which follows drift. KYTY_CLOCK_SYNC=0 turns it off.
struct ClockSync {
	vk::Device                                    device;
	vk::QueryPool                                 pool;
	double                                        ticks_per_timestamp = 1.0; // 100 MHz ticks per GPU tick
	static constexpr uint32_t                     Slots               = 256;
	uint32_t                                      next                = 0;
	struct Pending {
		uint32_t                   slot = 0;
		uint64_t                   host = 0; // host reference clock at submission
		uint64_t                   tick = 0; // timeline tick of the submission
		const MasterSemaphore*     master = nullptr;
	};
	std::deque<Pending>                           pending;
	std::unordered_map<VkCommandBuffer, uint32_t> open;
	static constexpr uint32_t                     Windows = 15; // of 2 s
	std::array<int64_t, Windows>                  window_max {};
	std::array<bool, Windows>                     window_set {};
	uint32_t                                      window  = 0;
	std::chrono::steady_clock::time_point         started = std::chrono::steady_clock::now();
	bool                                          logged  = false;
	int64_t                                       last_gpu = 0; // newest timestamp accepted
};
std::mutex g_clock_mutex;
ClockSync* g_clock = nullptr;

bool ClockSyncOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_CLOCK_SYNC");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

void ClockSyncCollect(ClockSync& c) {
	bool changed = false;
	while (!c.pending.empty()) {
		const auto [slot, host, tick, master] = c.pending.front();
		// Before its submission completes, the slot may still hold its previous use's timestamp.
		if (!master->IsFree(tick)) break;
		std::array<uint64_t, 2> data {}; // timestamp, availability
		const auto result = c.device.getQueryPoolResults(c.pool, slot, 1u, sizeof(data), data.data(), sizeof(data),
		                                                 vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
		if ((result != vk::Result::eSuccess && result != vk::Result::eNotReady) || data[1] == 0u) break;
		c.pending.pop_front();
		const auto gpu    = static_cast<int64_t>(static_cast<double>(data[0]) * c.ticks_per_timestamp);
		const auto sample = static_cast<int64_t>(host) - gpu;
		// Buffers run in submission order, so timestamps only grow; an older value is a recycled slot read
		// before its reset ran. A sample over 1 s from the calibration is not drift either.
		if (gpu <= c.last_gpu || std::llabs(sample - Sync::ShaderClockOffset()) > 100'000'000) continue;
		c.last_gpu = gpu;
		const auto now    = std::chrono::steady_clock::now();
		const auto window =
		    static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(now - c.started).count() / 2);
		while (c.window != window) {
			c.window++;
			c.window_set[c.window % ClockSync::Windows] = false;
		}
		auto& window_max = c.window_max[window % ClockSync::Windows];
		auto& window_set = c.window_set[window % ClockSync::Windows];
		if (!window_set || sample > window_max) {
			window_max = sample;
			window_set = true;
			changed    = true;
		}
	}
	if (!changed) return;
	// Only once the window ring is full: before that the calibration (ClockSyncCalibrate) stands.
	if (c.window + 1u < ClockSync::Windows) return;
	int64_t offset = INT64_MIN;
	for (uint32_t i = 0; i < ClockSync::Windows; ++i)
		if (c.window_set[i]) offset = std::max(offset, c.window_max[i]);
	const auto previous = Sync::ShaderClockOffset();
	Sync::SetShaderClockOffset(offset);
	if (!c.logged || std::llabs(offset - previous) > 100'000) {
		c.logged = true;
		std::fprintf(stderr, "[clock] reference clock offset now %lld ticks (%+.3f ms)\n", static_cast<long long>(offset),
		             static_cast<double>(offset - previous) / 1e5);
	}
}

void ClockSyncBegin(GraphicContext& graphics, vk::CommandBuffer buffer) {
	if (!ClockSyncOn()) return;
	std::lock_guard lock(g_clock_mutex);
	if (g_clock == nullptr) {
		const auto& limits = graphics.GetPhysicalDeviceProperties().limits;
		auto*       c      = new ClockSync;
		c->device          = graphics.device;
		// timestampPeriod nanoseconds per GPU tick; the reference clock ticks every 10 ns.
		c->ticks_per_timestamp = static_cast<double>(limits.timestampPeriod) / 10.0;
		vk::QueryPoolCreateInfo info {};
		info.queryType  = vk::QueryType::eTimestamp;
		info.queryCount = ClockSync::Slots;
		if (c->device.createQueryPool(&info, nullptr, &c->pool) != vk::Result::eSuccess) {
			delete c;
			return;
		}
		g_clock = c;
	}
	auto& c = *g_clock;
	ClockSyncCollect(c);
	if (c.pending.size() + c.open.size() >= ClockSync::Slots - 1u) return; // GPU far behind: skip this one
	const auto slot = c.next++ % ClockSync::Slots;
	buffer.resetQueryPool(c.pool, slot, 1u);
	buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, c.pool, slot);
	c.open[static_cast<VkCommandBuffer>(buffer)] = slot;
}

// Right before vkQueueSubmit (under the queue lock).
void ClockSyncSubmit(vk::CommandBuffer buffer, const MasterSemaphore& master, uint64_t tick) {
	if (!ClockSyncOn()) return;
	std::lock_guard lock(g_clock_mutex);
	if (g_clock == nullptr) return;
	auto& c  = *g_clock;
	auto  it = c.open.find(static_cast<VkCommandBuffer>(buffer));
	if (it == c.open.end()) return;
	c.pending.push_back({it->second, Sync::ReadHostReferenceClock(), tick, &master});
	c.open.erase(it);
}

// Measured once before the guest sees any reference-clock value, so the clock never jumps: a few
// one-time command buffers that only write a timestamp, each bracketed by host reference-clock reads.
// The narrowest bracket gives the offset to within its width (microseconds on an idle GPU).
void ClockSyncCalibrate(GraphicContext& graphics) {
	if (!ClockSyncOn()) return;
	const auto device = graphics.device;
	vk::CommandPoolCreateInfo pool_info {};
	pool_info.queueFamilyIndex = graphics.queue_family;
	vk::CommandPool pool;
	if (device.createCommandPool(&pool_info, nullptr, &pool) != vk::Result::eSuccess) return;
	vk::QueryPoolCreateInfo query_info {};
	query_info.queryType  = vk::QueryType::eTimestamp;
	query_info.queryCount = 1;
	vk::QueryPool queries;
	if (device.createQueryPool(&query_info, nullptr, &queries) != vk::Result::eSuccess) {
		device.destroyCommandPool(pool);
		return;
	}
	vk::CommandBufferAllocateInfo alloc {};
	alloc.commandPool        = pool;
	alloc.level              = vk::CommandBufferLevel::ePrimary;
	alloc.commandBufferCount = 1;
	vk::CommandBuffer buffer;
	vk::Fence         fence;
	vk::FenceCreateInfo fence_info {};
	const double ticks_per_timestamp = static_cast<double>(graphics.GetPhysicalDeviceProperties().limits.timestampPeriod) / 10.0;
	bool         have  = false;
	int64_t      best  = 0;
	uint64_t     width = UINT64_MAX;
	if (device.allocateCommandBuffers(&alloc, &buffer) == vk::Result::eSuccess &&
	    device.createFence(&fence_info, nullptr, &fence) == vk::Result::eSuccess) {
		for (int attempt = 0; attempt < 8; ++attempt) {
			vk::CommandBufferBeginInfo begin {};
			begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
			if (buffer.begin(&begin) != vk::Result::eSuccess) break;
			buffer.resetQueryPool(queries, 0, 1);
			buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, queries, 0);
			if (buffer.end() != vk::Result::eSuccess) break;
			vk::SubmitInfo submit {};
			submit.commandBufferCount = 1;
			submit.pCommandBuffers    = &buffer;
			uint64_t before = 0;
			{
				Common::LockGuard lock(graphics.queue_mutex);
				before = Sync::ReadHostReferenceClock();
				if (graphics.queue.submit(1, &submit, fence) != vk::Result::eSuccess) break;
			}
			if (device.waitForFences(1, &fence, VK_TRUE, 1'000'000'000ull) != vk::Result::eSuccess) break;
			const auto after = Sync::ReadHostReferenceClock();
			std::array<uint64_t, 2> data {};
			if (device.getQueryPoolResults(queries, 0, 1, sizeof(data), data.data(), sizeof(data),
			                               vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability) ==
			        vk::Result::eSuccess && data[1] != 0u && after - before < width) {
				const auto gpu = static_cast<int64_t>(static_cast<double>(data[0]) * ticks_per_timestamp);
				width          = after - before;
				// The timestamp lies within [before, after]: the midpoint errs by at most half the width.
				best = static_cast<int64_t>(before + (after - before) / 2u) - gpu;
				have = true;
			}
			(void)device.resetFences(1, &fence);
			(void)device.resetCommandPool(pool, {});
		}
	}
	if (fence) device.destroyFence(fence);
	device.destroyQueryPool(queries);
	device.destroyCommandPool(pool);
	if (!have) return;
	Sync::SetShaderClockOffset(best);
	std::fprintf(stderr, "[clock] calibrated: reference clock minus GPU device clock %lld ticks (%.3f s), +-%.1f us\n",
	             static_cast<long long>(best), static_cast<double>(best) / 1e8, static_cast<double>(width) / 200.0);
}

void DiagFrameBegin(GraphicContext& graphics, vk::CommandBuffer buffer) {
	if (!DiagFrameOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr) {
		auto* f      = new DiagFrame;
		f->device    = graphics.device;
		f->period_ns = graphics.GetPhysicalDeviceProperties().limits.timestampPeriod;
		vk::QueryPoolCreateInfo info {};
		info.queryType  = vk::QueryType::eTimestamp;
		info.queryCount = DiagFrame::Slots * 2u;
		if (f->device.createQueryPool(&info, nullptr, &f->pool) != vk::Result::eSuccess) {
			delete f;
			return;
		}
		f->frames0 = PresentedFramesTotal();
		g_frame    = f;
	}
	auto& f = *g_frame;
	if (f.pending.size() + f.open.size() >= DiagFrame::Slots - 1u) DiagFrameCollect(f, true);
	const auto slot = f.next++ % DiagFrame::Slots;
	buffer.resetQueryPool(f.pool, slot * 2u, 2u);
	buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eNone, f.pool, slot * 2u);
	f.open[static_cast<VkCommandBuffer>(buffer)] = slot;
}

void DiagFrameEnd(vk::CommandBuffer buffer) {
	if (!DiagFrameOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr) return;
	auto& f  = *g_frame;
	auto  it = f.open.find(static_cast<VkCommandBuffer>(buffer));
	if (it == f.open.end()) return;
	buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, f.pool, it->second * 2u + 1u);
	f.pending.push_back(it->second);
	f.open.erase(it);
	f.submits++;
	DiagFrameCollect(f, false);
	const auto now = std::chrono::steady_clock::now();
	if (now - f.last < std::chrono::seconds(2)) return;
	const double seconds = std::chrono::duration<double>(now - f.last).count();
	const auto   frames  = PresentedFramesTotal();
	const double work    = static_cast<double>(g_gpu_thread_work_ns.exchange(0)) / 1e6;
	const double wait    = static_cast<double>(g_gpu_thread_wait_ns.exchange(0)) / 1e6;
	std::fprintf(stderr,
	             "[diag] frame breakdown 2s: %.1f fps; GPU busy %.0f ms/s (%llu buffers done of %llu submitted, longest "
	             "%.1f ms); GPU thread working %.0f ms/s of which waiting on the GPU %.0f ms/s, idle %.0f ms/s\n",
	             static_cast<double>(frames - f.frames0) / seconds, f.busy_ms / seconds,
	             static_cast<unsigned long long>(f.buffers), static_cast<unsigned long long>(f.submits),
	             f.max_buffer_ms, work / seconds, wait / seconds, std::max(0.0, 1000.0 - work / seconds));
	f.frames0       = frames;
	f.busy_ms       = 0.0;
	f.max_buffer_ms = 0.0;
	f.buffers       = 0;
	f.submits       = 0;
	f.last          = now;
}
} // namespace

void DiagMarkGpuThread() {
	g_is_gpu_thread = true;
}

void DiagAddGpuThreadWork(uint64_t ns) {
	g_gpu_thread_work_ns.fetch_add(ns, std::memory_order_relaxed);
}

void DiagAddGpuThreadWait(uint64_t ns) {
	if (g_is_gpu_thread) g_gpu_thread_wait_ns.fetch_add(ns, std::memory_order_relaxed);
}

CommandScheduler::CommandPool::CommandPool(GraphicContext& graphics, MasterSemaphore& master)
    : m_graphics(graphics), m_master(master) {
	EXIT_IF(graphics.queue_family == static_cast<uint32_t>(-1));
	vk::CommandPoolCreateInfo create {};
	create.queueFamilyIndex = graphics.queue_family;
	create.flags            = vk::CommandPoolCreateFlagBits::eTransient |
	                          vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
	const auto result       = graphics.device.createCommandPool(&create, nullptr, &m_pool);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_pool == nullptr);
}

CommandScheduler::CommandPool::~CommandPool() {
	m_graphics.device.destroyCommandPool(m_pool, nullptr);
}

size_t CommandScheduler::CommandPool::Grow() {
	const auto first = m_ticks.size();
	m_ticks.resize(first + GrowStep);
	m_buffers.resize(first + GrowStep);

	vk::CommandBufferAllocateInfo allocate {};
	allocate.commandPool        = m_pool;
	allocate.level              = vk::CommandBufferLevel::ePrimary;
	allocate.commandBufferCount = static_cast<uint32_t>(GrowStep);
	EXIT_IF(m_graphics.device.allocateCommandBuffers(&allocate, m_buffers.data() + first) !=
	        vk::Result::eSuccess);
	return first;
}

vk::CommandBuffer CommandScheduler::CommandPool::Commit() {
	auto       gpu_tick = m_master.KnownGpuTick();
	const auto search   = [this, &gpu_tick](size_t begin, size_t end) -> std::optional<size_t> {
		for (size_t index = begin; index < end; ++index) {
			if (gpu_tick >= m_ticks[index]) {
				m_ticks[index] = m_master.CurrentTick();
				return index;
			}
		}
		return std::nullopt;
	};

	auto found = search(m_hint, m_ticks.size());
	if (!found) {
		m_master.Refresh();
		gpu_tick = m_master.KnownGpuTick();
		found    = search(m_hint, m_ticks.size());
	}
	if (!found) {
		found = search(0, m_hint);
	}
	if (!found) {
		found           = Grow();
		m_ticks[*found] = m_master.CurrentTick();
	}

	m_hint = (*found + 1) % m_ticks.size();
	return m_buffers[*found];
}

bool CommandScheduler::InDeferredOperation() noexcept {
	return g_deferred_callback_scheduler != nullptr;
}

CommandScheduler::CommandScheduler(RenderContext& context, GraphicContext& graphics)
    : m_master(graphics), m_context(context), m_graphics(graphics),
      m_command_pool(graphics, m_master), m_command(*this),
      m_priority_thread([this](std::stop_token stop) { PriorityOperationsThread(stop); }) {
	ClockSyncCalibrate(graphics);
}

CommandScheduler::~CommandScheduler() {
	Shutdown();
}

void CommandScheduler::Shutdown() {
	{
		std::unique_lock lock(m_operation_mutex);
		if (m_operation_state == OperationState::Closed) {
			return;
		}
		if (g_deferred_callback_scheduler == this) {
			EXIT_IF(m_operation_state == OperationState::Open);
			// A priority callback cannot join its own runner, while a normal callback can be
			// executing inside the shutdown owner's final PopPendingOperations. The owning
			// thread will finish shutdown after this callback returns.
			return;
		}
		if (m_operation_state == OperationState::Draining) {
			m_operation_available.wait(
			    lock, [this] { return m_operation_state == OperationState::Closed; });
			return;
		}
		m_operation_state = OperationState::Draining;
	}
	if (!m_command.IsInvalid()) {
		Submit();
	}
	m_master.Wait(CurrentTick() - 1);
	PopPendingOperations();
	DrainPriorityOperations();
	m_priority_thread.request_stop();
	m_operation_available.notify_all();
	if (m_priority_thread.joinable()) {
		m_priority_thread.join();
	}
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(!m_pending_operations.empty() || !m_priority_operations.empty() ||
		        m_priority_active_tick != 0);
		m_operation_state = OperationState::Closed;
	}
	m_operation_available.notify_all();
}

void CommandScheduler::Begin(HW::Context& registers, HW::UserConfig& user_config,
                             HW::Shader& shaders) {
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(m_operation_state != OperationState::Open);
	}
	m_command.Bind(registers, user_config, shaders);

	if (m_command.IsInvalid()) {
		BeginNext();
	}
}

void CommandScheduler::Flush() {
	SubmitInfo submit;
	Flush(submit);
}

void CommandScheduler::Flush(SubmitInfo& submit) {
	Submit(submit);
	BeginNext();
}

void CommandScheduler::Finish() {
	CheckActive();
	if (!m_command.IsInvalid()) {
		Submit();
	}
	m_master.Wait(CurrentTick() - 1);
	BeginNext();
	PopPendingOperations();
}

void CommandScheduler::Wait(uint64_t tick) {
	EXIT_IF(tick > CurrentTick());
	if (tick == CurrentTick()) {
		CheckActive();
		// A stream-buffer wrap can wait while a draw is being prepared through a reference to
		// Current(). The wrapper stays stable while its pooled Vulkan buffer is retired. Deferred
		// resources are released only at the next GPU operation boundary.
		const auto submitted_tick = Submit();
		EXIT_IF(submitted_tick != tick);
		m_master.Wait(tick);
		BeginNext();
	} else {
		m_master.Wait(tick);
	}
}

void CommandScheduler::PopPendingOperations() {
	for (;;) {
		PendingOperation operation;
		{
			std::lock_guard lock(m_operation_mutex);
			if (m_pending_operations.empty() || !IsFree(m_pending_operations.front().tick)) {
				return;
			}
			operation = std::move(m_pending_operations.front());
			m_pending_operations.pop();
		}
		WaitPriorityOperations(operation.tick);
		RunOperation(std::move(operation.callback));
	}
}

void CommandScheduler::DeferOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(std::move(operation), false);
}

void CommandScheduler::DeferPriorityOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(std::move(operation), true);
}

void CommandScheduler::QueueOperation(Common::UniqueFunction<void>&& operation, bool priority) {
	CheckActive();
	EXIT_IF(!operation);
	std::unique_lock lock(m_operation_mutex);
	if (m_operation_state == OperationState::Open) {
		auto& queue = priority ? m_priority_operations : m_pending_operations;
		queue.push({std::move(operation), CurrentTick()});
		lock.unlock();
		if (priority) {
			m_operation_available.notify_one();
		}
		return;
	}
	if (g_deferred_callback_scheduler != this) {
		m_operation_available.wait(lock,
		                           [this] { return m_operation_state == OperationState::Closed; });
	}
	lock.unlock();
	operation();
}

bool CommandScheduler::HasPendingPriorityOperations() {
	std::lock_guard lock(m_operation_mutex);
	return !m_priority_operations.empty() || m_priority_active_tick != 0;
}

void CommandScheduler::PriorityOperationsThread(std::stop_token stop) {
	while (!stop.stop_requested()) {
		PendingOperation operation;
		{
			std::unique_lock lock(m_operation_mutex);
			m_operation_available.wait(lock, [this, &stop] {
				return stop.stop_requested() || !m_priority_operations.empty();
			});
			if (stop.stop_requested()) {
				return;
			}
			operation = std::move(m_priority_operations.front());
			m_priority_operations.pop();
			m_priority_active_tick = operation.tick;
		}
		m_master.Wait(operation.tick);
		if (!stop.stop_requested()) {
			RunOperation(std::move(operation.callback));
		}
		{
			std::lock_guard lock(m_operation_mutex);
			m_priority_active_tick = 0;
		}
		m_operation_available.notify_all();
	}
}

void CommandScheduler::DrainPriorityOperations() {
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(
	    lock, [this] { return m_priority_operations.empty() && m_priority_active_tick == 0; });
}

void CommandScheduler::WaitPriorityOperations(uint64_t tick) {
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(lock, [this, tick] {
		const bool active_before_or_at =
		    m_priority_active_tick != 0 && m_priority_active_tick <= tick;
		const bool queued_before_or_at =
		    !m_priority_operations.empty() && m_priority_operations.front().tick <= tick;
		return !active_before_or_at && !queued_before_or_at;
	});
}

void CommandScheduler::RunOperation(Common::UniqueFunction<void>&& operation) {
	auto* previous                = g_deferred_callback_scheduler;
	g_deferred_callback_scheduler = this;
	operation();
	g_deferred_callback_scheduler = previous;
}

bool CommandScheduler::IsFree(uint64_t tick) {
	if (m_master.IsFree(tick)) {
		return true;
	}
	m_master.Refresh();
	return m_master.IsFree(tick);
}

void CommandScheduler::CheckActive() const {
	EXIT_IF(!Active());
}

CommandBuffer& CommandScheduler::Current() {
	EXIT_IF(m_command.IsInvalid());
	return m_command;
}

CommandBuffer& CommandScheduler::BeginCommand() {
	EXIT_IF(!m_command.IsInvalid());
	m_command.m_buffer = m_command_pool.Commit();
	m_command.Begin();
	DiagFrameBegin(m_graphics, m_command.m_buffer);
	ClockSyncBegin(m_graphics, m_command.m_buffer);
	m_dynamic_state.Invalidate();
	return m_command;
}

namespace {
constexpr uint32_t BreadcrumbSlots = 1u << 14u;
struct Breadcrumb {
	uint32_t id = 0, kind = 0;
	uint64_t a = 0, b = 0;
	uint32_t x = 0, y = 0, z = 0;
};
VkBuffer                g_breadcrumb_buffer = VK_NULL_HANDLE;
VmaAllocation           g_breadcrumb_allocation = nullptr;
volatile uint32_t*      g_breadcrumb_marks = nullptr; // per slot: started id, finished id
std::vector<Breadcrumb> g_breadcrumbs;
uint32_t                g_breadcrumb_next = 0;
} // namespace

void DiagBreadcrumbInit(GraphicContext& graphics) {
	const char* value = std::getenv("KYTY_BREADCRUMBS");
	if (value == nullptr || value[0] != '1') return;
	if (!graphics.buffer_marker_enabled) {
		std::fprintf(stderr, "[diag] breadcrumbs: VK_AMD_buffer_marker unavailable\n");
		return;
	}
	VkBufferCreateInfo info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	info.size  = uint64_t {BreadcrumbSlots} * 8u;
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocation {};
	allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	allocation.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
	allocation.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VmaAllocationInfo result {};
	if (vmaCreateBuffer(graphics.allocator, &info, &allocation, &g_breadcrumb_buffer, &g_breadcrumb_allocation,
	                    &result) != VK_SUCCESS) {
		std::fprintf(stderr, "[diag] breadcrumbs: buffer creation failed\n");
		return;
	}
	g_breadcrumb_marks = static_cast<volatile uint32_t*>(result.pMappedData);
	std::memset(const_cast<uint32_t*>(g_breadcrumb_marks), 0, static_cast<size_t>(info.size));
	g_breadcrumbs.resize(BreadcrumbSlots);
	std::fprintf(stderr, "[diag] breadcrumbs: on (%u slots)\n", BreadcrumbSlots);
}

uint32_t DiagBreadcrumbBegin(vk::CommandBuffer buffer, uint32_t kind, uint64_t a, uint64_t b, uint32_t x, uint32_t y,
                             uint32_t z) {
	if (g_breadcrumb_marks == nullptr) return 0;
	if (++g_breadcrumb_next == 0u) ++g_breadcrumb_next;
	const auto id   = g_breadcrumb_next;
	const auto slot = id & (BreadcrumbSlots - 1u);
	g_breadcrumbs[slot] = {id, kind, a, b, x, y, z};
	buffer.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eTopOfPipe, vk::Buffer(g_breadcrumb_buffer), slot * 8u, id);
	return id;
}

void DiagBreadcrumbEnd(vk::CommandBuffer buffer, uint32_t id) {
	if (g_breadcrumb_marks == nullptr || id == 0u) return;
	const auto slot = id & (BreadcrumbSlots - 1u);
	buffer.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eBottomOfPipe, vk::Buffer(g_breadcrumb_buffer),
	                            slot * 8u + 4u, id);
}

void DiagBreadcrumbReport() {
	if (g_breadcrumb_marks == nullptr) return;
	static const char* const kinds[] = {"?", "dispatch", "dispatch-indirect", "draw", "draw-indirect", "mesh", "task"};
	uint32_t newest_started = 0, newest_finished = 0;
	std::vector<const Breadcrumb*> open;
	for (uint32_t slot = 0; slot < BreadcrumbSlots; ++slot) {
		const auto& crumb    = g_breadcrumbs[slot];
		const auto  started  = g_breadcrumb_marks[slot * 2u];
		const auto  finished = g_breadcrumb_marks[slot * 2u + 1u];
		if (crumb.id == 0u || started != crumb.id) continue;
		newest_started = std::max(newest_started, started);
		if (finished == crumb.id) {
			newest_finished = std::max(newest_finished, finished);
		} else {
			open.push_back(&crumb);
		}
	}
	std::sort(open.begin(), open.end(), [](const auto* l, const auto* r) { return l->id < r->id; });
	std::fprintf(stderr, "[diag] breadcrumbs: recorded up to %u, GPU started up to %u, finished up to %u; %zu started "
	                     "and not finished:\n",
	             g_breadcrumb_next, newest_started, newest_finished, open.size());
	for (size_t i = 0; i < open.size() && i < 24u; ++i) {
		const auto& c = *open[i];
		std::fprintf(stderr, "[diag]   #%u %s 0x%016llx 0x%016llx (%u, %u, %u)\n", c.id, kinds[c.kind < 7u ? c.kind : 0u],
		             static_cast<unsigned long long>(c.a), static_cast<unsigned long long>(c.b), c.x, c.y, c.z);
	}
	std::fflush(stderr);
}

// [diag] VK_EXT_device_fault report after a device loss.
void DiagReportDeviceFault(GraphicContext& graphics) {
	if (!graphics.device_fault_enabled) {
		DiagBreadcrumbReport();
		std::fprintf(stderr, "[diag] device fault: extension unavailable\n");
		return;
	}
	const auto get = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(graphics.device.getProcAddr("vkGetDeviceFaultInfoEXT"));
	if (get == nullptr) return;
	VkDeviceFaultCountsEXT counts {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
	if (get(static_cast<VkDevice>(graphics.device), &counts, nullptr) != VK_SUCCESS && counts.addressInfoCount == 0u &&
	    counts.vendorInfoCount == 0u) {
		DiagBreadcrumbReport();
		std::fprintf(stderr, "[diag] device fault: no information\n");
		return;
	}
	std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
	std::vector<VkDeviceFaultVendorInfoEXT>  vendors(counts.vendorInfoCount);
	counts.vendorBinarySize = 0;
	VkDeviceFaultInfoEXT info {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
	info.pAddressInfos = addresses.data();
	info.pVendorInfos  = vendors.data();
	const auto result  = get(static_cast<VkDevice>(graphics.device), &counts, &info);
	DiagBreadcrumbReport();
	std::fprintf(stderr, "[diag] device fault (%d): %s; %u addresses, %u vendor entries\n", static_cast<int>(result),
	             info.description, counts.addressInfoCount, counts.vendorInfoCount);
	for (const auto& a: addresses) {
		std::fprintf(stderr, "[diag]   address type %d: 0x%016llx precision 0x%llx\n", static_cast<int>(a.addressType),
		             static_cast<unsigned long long>(a.reportedAddress), static_cast<unsigned long long>(a.addressPrecision));
	}
	for (const auto& v: vendors) {
		std::fprintf(stderr, "[diag]   vendor: %s code 0x%llx data 0x%llx\n", v.description,
		             static_cast<unsigned long long>(v.vendorFaultCode), static_cast<unsigned long long>(v.vendorFaultData));
	}
	std::fflush(stderr);
}

uint64_t CommandScheduler::Submit(SubmitInfo submit) {
	EXIT_IF(m_command.IsInvalid());

	if (m_host_read_barrier) {
		m_host_read_barrier = false;
		m_command.EndRendering();
		vk::MemoryBarrier barrier {};
		barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eMemoryWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eHostRead;
		m_command.Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eHost,
		                                   {}, 1, &barrier, 0, nullptr, 0, nullptr);
	}
	DiagFrameEnd(m_command.m_buffer);
	m_command.End();
	const auto buffer   = m_command.m_buffer;
	auto&      graphics = m_graphics;
	EXIT_IF(graphics.queue == nullptr);

	vk::Result result;
	uint64_t   tick;
	{
		Common::LockGuard lock(graphics.queue_mutex);
		tick = m_master.NextTick();
		submit.AddSignal(m_master.Handle(), tick);

		vk::TimelineSemaphoreSubmitInfo timeline_info {};
		timeline_info.waitSemaphoreValueCount   = submit.num_wait_semaphores;
		timeline_info.pWaitSemaphoreValues      = submit.wait_ticks.data();
		timeline_info.signalSemaphoreValueCount = submit.num_signal_semaphores;
		timeline_info.pSignalSemaphoreValues    = submit.signal_ticks.data();

		vk::SubmitInfo submit_info {};
		submit_info.pNext                = &timeline_info;
		submit_info.waitSemaphoreCount   = submit.num_wait_semaphores;
		submit_info.pWaitSemaphores      = submit.wait_semaphores.data();
		submit_info.pWaitDstStageMask    = submit.wait_stages.data();
		submit_info.commandBufferCount   = 1;
		submit_info.pCommandBuffers      = &buffer;
		submit_info.signalSemaphoreCount = submit.num_signal_semaphores;
		submit_info.pSignalSemaphores    = submit.signal_semaphores.data();

		ClockSyncSubmit(buffer, m_master, tick);
		result = graphics.queue.submit(1, &submit_info, nullptr);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::QueueSubmits);

	if (result != vk::Result::eSuccess) {
		if (result == vk::Result::eErrorDeviceLost) {
			DiagMeshCountersOnDeviceLost();
			DiagReportDeviceFault(m_graphics);
		}
		EXIT("vkQueueSubmit failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), tick);
	}

	// [diag] KYTY_DIAG_SYNC_SUBMIT=1: the CPU waits for each submission to finish on the GPU, so no
	// memory can be reused while the GPU still reads it.
	static const bool sync_submit = [] {
		const char* value = std::getenv("KYTY_DIAG_SYNC_SUBMIT");
		return value != nullptr && value[0] == '1';
	}();
	if (sync_submit) m_master.Wait(tick);

	m_command.m_buffer = nullptr;
	return tick;
}

void CommandScheduler::BeginNext() {
	CheckActive();
	BeginCommand();
}

} // namespace Libs::Graphics
