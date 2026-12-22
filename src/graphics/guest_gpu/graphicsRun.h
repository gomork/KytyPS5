#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/threads.h"
#include "common/uniqueFunction.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <semaphore>
#include <span>
#include <thread>

namespace Libs::Graphics {

class RenderContext;

class GuestGpu final {
public:
	explicit GuestGpu(RenderContext& renderer);
	~GuestGpu();
	KYTY_CLASS_NO_COPY(GuestGpu);

	void               Shutdown();
	[[nodiscard]] bool IsStopping();
	void               SendCommand(Common::UniqueFunction<void>&& command);
	void               SendCommandSync(Common::UniqueFunction<void>&& command);
	// As SendCommandSync, but while the GPU thread waits on the GPU it may complete the request with
	// `fast` instead (true = done; it must record no commands); `full` runs otherwise.
	void               SendCommandSyncFast(Common::UniqueFunction<bool>&& fast, Common::UniqueFunction<void>&& full);
	void               ServiceFastRequests(); // GPU thread, inside GPU waits

	// Submitted command memory is borrowed and must remain valid until GPU execution completes.
	void Submit(std::span<const uint32_t> commands);
	void SubmitCompute(uint32_t queue, std::span<const uint32_t> commands);
	void SubmitFlipPreparation(uint64_t request_id);
	// Insert an ordered graphics drain; only a previous suspend point can block the caller.
	void SuspendPoint();
	// Wait for guest command processing, including all compute queues (not native GPU completion).
	void              WaitForIdle();
	[[nodiscard]] int GetFrameNum() const;

	[[nodiscard]] static bool IsGpuThread() noexcept;

private:
	static constexpr uint32_t ComputePipeCount     = 7;
	static constexpr uint32_t QueuesPerComputePipe = 8;
	static constexpr uint32_t ComputeQueueCount    = ComputePipeCount * QueuesPerComputePipe;
	static constexpr uint32_t ComputeQueueBase     = 0x20;
	static constexpr uint32_t QueueCount           = 1 + ComputeQueueCount;

	enum class SubmissionType { Commands, FlipPreparation, SuspendPoint };

	struct Submission {
		SubmissionType            type     = SubmissionType::Commands;
		uint32_t                  queue_id = 0;
		std::span<const uint32_t> commands;
		Pm4Execution              execution;
		bool                      blocked         = false;
		uint64_t                  wake_tick       = 0; // queue yield: runnable once this host tick is done
		uint64_t                  flip_request_id = 0;
		uint64_t                  diag_id         = 0; // [diag] trace: number and time of the Enqueue
		uint64_t                  diag_enqueue_ns = 0;
	};

	void              Enqueue(Submission submission);
	friend bool       DiagGuestQueueOtherReady(); // another guest queue has a submission ready
	[[nodiscard]] bool SubmissionReady(Submission& submission);
	void              ProcessCommands();
	bool              Process(Submission& submission);
	// [diag] One frame per guest queue on the stack, so a sampling profile can be split by queue.
	static bool       ProcessGraphicsQueue(GuestGpu* gpu, Submission& submission);
	static bool       ProcessComputeQueue(GuestGpu* gpu, Submission& submission);
	static void       ThreadRun(void* data);
	// Thread split by guest queue (start-up switch: file C:/Dev/kyty_threadsplit_on). Role 0 works on
	// the graphics queue and on commands sent to the GPU thread, role 1 on the compute queues. Stage 1:
	// the two take strict turns at the renderer (m_turn), so nothing runs side by side yet.
	static void       ComputeThreadRun(void* data);
	static void       ThreadLoop(GuestGpu* gpu, uint32_t role);
	// A fair lock: whoever asked first gets the next turn. Spins shortly, then sleeps.
	class TurnLock {
	public:
		void Lock();
		void Unlock();

		[[nodiscard]] uint64_t DiagServing() const noexcept { return m_serving.load(std::memory_order_relaxed); }
		[[nodiscard]] uint64_t DiagNext() const noexcept { return m_next.load(std::memory_order_relaxed); }
		[[nodiscard]] bool HasWaiter() const noexcept {
			return m_next.load(std::memory_order_relaxed) - m_serving.load(std::memory_order_relaxed) > 1u;
		}

	private:
		std::atomic<uint64_t> m_next {0}, m_serving {0};
	};
	struct TurnScope;
	// Stage 2a (run-time switch: file C:/Dev/kyty_threadsplit_packets): a thread that has held the
	// renderer for a time slice hands it over between two of its packets if the other thread waits.
	void YieldTurn();
	// Stage 3b: the renderer handed over while the calling thread waits for the GPU (masterSemaphore.h).
	static bool PauseRelease();
	static void PauseAcquire();
	CommandProcessor& GetProcessor(uint32_t queue_id);

	RenderContext&                                 m_renderer;
	Common::Mutex                                  m_queue_mutex;
	std::mutex                                     m_shutdown_mutex;
	Common::CondVar                                m_work_available;
	Common::CondVar                                m_idle;
	std::array<std::deque<Submission>, QueueCount> m_queues;
	std::deque<Common::UniqueFunction<void>>       m_commands;
	struct FastRequest {
		Common::UniqueFunction<bool> fast;
		bool                           claimed = false; // GPU thread only
		std::binary_semaphore          done {0};
	};
	std::mutex                                     m_fast_mutex;
	std::deque<std::shared_ptr<FastRequest>>       m_fast;
	std::atomic_uint32_t                           m_pending_fast {0};
	std::atomic_uint32_t                           m_pending_commands {0};
	std::array<uint32_t, 2>                        m_next_queue {};
	uint32_t                                       m_submission_count  = 0;
	std::array<bool, 2>                            m_processing {};
	bool                                           m_split             = false;
	TurnLock                                       m_turn;
	bool                                           m_accepting         = true;
	bool                                           m_stopping          = false;
	bool                                           m_shutdown_complete = false;
	std::binary_semaphore                          m_suspend_point_ready {1};

	std::unique_ptr<CommandProcessor>                                m_gfx_cp;
	std::array<std::unique_ptr<CommandProcessor>, ComputeQueueCount> m_compute_cp;

	std::atomic_int m_done_num = 0;
	std::jthread    m_thread;
	std::jthread    m_compute_thread;

	friend class CommandProcessor;
};
} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_ */
