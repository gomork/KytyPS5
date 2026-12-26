#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_

#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "common/common.h"
#include "common/threads.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/renderer/dynamicState.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/render.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace Libs::Graphics {

// [diag] Prints the KYTY_DIAG_MESH_COUNT counters (renderContext.cpp); for device-lost exits.
void DiagMeshCountersOnDeviceLost();
void DiagReportDeviceFault(GraphicContext& graphics); // [diag] VK_EXT_device_fault report
// [diag] GPU breadcrumbs (VK_AMD_buffer_marker, KYTY_BREADCRUMBS=1): a top-of-pipe marker before and a
// bottom-of-pipe marker after each guest dispatch and draw; after a device loss the report lists the
// work that started and never finished.
void     DiagBreadcrumbInit(GraphicContext& graphics);
uint32_t DiagBreadcrumbBegin(CommandRecorder buffer, uint32_t kind, uint64_t a, uint64_t b, uint32_t x, uint32_t y,
                             uint32_t z);
void     DiagBreadcrumbEnd(CommandRecorder buffer, uint32_t id);
void     DiagBreadcrumbReport();
// [diag] GPU time of draws, reported in "[diag] gpu compute time" (renderCompute.cpp).
int  DiagGpuDrawTimerBegin(RenderContext& context, CommandRecorder buffer, uint64_t hash = 0);
// Before a render pass begins: resets timer queries for its draws (a reset is not allowed inside).
void DiagGpuDrawTimerArm(RenderContext& context, CommandRecorder buffer);
void DiagGpuDrawTimerEnd(CommandRecorder buffer, int pair);
// [diag] GPU time of a recorder that is neither a draw nor a dispatch (copies, uploads, readbacks,
// clears...), by name, with the GPU timers on: "[diag] gpu time by recorder". Not inside a render pass
// (the queries are reset in the buffer), and not nested: the outermost scope counts.
class CommandScheduler;
class DiagGpuScope {
public:
	DiagGpuScope(CommandScheduler& scheduler, const char* name);
	~DiagGpuScope();
	DiagGpuScope(const DiagGpuScope&)            = delete;
	DiagGpuScope& operator=(const DiagGpuScope&) = delete;

private:
	CommandScheduler& m_scheduler;
	int               m_pair = -1;
	bool              m_counted = false;
};

class CommandScheduler {
public:
	CommandScheduler(RenderContext& context, GraphicContext& graphics);
	~CommandScheduler();
	KYTY_CLASS_NO_COPY(CommandScheduler);

	void           Begin(HW::Context& registers, HW::UserConfig& user_config, HW::Shader& shaders);
	void           EndRendering() { Cmd().EndRendering(); }
	void           Flush();
	// Shader writes in the current command buffer must reach host-visible memory once it
	// completes (write tracking reads its bitmap on the CPU): a barrier to HOST_READ ends it.
	void           RequestHostReadBarrier() noexcept { HostRead() = true; }
	void           Flush(SubmitInfo& submit);
	void           Finish();
	CommandBuffer& BeginCommand();
	uint64_t       Submit(SubmitInfo submit = {});
	// Deferred callbacks can observe an externally owned drain, but cannot initiate shutdown:
	// the priority runner cannot join itself.
	void                      Shutdown();
	void                      Wait(uint64_t tick);
	// As Wait, for a caller whose own command buffer holds nothing and who keeps no cache state across
	// the wait: its thread gives the renderer (and its holds on the context mutex) to the other guest
	// queue thread meanwhile (thread split; see SetRendererPause).
	void                      WaitPaused(uint64_t tick);
	// For a caller that hands the renderer over itself (the buffer cache's sync download): submits every
	// open buffer up to the tick, as Wait does, and says whether the caller's thread may hand over now
	// (its own command buffer then holds nothing).
	[[nodiscard]] bool        SubmitForHandOver(uint64_t tick);
	// WaitPriorityOperations without the submissions: for a thread that has handed the renderer over.
	void                      WaitPriorityOperationsRaw(uint64_t tick);
	void                      PopPendingOperations();
	void                      DrainPriorityOperations();
	void                      WaitPriorityOperations(uint64_t tick);
	// Guest-memory completions use the priority queue; normal callbacks maintain GPU resources.
	void                      DeferOperation(Common::UniqueFunction<void>&& operation);
	void                      DeferPriorityOperation(Common::UniqueFunction<void>&& operation);
	// For an operation that depends only on the work recorded BEFORE it (a guest label or
	// interrupt): while the open command buffer holds nothing, it follows the previous buffer.
	void                      DeferLabelOperation(Common::UniqueFunction<void>&& operation);
	// The flush at the end of a guest submission: a command buffer that holds nothing and that
	// nothing waits for is not submitted. Returns whether it submitted.
	bool                      FlushIfRecorded();
	// Compute lane on the compute-only queue (run-time switch: file C:/Dev/kyty_asyncqueue_route, with the
	// start-up switch). A dispatch says, before anything is bound or recorded for it, whether it may
	// run there (no images: such a queue takes no image transitions of render targets and no graphics
	// stages). OnFirstUse: the first recorder of a buffer that no dispatch chose the lane for.
	void                      SelectDispatchLane(bool safe);
	void                      OnFirstUse();
	void                      RequireMainLane();
	[[nodiscard]] bool        HasPendingPriorityOperations();
	[[nodiscard]] static bool InDeferredOperation() noexcept;

