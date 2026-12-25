#ifndef GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_COMMAND_PROCESSOR_H
#define GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_COMMAND_PROCESSOR_H

#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "graphics/guest_gpu/command_processor/gpuOperation.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace Libs::Graphics {

class GuestGpu;

bool TestWaitRegMemValue(uint64_t value, uint64_t ref, uint64_t mask, uint32_t func);

enum class Pm4ProcessResult { Complete, Blocked };

enum class ContextStateOperation : uint32_t {
	Clear     = 0,
	Push      = 1,
	Pop       = 2,
	PushClear = 3,
};

class Pm4Execution {
public:
	[[nodiscard]] bool MadeProgress() const noexcept { return m_made_progress; }
	// A packet suspended for a queue yield: the host tick whose completion lets it run again (0: none).
	[[nodiscard]] uint64_t TakeWakeTick() noexcept {
		const auto tick = m_wake_tick;
		m_wake_tick     = 0;
		return tick;
	}

private:
	friend class CommandProcessor;

	struct BufferCursor {
		std::span<const uint32_t> commands;
		uint32_t                  offset_dw = 0;
	};

	std::vector<BufferCursor> m_buffer_stack;
	std::span<const uint32_t> m_next_buffer;
	bool                      m_chain         = false;
	bool                      m_suspended     = false;
	bool                      m_made_progress = false;
	uint64_t                  m_wake_tick     = 0;
};

// The handlers of the PM4 packets are the DECODE side: they keep the register state and the command
// processor's own state, decide (waits, predication, branches) and emit operations (gpuOperation.h). The
// Execute* functions are the EXECUTION side: the only ones that touch the renderer. Without a pipeline an
// operation executes when it is emitted; a pipelined GPU (GuestGpu) runs the two sides on two threads.
class CommandProcessor {
public:
	CommandProcessor(RenderContext& renderer, int interrupt_event_id);
	~CommandProcessor();

	KYTY_CLASS_NO_COPY(CommandProcessor);

	void Reset();
	void ResetQueue(uint32_t op);
	void ApplyContextStateOperation(ContextStateOperation operation);

	// Operations of a pipelined GPU go to its execution thread.
	void AttachPipeline(GuestGpu* gpu) { m_pipeline = gpu; }

	void BufferInit();
	void BufferFlush();
	void BufferWait();
	// Register writes go through these: queued operations keep snapshots of the old values.
	HW::Context& GetCtx() {
		m_ctx_dirty = true;
		return m_ctx;
	}
	HW::UserConfig& GetUcfg() {
		m_ucfg_dirty = true;
		return m_ucfg;
	}
	HW::Shader& GetShCtx() {
		m_sh_ctx_dirty = true;
		return m_sh_ctx;
	}

