#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/spscQueue.h"
#include "common/threads.h"
#include "common/uniqueFunction.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"

#include <functional>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>

namespace Libs::Graphics {

class RenderContext;
struct UpcomingOperation; // render.h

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

	// The thread that owns the renderer: the execution thread of a pipelined GPU.
	[[nodiscard]] static bool IsGpuThread() noexcept;
	// The command processor thread of a pipelined GPU.
	[[nodiscard]] static bool IsCommandProcessorThread() noexcept;

	// Staged pipeline, first stage (on at start-up unless the file C:/Dev/kyty_pipeline_off exists or
	// KYTY_PIPELINE=0; ported from the KytyPS5-GTA fork). A pipelined GPU parses command buffers on its command processor thread and executes the operations
	// they produce, in order, on its execution thread, which owns the renderer.
	[[nodiscard]] bool Pipelined() const noexcept { return m_pipelined; }
	// Command processor thread.
	[[nodiscard]] uint64_t NextSequence() const noexcept { return m_emitted + 1; }
	// Returns the sequence of the operation.
	uint64_t EmitOperation(GpuOperation&& operation);
	// The guest memory an emitted operation writes, and the value it writes when that is known when the
	// operation is emitted (`value` null otherwise, or larger than 8 bytes).
	void NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value, uint32_t lane = 0);
	// Guest memory the command processor decides on: true with the value of a write that has not executed yet
	// when it is known; false (after waiting for the write when its value is not known) when memory has it.
	// (lane: of the command processor that asks, with two execution lanes.)
	bool PendingWriteValue(uint64_t address, void* value, size_t size, uint32_t lane = 0);
	void WaitForExecution(uint64_t sequence);
	// Waits until every operation emitted so far executed.
	void                                  WaitForExecution() { WaitForExecution(m_emitted); }
	[[nodiscard]] const GpuRegisterState& NeutralState() const noexcept { return m_neutral_state; }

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
	// Pipelined GPU: the command processor thread's loop, the execution thread, and the commands other threads
	// send to the GPU thread (they run on the execution thread before its next operation).
	void PipelineLoop();
	void ExecutionThread();
	// Resolve stage (with the pipeline, unless the file C:/Dev/kyty_resolve_off exists or KYTY_RESOLVE=0): a thread
	// between the two that
	// resolves the programs and resources of the draws ahead of their execution.
	void ResolveThread();
	void StopExecution();
	void RunUrgentCommands();

public:
	// Pipelined, execution thread: a command from another thread (a game fault) that has to wait for the GPU can
	// have the following operations executed meanwhile. Only between two operations, and not nested.
	[[nodiscard]] bool CanExecuteWhileWaiting() const noexcept { return m_urgent_running && !m_executing_nested; }
	// Execution thread: the operation n places behind the one being executed (GpuPeekOperation).
	[[nodiscard]] bool PeekOperation(uint32_t n, UpcomingOperation& out);
	// Executes operations while waiting() holds and operations are queued. Commands that other threads send
	// meanwhile run between the operations, after before_commands() (the caller's own command is still in
	// progress: what it must have done before a later command runs, it does there).
	void ExecuteWhile(const std::function<bool()>& waiting, const std::function<void()>& before_commands);