	[[nodiscard]] bool Active() const noexcept { return Cmd().Bound(); }
	// Thread split by guest queue, a recorder per thread (start-up switch: file
	// C:/Dev/kyty_threadsplit_streams, with the split): the compute-queue thread records into a command
	// buffer of its own. First version: whoever takes the renderer submits what the other thread
	// recorded (FlushOtherStream), so at most one of the two buffers holds work and the GPU still gets
	// everything in recording order.
	void               EnableStreams();
	[[nodiscard]] bool Streams() const noexcept { return m_streams; }
	void               FlushOtherStream();
	// Stage 2b-ii-a (start-up switch: file C:/Dev/kyty_threadsplit_reserve, with the recorders): each
	// recorder RESERVES the tick of its open buffer at first use and submits with it, so both buffers
	// can be open with a tick of their own. Ticks stay in submission order (the cache compares them as
	// points in time): before a recorder submits, the other's OLDER tick is submitted first, and a
	// wait for a tick first submits every open buffer up to it. A reserved tick whose buffer recorded
	// nothing is signalled without a command buffer. First policy for the order between the two: a
	// recorder's first use submits what the other recorded (as 2b-i, but lazily).
	void               EnableReservedTicks();
	[[nodiscard]] bool ReservedTicks() const noexcept { return m_reserve; }
	void               SettleRecorder(); // a thread leaves the renderer at the end of a piece of work
	void               DiagStallState(); // [diag] for the stall report: ticks and operation queues, read as they are
	// Stage 2b-ii-b (run-time switch: file C:/Dev/kyty_threadsplit_overlap, with reserved ticks): the two
	// recorders are ordered by CONFLICT, not by first use, so both buffers hold work at once. An access
	// that depends on work in the other recorder's open buffer (the access notes of
	// shaderResourceBarrier.cpp say so) submits that buffer; the caller's own buffer is not submitted
	// for it: if its tick is the older one it takes a newer tick as well (Bump) and keeps the old one
	// unfinished until it is submitted, so its tick is again newer than everything it can meet.
	// Recording thread, the last stage of the staged GPU pipeline (on at start-up unless the file
	// C:/Dev/kyty_recordthread_off exists or KYTY_RECORD_THREAD=0; not with the thread split or the
	// compute-only queue lane). The open
	// command buffer is a stream of recorded commands instead of a Vulkan buffer: a thread of its own
	// replays the stream into Vulkan buffers and submits them in order, so the driver's work for every
	// command and vkQueueSubmit leave the GPU thread. A tick still completes when the GPU finished its
	// buffer; it only reaches the queue a little later than Submit() returns (WaitRecorded for the rare
	// user of the queue that relies on the order of submissions there).
	void               EnableRecordingThread();
	[[nodiscard]] bool RecordingThreadOn() const noexcept { return m_deferred; }
	void               WaitRecorded();
	[[nodiscard]] bool     OverlapPolicy();
	[[nodiscard]] uint64_t OtherOpenFirst() const noexcept { return m_first[1u - Recorder()]; }
	void                   Conflict(const char* why);
	// [diag] Bit 0: the other recorder's command buffer holds recorded work that is not submitted; bit 1: the caller's.
	[[nodiscard]] uint32_t DiagOpenWork() const noexcept;
	void                   NoteSideBySide();
	void                           CheckActive() const;
	CommandBuffer&                 Current();
	// Staged pipeline, resolve thread (thread role 1): the command buffer object it binds the registers of the draw
	// it resolves to. Nothing is recorded into it there. (The second recorder's buffer: not with the thread split.)
	[[nodiscard]] CommandBuffer&   BindResolveBuffer(HW::Context& registers, HW::UserConfig& user_config, HW::Shader& shaders) noexcept {
		m_command1.Bind(registers, user_config, shaders); // (the calling thread's role has a binding of its own)
		return m_command1;
	}
	// The tick the caller's open command buffer will be submitted with. With reserved ticks (below) the
	// first question reserves it for the caller's recorder.
	[[nodiscard]] uint64_t         CurrentTick();
	[[nodiscard]] bool             IsFree(uint64_t tick);
	[[nodiscard]] MasterSemaphore& GetMasterSemaphore() noexcept { return m_master; }
	[[nodiscard]] DynamicState&    GetDynamicState() noexcept { return m_dynamic_state; }
	[[nodiscard]] RenderContext&   Context() const noexcept { return m_context; }
	[[nodiscard]] GraphicContext&  Graphics() const noexcept { return m_graphics; }

private:
	class CommandPool {
	public:
		CommandPool(GraphicContext& graphics, MasterSemaphore& master, uint32_t family);
		~CommandPool();
		KYTY_CLASS_NO_COPY(CommandPool);

