#include "graphics/host_gpu/renderer/masterSemaphore.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"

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
}

void MasterSemaphore::Refresh() {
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
	DiagNoteGuestQueueWait(diag_ns, diag_other_ready);
	DiagNoteTickWait(tick, diag_host, DiagHostClock());
	if (result == vk::Result::eErrorDeviceLost) {
		DiagReportDeviceFault(m_graphics);
		EXIT("GPU wait failed: ErrorDeviceLost, tick=%llu\n", static_cast<unsigned long long>(tick));
	}
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
	Refresh();
}

} // namespace Libs::Graphics
