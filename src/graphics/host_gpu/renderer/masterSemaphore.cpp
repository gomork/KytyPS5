#include "graphics/host_gpu/renderer/masterSemaphore.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace Libs::Graphics {

MasterSemaphore::MasterSemaphore(GraphicContext& graphics): m_graphics(graphics) {
	vk::SemaphoreTypeCreateInfo type_info {};
	type_info.semaphoreType = vk::SemaphoreType::eTimeline;
	type_info.initialValue  = 0;

	vk::SemaphoreCreateInfo create_info {};
	create_info.pNext = &type_info;

	const auto result = m_graphics.device.createSemaphore(&create_info, nullptr, &m_semaphore);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_semaphore == nullptr);
}

MasterSemaphore::~MasterSemaphore() {
	m_graphics.device.destroySemaphore(m_semaphore, nullptr);
	if (m_second) m_graphics.device.destroySemaphore(m_second, nullptr);
}

void MasterSemaphore::EnableSecondLane() {
	if (TwoLanes()) return;
	std::lock_guard lock(m_lane_mutex);
	if (TwoLanes()) return;
	// The first lane's semaphore has counted every tick so far; the second starts where it stands.
	uint64_t counter = 0;
	EXIT_NOT_IMPLEMENTED(m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter) != vk::Result::eSuccess);
	vk::SemaphoreTypeCreateInfo type_info {};
	type_info.semaphoreType = vk::SemaphoreType::eTimeline;
	type_info.initialValue  = counter;
	vk::SemaphoreCreateInfo create_info {};
	create_info.pNext = &type_info;
	const auto result = m_graphics.device.createSemaphore(&create_info, nullptr, &m_second);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_second == nullptr);
	// Everything submitted and not yet counted is on the first lane.
	for (uint64_t tick = counter + 1u; tick < m_current_tick.load(std::memory_order_acquire); ++tick) {
		m_pending[0].push_back(tick);
	}
	m_two_lanes.store(true, std::memory_order_release);
}

uint64_t MasterSemaphore::BeginSubmit(int lane) {
	std::lock_guard lock(m_lane_mutex);
	const auto tick = m_current_tick.load(std::memory_order_acquire);
	m_pending[static_cast<size_t>(lane)].push_back(tick);
	m_current_tick.store(tick + 1u, std::memory_order_release);
	m_lane_submitted.notify_all();
	return tick;
}

uint64_t MasterSemaphore::LastPendingTick(int lane) {
	std::lock_guard lock(m_lane_mutex);
	const auto& pending = m_pending[static_cast<size_t>(lane)];
	return pending.empty() ? 0u : pending.back();
}

void MasterSemaphore::Refresh() {
	if (TwoLanes()) {
		std::array<uint64_t, 2> counter {};
		EXIT_NOT_IMPLEMENTED(m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter[0]) != vk::Result::eSuccess);
		EXIT_NOT_IMPLEMENTED(m_graphics.device.getSemaphoreCounterValue(m_second, &counter[1]) != vk::Result::eSuccess);
		uint64_t done = 0;
		{
			std::lock_guard lock(m_lane_mutex);
			// Done: everything submitted, unless a lane still has an unfinished buffer before that.
			done = m_current_tick.load(std::memory_order_acquire) - 1u;
			for (size_t lane = 0; lane < 2u; ++lane) {
				auto& pending = m_pending[lane];
				while (!pending.empty() && pending.front() <= counter[lane]) pending.pop_front();
				if (!pending.empty()) done = std::min(done, pending.front() - 1u);
			}
		}
		auto known = m_gpu_tick.load(std::memory_order_acquire);
		while (known < done &&
		       !m_gpu_tick.compare_exchange_weak(known, done, std::memory_order_release, std::memory_order_relaxed)) {
		}
		return;
	}
	uint64_t   counter = 0;
	const auto result  = m_graphics.device.getSemaphoreCounterValue(m_semaphore, &counter);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);

	auto known = m_gpu_tick.load(std::memory_order_acquire);
	while (known < counter &&
	       !m_gpu_tick.compare_exchange_weak(known, counter, std::memory_order_release,
	                                         std::memory_order_relaxed)) {
	}
}