		vk::CommandBuffer Commit();
		// The tick the buffer of the last Commit was submitted with (two recorders: it is not the tick
		// that was current at the Commit).
		void              Stamp(uint64_t tick) noexcept { m_ticks[m_last] = tick; }
		// For the recording thread: a buffer that is busy until Retire() gives it the tick of its submission.
		[[nodiscard]] std::pair<vk::CommandBuffer, size_t> CommitDeferred();
		void                                               Retire(size_t index, uint64_t tick);

	private:
		static constexpr size_t GrowStep = 4;

		size_t Grow();

		GraphicContext&                m_graphics;
		MasterSemaphore&               m_master;
		vk::CommandPool                m_pool = nullptr;
		std::vector<vk::CommandBuffer> m_buffers;
		std::vector<uint64_t>          m_ticks;
		size_t                         m_hint = 0;
		size_t                         m_last = 0;
	};

	enum class OperationState { Open, Draining, Closed };

	struct PendingOperation {
		Common::UniqueFunction<void> callback;
		uint64_t                     tick = 0;
	};

	void BeginNext();
	void PriorityOperationsThread(std::stop_token stop);
	void QueueOperation(Common::UniqueFunction<void>&& operation, bool priority, bool label = false);
	[[nodiscard]] bool NothingRecorded() const;
	void RunOperation(Common::UniqueFunction<void>&& operation);