	void SetIndexType(uint32_t index_type_and_size);
	void SetIndexBaseAddress(uint64_t index_base_addr);
	void SetIndexBufferSize(uint32_t index_buffer_size);
	void SetDrawIndirectArgsBaseAddress(uint64_t draw_indirect_args_base_addr);
	void SetDispatchIndirectArgsBaseAddress(uint64_t dispatch_indirect_args_base_addr);
	[[nodiscard]] uint64_t GetDispatchIndirectArgsBaseAddress() const {
		return m_dispatch_indirect_args_base_addr;
	}
	void SetNumInstances(uint32_t num_instances);
	void DrawIndex(DrawIndexArgs args);
	void DrawIndexOffset(uint32_t index_offset, uint32_t index_count);
	void DrawIndexAuto(DrawAutoArgs args);
	void DrawIndirectMulti(uint32_t data_offset, uint32_t max_count_or_count,
	                       const volatile uint32_t* count_addr, uint32_t stride_in_bytes,
	                       IndirectDrawRegisters registers, uint32_t draw_initiator, bool indexed);
	void ReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address, uint64_t data,
	                uint32_t interrupt_context_id, bool gl2_writeback);
	void WriteBackImages();
	void Flip(int handle, int index, int flip_mode, int64_t flip_arg);
	void PrepareCpuFlip(uint64_t request_id);
	void DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z,
	                    uint32_t mode);
	void DispatchIndirect(uint64_t args_addr, uint32_t mode);
	void WaitFlipDone(const uint64_t* label);
	void ProcessPssr(const Pssr::Request& request);
	void TriggerEvent(uint32_t event_type, uint32_t event_index, uint64_t event_address = 0);
	void RunGarbageCollector();
	// Runs a host command in operation order.
	void EmitHostCommand(GpuCallback&& callback) {
		m_emit_barrier = true;
		EmitCallback(std::move(callback));
	}

	void WaitForRewind(bool valid);

	template <typename T>
	void WaitRegMem(uint32_t func, const T* addr, T ref, T mask, uint32_t wait_op);
	void MemSemaphore(uint64_t* counter, bool signal, bool write);
	void WriteData(uint64_t dst, const uint32_t* src, uint32_t dw_num, uint32_t write_control);
	void WriteReferenceClock(uint64_t dst_address, uint32_t num_bytes);
	void GetLodStats(volatile uint32_t* dst, uint32_t size, bool reset);
	void DmaData(uint8_t dst_sel, uint64_t dst_address_or_offset, uint8_t src_sel,
	             uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes);
	void SetPredication(uint32_t condition, uint32_t op, uint32_t wait_op,
	                    const volatile void* address);
	[[nodiscard]] bool ShouldSkipPredicatedPackets() const { return m_predicate_skip; }
	// Guest memory the command processor decides on (conditional execution, branches) as a serial GPU would
	// read it at this point of the stream: after the earlier operations that write it.
	template <typename T>
	[[nodiscard]] T ReadDecisionValue(uint64_t address);

	Pm4ProcessResult Process(Pm4Execution& execution, std::span<const uint32_t> commands);
	void             ProcessIndirectBuffer(std::span<const uint32_t> commands, bool chain);

	// Executes an operation this command processor produced.
	void Execute(GpuOperation& operation);

	[[nodiscard]] bool IsAsyncComputeQueue() const { return m_interrupt_event_id >= 0x20; }