std::atomic<int> g_master_waiting {0}; // [diag] threads blocked in MasterSemaphore::Wait

bool MasterSemaphoreWaiting() {
	return g_master_waiting.load(std::memory_order_relaxed) != 0;
}

void (*g_wait_service)()         = nullptr;
bool (*g_wait_service_applies)() = nullptr;

void ServeFastRequests() {
	if (g_wait_service != nullptr && g_wait_service_applies != nullptr && g_wait_service_applies()) g_wait_service();
}

namespace {
bool (*g_pause_release)() = nullptr;
void (*g_pause_acquire)() = nullptr;
thread_local bool t_renderer_paused = false;
} // namespace

namespace {
std::array<std::atomic<uint32_t>, 2> g_split_where {};
} // namespace
void SplitMark(uint32_t thread, uint32_t where) {
	g_split_where[thread & 1u].store(where, std::memory_order_relaxed);
}
uint32_t SplitMarked(uint32_t thread) {
	return g_split_where[thread & 1u].load(std::memory_order_relaxed);
}

void SetRendererPause(bool (*release)(), void (*acquire)()) {
	g_pause_release = release;
	g_pause_acquire = acquire;
}
bool RendererPauseRelease() {
	if (g_pause_release == nullptr || t_renderer_paused) return false;
	t_renderer_paused = true; // before the hand-over: from here on this thread touches nothing shared
	if (g_pause_release()) return true;
	t_renderer_paused = false;
	return false;
}
void RendererPauseAcquire() {
	g_pause_acquire();
	t_renderer_paused = false;
}
bool RendererPaused() {
	return t_renderer_paused;
}

void SetMasterWaitService(void (*service)(), bool (*applies)()) {
	g_wait_service_applies = applies;
	g_wait_service         = service;
}

void DiagAddGpuThreadWait(uint64_t ns); // commandScheduler.cpp
void DiagDumpSubmits();                 // [diag] commandScheduler.cpp: the last submissions and their queues
bool DiagGuestQueueOtherReady();                             // [diag] graphicsRun.cpp
void DiagNoteGuestQueueWait(uint64_t ns, bool other_ready); // [diag] graphicsRun.cpp
uint64_t DiagHostClock();                                            // [diag] commandScheduler.cpp
void     DiagNoteTickWait(uint64_t tick, uint64_t begin, uint64_t end); // [diag] commandScheduler.cpp