private:
	bool m_urgent_running   = false; // execution thread: inside RunUrgentCommands
	uint32_t m_urgent_batch = 0;     // execution thread: commands RunUrgentCommands took and has not counted off yet
	bool m_executing_nested = false; // execution thread: inside ExecuteWhile
	// Execution thread: the batch of commands RunUrgentCommands is running and the next one of it. A command that
	// waits (ExecuteWhile) runs the rest of its batch before anything that arrived later.
	std::vector<Common::UniqueFunction<void>> m_urgent_now;
	size_t                                    m_urgent_next = 0;
	// Command processor thread: runs a command on the execution thread, in operation order, and waits for it.
	void ExecuteSync(Common::UniqueFunction<void>&& command);
	// Thread split by guest queue (start-up switch: file C:/Dev/kyty_threadsplit_on). Role 0 works on
	// the graphics queue and on commands sent to the GPU thread, role 1 on the compute queues. Stage 1:
	// the two take strict turns at the renderer (m_turn), so nothing runs side by side yet.
	static void       ComputeThreadRun(void* data);
	static void       ThreadLoop(GuestGpu* gpu, uint32_t role);
	// A fair lock: whoever asked first gets the next turn. Spins shortly, then sleeps.
	class TurnLock {
	public:
		void Lock();
		// As Lock(), but spins for the pipeline's spin budget before it sleeps (two execution lanes: the holder
		// hands over within a time slice).
		void LockPatient();
		void Unlock();

		[[nodiscard]] uint64_t DiagServing() const noexcept { return m_serving.load(std::memory_order_relaxed); }
		[[nodiscard]] uint64_t DiagNext() const noexcept { return m_next.load(std::memory_order_relaxed); }
		// True with the lock taken when nobody holds or waits for it.
		[[nodiscard]] bool TryLock() noexcept {
			auto serving = m_serving.load(std::memory_order_acquire);
			return m_next.compare_exchange_strong(serving, serving + 1u, std::memory_order_acq_rel);
		}
		[[nodiscard]] bool IsFree() const noexcept {
			return m_next.load(std::memory_order_relaxed) == m_serving.load(std::memory_order_relaxed);
		}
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

	// Pipelined execution. m_emitted is only used by the command processor thread.
	struct GuestWrite {
		uint64_t sequence = 0;
		uint64_t address  = 0;
		uint64_t size     = 0;
		bool     known    = false;
		uint8_t  lane     = 0; // two execution lanes: of the operation
		uint8_t  value[8] = {};
	};
	static constexpr size_t PendingWriteCapacity = 16384;
	bool                            m_pipelined = false;
	Common::SpscQueue<GpuOperation> m_operations {GpuPipelineDepth()};
	// With a resolve stage the command processor's operations go to the resolve thread, which forwards them.
	bool                            m_resolving = false;
	Common::SpscQueue<GpuOperation> m_resolved {GpuPipelineDepth() / 4u};
	Common::ProgressCounter         m_executed;
	uint64_t                        m_emitted = 0;
	// Command processor thread: a ring of the writes of operations that may not have executed yet, oldest first.
	std::unique_ptr<GuestWrite[]> m_pending_writes;
	size_t                        m_pending_first = 0;
	size_t                        m_pending_count = 0;
	void                          ForgetExecutedWrites();
	std::mutex                                m_urgent_mutex;
	std::vector<Common::UniqueFunction<void>> m_urgent_commands;
	std::atomic_uint32_t                      m_urgent_pending {0};
	HW::Context                               m_neutral_context;
	HW::UserConfig                            m_neutral_user_config;
	HW::Shader                                m_neutral_shaders;
	GpuRegisterState                          m_neutral_state;
	std::jthread                              m_executor;
	// Two execution threads (start-up switch: file C:/Dev/kyty_exec2_on or KYTY_EXEC2=1; needs the resolve thread).
	// Lane 0 executes the graphics queue's operations, lane 1 the compute queues'. Each lane keeps its own order;
	// an operation also waits for the operation of the OTHER lane its `after` names. Strict order (stage 1): that is
	// the last one emitted before it, so the lanes take turns. Free order (stage 2A, run-time file
	// C:/Dev/kyty_exec2free_on): only the one a guest synchronisation names (a wait or condition the command
	// processor decided on a write of the other lane that had not executed), and all of them for host commands.
	// The lane that executes holds the renderer (m_turn); commands from other threads run on whichever lane holds
	// it, in their order. Nothing runs side by side yet.
	void ExecutionLane(uint32_t lane);

public:
	// Command processor thread: a wait or condition of the lane's queue was decided on guest memory.
	void NoteDecision(uint32_t lane) noexcept { m_sync_decided[lane & 1u] = true; }

private:
	// A lane that handed the renderer over inside an operation (PauseRelease) wants it back: the lane that holds it
	// lets it in after its current operation.
	std::atomic<uint32_t> m_pause_back {0};
	// Lane thread: waits until the other lane executed `after`; false to look at commands from other threads first.
	bool WaitForLane(uint32_t other, uint64_t after);
	// Raises m_executed to the sequence up to which EVERY operation has executed.
	void                                 PublishPrefix();
	[[nodiscard]] bool                   WriteExecuted(const GuestWrite& write) const;
	bool                                 m_exec2 = false;
	// Two command streams (start-up: KYTY_EXEC2_STREAMS=1, or 2 = with reserved ticks; the file
	// C:/Dev/kyty_exec2streams_on = 2): lane 1 is the renderer's second recorder and records into a command buffer
	// of its own. Still one renderer lock: this is the stream machinery under the pipeline, not yet side by side.
	bool                                 m_exec_streams = false;
	Common::SpscQueue<GpuOperation>      m_resolved1 {GpuPipelineDepth() / 4u}; // lane 1
	std::atomic<uint32_t>                m_exec_handover {0};             // lanes waiting for the other sleep on it
	std::atomic<uint32_t>                m_exec_sleepers {0};
	std::array<std::atomic<uint64_t>, 2> m_lane_done {};   // last operation the lane executed
	std::array<std::atomic<uint64_t>, 2> m_lane_next {};   // its next one, 0 when its queue was empty
	std::array<std::atomic<uint64_t>, 2> m_lane_pushed {}; // resolve thread: last one handed to the lane
	std::atomic<uint64_t>                m_routed {0};     // resolve thread: last one handed to any lane
	// Command processor thread: the last operation emitted per lane, and per lane the newest operation of the other
	// lane a guest synchronisation of its queues named.
	std::array<uint64_t, 2> m_last_emitted {};
	std::array<uint64_t, 2> m_sync_after {};
	std::array<uint64_t, 2> m_sync_emitted {}; // the m_sync_after the lane's last emitted operation carried
	// A wait or condition of the queue read guest memory (CommandProcessor::ReadDecision): its next operation is a
	// sync point whoever wrote that memory - a label of the other queue that executed already is read from the
	// queued labels (ReadLabel) and leaves no trace in m_sync_after.
	std::array<bool, 2> m_sync_decided {};
	std::jthread                    m_executor1;
	std::jthread                              m_resolver;
	std::jthread    m_thread;
	std::jthread    m_compute_thread;

	friend class CommandProcessor;
};
} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_ */