private:
	void ProcessPm4(Pm4Execution& execution);
	void YieldAfterDispatch();
	// Draw look-ahead: runs the register packets and draws that follow in this buffer once without
	// drawing, so that the draws' SRT walks are queued for worker threads, then restores the state.
	void ScanDrawWindow(std::span<const uint32_t> commands, uint32_t offset_dw);
	void SuspendPm4();
	void                CountDraw();
	const void*         IndexAddress(uint32_t first_index) const;
	static const void*  IndexAddress(uint64_t base, uint32_t type_and_size, uint32_t first_index);
	CommandScheduler&   GetScheduler() const { return m_renderer.GetCommandScheduler(); }
	CommandBuffer&      CurrentBuffer() { return GetScheduler().Current(); }
	// The guest queue of this processor as GuestGpu numbers them: 0 graphics, 1.. compute.
	[[nodiscard]] uint32_t QueueIndex() const {
		return m_interrupt_event_id == 0 ? 0u : static_cast<uint32_t>(m_interrupt_event_id - 0x20 + 1);
	}

	// Decode side: operations carry the register state and the command processor state they need.
	[[nodiscard]] GpuOperation     MakeOperation(GpuOperationKind kind);
	[[nodiscard]] GpuRegisterState SnapshotState(uint64_t sequence);
	// Both return the sequence of a pipelined operation, 0 once it executed.
	uint64_t Emit(GpuOperation&& operation);
	uint64_t EmitCallback(GpuCallback&& callback);
	// Emits the callback and returns once it executed.
	void RunOnExecution(GpuCallback&& callback);
	// The guest memory an emitted operation writes, with the value when the command processor knows it.
	void NoteGuestWrite(uint64_t sequence, uint64_t address, uint64_t size, const void* value = nullptr);
	template <typename T>
	T ReadDecision(const T* addr);

	// Execution side, in operation order. Only these touch the renderer.
	[[nodiscard]] uint32_t ResolveNumInstances(const GpuOperation& operation);
	void ExecuteDrawIndex(const GpuOperation& operation);
	void ExecuteDrawAuto(const GpuOperation& operation);
	void ExecuteDrawIndirect(const GpuOperation& operation);
	void PatchIndirectDrawOffsets(const GpuOperation& operation, uint32_t vertex_offset, uint32_t instance_offset,
	                              uint32_t first_index, uint32_t draw_index);
	void ExecuteDispatch(const GpuOperation& operation, uint32_t thread_group_x, uint32_t thread_group_y,
	                     uint32_t thread_group_z, uint32_t mode);
	void ExecuteDispatchIndirect(const GpuOperation& operation);
	void ExecuteReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address, uint64_t data,
	                       uint32_t interrupt_context_id, bool gl2_writeback);
	void ExecuteWriteBackImages();
	void ExecuteTriggerEvent(uint32_t event_type, uint32_t event_index, uint64_t event_address);
	void ExecuteWriteData(uint64_t dst, const uint32_t* src, uint32_t dw_num, uint32_t write_control);
	void ExecuteDmaData(bool dst_gds, uint64_t dst_address_or_offset, uint8_t src_sel, bool src_gds,
	                    uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes);

	// Copies of the register state for operations a pipelined GPU has not executed yet. A slot is overwritten
	// only after the last operation that uses it executed. Slots start on cache lines of their own.
	template <typename T>
	struct SnapshotRing {
		static size_t Size() noexcept { return GpuPipelineDepth() > 512u ? GpuPipelineDepth() : 512u; }
		struct alignas(64) Slot {
			T value;
		};
		std::unique_ptr<Slot[]>     slots;
		std::unique_ptr<uint64_t[]> last_use;
		size_t                      current = Size();
		size_t                      next    = 0;
	};
	template <typename T>
	T* Snapshot(SnapshotRing<T>& ring, const T& live, bool& dirty, uint64_t sequence);

	RenderContext& m_renderer;
	GuestGpu*      m_pipeline = nullptr;

	// Command processor state, written by the decode side only.
	HW::Context    m_ctx;
	std::optional<HW::Context> m_saved_ctx;
	HW::UserConfig m_ucfg;
	HW::Shader     m_sh_ctx;
	uint32_t       m_index_type_and_size              = 0;
	uint32_t       m_index_buffer_size                = 0;
	uint64_t       m_index_base_addr                  = 0;
	uint64_t       m_draw_indirect_args_base_addr     = 0;
	uint64_t       m_dispatch_indirect_args_base_addr = 0;
	GpuNumInstances m_num_instances;
	bool            m_ctx_dirty       = true;
	bool            m_emit_barrier    = false; // the next operation made is a host command (EmitHostCommand)
	bool            m_ucfg_dirty      = true;
	bool            m_sh_ctx_dirty    = true;
	bool            m_end_draw_window = false;
	SnapshotRing<HW::Context>    m_ctx_snapshots;
	SnapshotRing<HW::UserConfig> m_ucfg_snapshots;
	SnapshotRing<HW::Shader>     m_sh_ctx_snapshots;

	const int      m_interrupt_event_id;
	const uint32_t m_flush_draws    = Config::GetFlushDraws();
	bool           m_predicate_skip = false;
	// Draw look-ahead: set while scanning, and the packets the last scan covered.
	bool            m_scan       = false;
	const uint32_t* m_scan_begin = nullptr;
	const uint32_t* m_scan_end   = nullptr;
	struct ScanState;
	std::unique_ptr<ScanState> m_scan_state;

	// Execution side state.
	uint32_t m_draws                       = 0; // Since the buffer start or CountDraw's flush
	uint64_t m_synthetic_occlusion_counter = 0;
	// The instance count an indirect draw left: the address of its last record's count, read only when a
	// later draw inherits it, and the NUM_INSTANCES sequence it was executed under.
	bool     m_exec_instances_valid    = false;
	uint64_t m_exec_instances_sequence = 0;
	uint64_t m_exec_instances_addr     = 0;
	uint32_t m_exec_instances          = 1;
	// Pipelined indirect draws whose offsets go to user registers: the patched copy of the snapshot.
	std::unique_ptr<HW::Shader> m_indirect_shaders;
};

} // namespace Libs::Graphics

#endif // GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_COMMAND_PROCESSOR_H