	MasterSemaphore              m_master;
	RenderContext&               m_context;
	GraphicContext&              m_graphics;
	CommandPool                  m_command_pool;
	CommandBuffer                m_command;
	// A recorder per thread: the compute-queue thread's command buffer and its pool.
	CommandBuffer                m_command1;
	std::unique_ptr<CommandPool> m_stream_pool;
	bool                         m_streams = false;
	[[nodiscard]] bool           OnStream1() const noexcept { return m_streams && g_gpu_thread_role == 1u; }
	[[nodiscard]] CommandBuffer&       Cmd() noexcept { return OnStream1() ? m_command1 : m_command; }
	[[nodiscard]] const CommandBuffer& Cmd() const noexcept { return OnStream1() ? m_command1 : m_command; }
	DynamicState                 m_dynamic_state;
	std::array<bool, 2>          m_host_read {}; // per recorder: a closing barrier to HOST_READ is owed
	bool                         m_reserve = false;
	std::array<uint64_t, 2>      m_reserved {}; // per recorder: its open buffer's reserved tick, 0 = none
	// Per recorder: the oldest tick its open buffer holds (m_reserved is the newest; they differ after a
	// Bump). The buffer is submitted with the newest, which finishes them all.
	std::array<uint64_t, 2>      m_first {};
	std::array<uint64_t, 2>      m_last_submitted {}; // per recorder: the newest tick it submitted or signalled
	bool                         m_no_older_first = false; // a conflict submits the other's buffer whatever its tick
	void                         Bump();
	[[nodiscard]] uint32_t       Recorder() const noexcept { return OnStream1() ? 1u : 0u; }
	void                         TakeRendererReserved();
	void                         SubmitOtherRecorder();          // the other recorder's reserved tick: submit or signal
	void                         SignalReserved(uint32_t recorder); // a reserved tick with nothing recorded
	void                         OlderOtherFirst(uint64_t mine);
	[[nodiscard]] bool&          HostRead() noexcept { return m_host_read[OnStream1() ? 1u : 0u]; }
	[[nodiscard]] bool           HostRead() const noexcept { return m_host_read[OnStream1() ? 1u : 0u]; }
	bool m_last_on_compute   = false; // second host queue: where this scheduler's last command buffer went
	// An operation waits for the open command buffer's tick (under m_operation_mutex); per recorder
	// with reserved ticks.
	std::array<bool, 2> m_ops_at {};
	[[nodiscard]] bool& OpsAtTick() noexcept { return m_ops_at[m_reserve ? Recorder() : 0u]; }
	// Compute lane on the compute-only queue: the pool of that family, and whether the open command
	// buffer comes from it. `m_async_armed`: a dispatch chose the lane for the open buffer; without
	// that, whoever records first gets the main family (see OnFirstUse).
	std::unique_ptr<CommandPool> m_async_pool;
	bool                         m_open_async  = false;
	bool                         m_async_armed = false;
	std::array<uint64_t, 8>      m_stream_tick {}; // per guest queue: its newest buffer's tick ...
	std::array<int8_t, 8>        m_stream_lane {}; // ... and the lane that buffer went to
	void SelectLane(bool async);
	void BeginOpenBuffer();
	std::deque<PendingOperation> m_pending_operations;
	std::deque<PendingOperation> m_priority_operations;
	std::mutex                   m_operation_mutex;
	std::condition_variable      m_operation_available;
	std::jthread                 m_priority_thread;
	uint64_t                     m_priority_active_tick = 0; // 0 while none runs
	OperationState               m_operation_state      = OperationState::Open;
	// Recording thread. A submission recorded into the stream: the thread submits it in order.
	struct RecordedSubmit {
		SubmitInfo info;
		uint64_t   tick = 0;
		uint64_t   seq  = 0;           // its place in the order of all submissions (both streams)
		bool       signal_only = false; // a reserved tick nothing was recorded with: the buffer being replayed goes on
	};
	void RecordingThread(uint32_t recorder);
	void SubmitRecorded(uint32_t recorder, vk::CommandBuffer& buffer, size_t buffer_index, const RecordedSubmit& recorded);
	bool                  m_deferred = false;
	CommandChunkQueue     m_chunk_queue;
	CommandStream         m_stream {&m_chunk_queue};
	// The second recorder's stream (two execution lanes with a command stream each).
	CommandChunkQueue     m_chunk_queue1;
	CommandStream         m_stream1 {&m_chunk_queue1};
	std::atomic<uint64_t> m_submit_seq {0}; // submissions handed to the recording threads so far
	std::atomic<uint64_t> m_queued_seq {0}; // ... and given to vkQueueSubmit, in that order
	std::jthread          m_recording_thread;  // declared last: they stop first
	std::jthread          m_recording_thread1;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_