bool MasterSemaphore::WaitFor(uint64_t tick, uint64_t timeout_ns) {
	if (IsFree(tick)) return true;
	Refresh();
	if (IsFree(tick)) return true;
	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores    = &m_semaphore;
	wait_info.pValues        = &tick;
	std::array<vk::Semaphore, 2> lane_semaphores {};
	std::array<uint64_t, 2>      lane_values {};
	if (TwoLanes()) {
		uint32_t count = 0;
		{
			std::unique_lock lock(m_lane_mutex);
			// As in Wait: a tick that was not given out yet is in no lane's list.
			if (!m_lane_submitted.wait_for(lock, std::chrono::nanoseconds(timeout_ns),
			                               [&] { return m_current_tick.load(std::memory_order_acquire) > tick; })) {
				return false;
			}
			for (size_t lane = 0; lane < 2u; ++lane) {
				const auto& pending = m_pending[lane];
				const auto  after   = std::upper_bound(pending.begin(), pending.end(), tick);
				if (after == pending.begin()) continue;
				lane_semaphores[count] = lane == 0 ? m_semaphore : m_second;
				lane_values[count]     = *(after - 1);
				count++;
			}
		}
		if (count == 0u) {
			Refresh();
			return IsFree(tick);
		}
		wait_info.semaphoreCount = count;
		wait_info.pSemaphores    = lane_semaphores.data();
		wait_info.pValues        = lane_values.data();
	}
	const auto result = m_graphics.device.waitSemaphores(&wait_info, timeout_ns);
	if (result == vk::Result::eTimeout) return false;
	if (result == vk::Result::eErrorDeviceLost) {
		DiagReportDeviceFault(m_graphics);
		EXIT("GPU wait failed: ErrorDeviceLost, tick=%llu\n", static_cast<unsigned long long>(tick));
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
	Refresh();
	return IsFree(tick);
}

void MasterSemaphore::Wait(uint64_t tick) {
	if (IsFree(tick)) {
		return;
	}
	Refresh();
	if (IsFree(tick)) {
		return;
	}

	vk::SemaphoreWaitInfo wait_info {};
	wait_info.semaphoreCount = 1;
	wait_info.pSemaphores    = &m_semaphore;
	wait_info.pValues        = &tick;
	// Two lanes: until each lane's newest buffer up to this tick is done.
	std::array<vk::Semaphore, 2> lane_semaphores {};
	std::array<uint64_t, 2>      lane_values {};
	if (TwoLanes()) {
		uint32_t count = 0;
		{
			std::unique_lock lock(m_lane_mutex);
			// The tick of a buffer that is not submitted yet (the priority thread waits for the open
			// buffer's): a timeline semaphore would simply not have reached it; here the lanes'
			// lists do not know it yet, so first until it has been given out.
			m_lane_submitted.wait(lock, [&] { return m_current_tick.load(std::memory_order_acquire) > tick; });
			for (size_t lane = 0; lane < 2u; ++lane) {
				const auto& pending = m_pending[lane];
				const auto  after   = std::upper_bound(pending.begin(), pending.end(), tick);
				if (after == pending.begin()) continue; // nothing unfinished up to the tick on this lane
				lane_semaphores[count] = lane == 0 ? m_semaphore : m_second;
				lane_values[count]     = *(after - 1);
				count++;
			}
		}
		if (count == 0u) {
			Refresh();
			return;
		}
		wait_info.semaphoreCount = count;
		wait_info.pSemaphores    = lane_semaphores.data();
		wait_info.pValues        = lane_values.data();
	}

	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::GpuWaits,
	                                         Common::DebugCounters::Counter::GpuWaitNs);
	g_master_waiting.fetch_add(1, std::memory_order_relaxed);
	const bool diag_other_ready = DiagGuestQueueOtherReady();
	const auto diag_start = std::chrono::steady_clock::now();
	const auto diag_host  = DiagHostClock();
	auto result = vk::Result::eTimeout;
	if (g_wait_service != nullptr && g_wait_service_applies != nullptr && g_wait_service_applies()) {
		constexpr uint64_t Slice = 20'000; // ns
		bool               reported = false;
		while ((result = m_graphics.device.waitSemaphores(&wait_info, Slice)) == vk::Result::eTimeout) {
			g_wait_service();
			// [diag] A wait of over 3 s: say once which tick it is and how far the GPU got.
			if (!reported && std::chrono::steady_clock::now() - diag_start > std::chrono::seconds(3)) {
				reported = true;
				Refresh();
				std::fprintf(stderr, "[diag] STUCK waiting for host tick %llu: %llu done, %llu submitted\n",
				             static_cast<unsigned long long>(tick), static_cast<unsigned long long>(KnownGpuTick()),
				             static_cast<unsigned long long>(CurrentTick() - 1u));
				DiagDumpSubmits();
				std::fflush(stderr);
			}
		}
		g_wait_service(); // what arrived during the last slice
	} else {
		result = m_graphics.device.waitSemaphores(&wait_info, UINT64_MAX);
	}
	g_master_waiting.fetch_sub(1, std::memory_order_relaxed);
	const auto diag_ns = static_cast<uint64_t>(
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - diag_start).count());
	DiagAddGpuThreadWait(diag_ns);
	if (!t_renderer_paused) { // their counters belong to whoever has the renderer
		DiagNoteGuestQueueWait(diag_ns, diag_other_ready);
		DiagNoteTickWait(tick, diag_host, DiagHostClock());
	}
	if (result == vk::Result::eErrorDeviceLost) {
		DiagReportDeviceFault(m_graphics);
		EXIT("GPU wait failed: ErrorDeviceLost, tick=%llu\n", static_cast<unsigned long long>(tick));
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
	Refresh();
}

} // namespace Libs::Graphics
