#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MASTERSEMAPHORE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MASTERSEMAPHORE_H_

#include "common/common.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace Libs::Graphics {

struct GraphicContext;

// [diag] Whether a thread is blocked in MasterSemaphore::Wait right now.
bool MasterSemaphoreWaiting();
// While the GPU thread waits on the GPU, it serves requests that need no command recording
// (`service`), polled in short slices; `applies` says whether the waiting thread may.
void SetMasterWaitService(void (*service)(), bool (*applies)());
// The same service at other points of the GPU thread where no buffer-cache operation is half done.
void ServeFastRequests();
// [diag] Frame breakdown: the GPU thread marks itself, its working time is added up, and its waits
// in MasterSemaphore::Wait are counted separately ("[diag] frame breakdown 2s").
void DiagMarkGpuThread();
// Thread split by guest queue: a guest queue thread gives the renderer to the other one while it waits
// for the GPU, at a point where its command buffer holds nothing and it keeps no cache state across
// the wait (graphicsRun.cpp sets the two functions). Release returns false if it did not hand over.
void SetRendererPause(bool (*release)(), void (*acquire)());
bool RendererPauseRelease();
void RendererPauseAcquire();
bool RendererPaused(); // the calling thread has handed the renderer over
// [diag] Thread split: what each guest queue thread (0 graphics, 1 compute) is doing, for the stall
// report in the GPU heartbeat. 0 running, 1 waiting for the renderer, 2 handed over: waiting for the GPU,
// 3 handed over: waiting for operations, 4 handed over: publishing, 5 holding the renderer and
// waiting for the other thread's download window.
void     SplitMark(uint32_t thread, uint32_t where);
uint32_t SplitMarked(uint32_t thread);
void DiagAddGpuThreadWork(uint64_t ns);
// [diag] KYTY_DIAG_IDLE=1 with the sync trace on: an idle gap of the execution thread that just ended.
void DiagTraceIdleGap(uint64_t gap_ns, uint64_t signal_ago_ns, uint64_t enqueue_ago_ns);

class MasterSemaphore {
public:
	explicit MasterSemaphore(GraphicContext& graphics);
	~MasterSemaphore();
	KYTY_CLASS_NO_COPY(MasterSemaphore);

	[[nodiscard]] uint64_t CurrentTick() const noexcept {
		return m_current_tick.load(std::memory_order_acquire);
	}
	[[nodiscard]] uint64_t KnownGpuTick() const noexcept {
		return m_gpu_tick.load(std::memory_order_acquire);
	}
	[[nodiscard]] bool     IsFree(uint64_t tick) const noexcept { return KnownGpuTick() >= tick; }
	[[nodiscard]] uint64_t NextTick() noexcept {
		return m_current_tick.fetch_add(1, std::memory_order_release);
	}
	[[nodiscard]] vk::Semaphore Handle() const noexcept { return m_semaphore; }

	void Refresh();
	void Wait(uint64_t tick);
	// Until the tick is done or the time is over (true: done). For a waiter that has to look again at what
	// it waits for: no wait service, no diagnostics.
	[[nodiscard]] bool WaitFor(uint64_t tick, uint64_t timeout_ns);

	// Two lanes (second host queue). Ticks stay global: one per command buffer, in recording order.
	// Each lane has a timeline semaphore of its own, signalled with the ticks of the buffers submitted
	// to its queue, so the lanes may finish out of order. "Tick T is done" (KnownGpuTick, IsFree,
	// Wait) keeps meaning that every buffer up to T is done, on both lanes. Off until
	// EnableSecondLane(); then it stays on for this semaphore's life.
	void                        EnableSecondLane();
	[[nodiscard]] bool          TwoLanes() const noexcept { return m_two_lanes.load(std::memory_order_acquire); }
	[[nodiscard]] vk::Semaphore Handle(int lane) const noexcept { return lane == 0 ? m_semaphore : m_second; }
	// Gives the open buffer its tick and registers it on a lane; before the buffer is submitted.
	[[nodiscard]] uint64_t BeginSubmit(int lane);
	// The newest tick submitted on a lane, 0 if none is left unfinished there.
	[[nodiscard]] uint64_t LastPendingTick(int lane);

private:
	GraphicContext&       m_graphics;
	vk::Semaphore         m_semaphore = nullptr;
	vk::Semaphore         m_second    = nullptr;
	std::atomic<uint64_t> m_gpu_tick {0};
	std::atomic<uint64_t> m_current_tick {1};
	std::atomic<bool>     m_two_lanes {false};
	std::mutex            m_lane_mutex;
	std::condition_variable m_lane_submitted; // a tick was given out (BeginSubmit)
	std::array<std::deque<uint64_t>, 2> m_pending; // per lane: submitted ticks not yet seen done, ascending
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_MASTERSEMAPHORE_H_
