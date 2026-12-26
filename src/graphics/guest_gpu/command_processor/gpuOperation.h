#ifndef GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_GPU_OPERATION_H
#define GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_GPU_OPERATION_H

// Staged GPU pipeline, first stage: the unit of work a command processor hands to the execution side.
// Design and parts of the code ported from the KytyPS5-GTA fork (TheCruZ; taken from simnJS/KytyPS5-GTA,
// GPL-2.0) and adapted to this tree.

#include "common/inlineFunction.h"
#include "graphics/host_gpu/renderer/render.h"

#include <cstdint>

namespace Libs::Graphics {

class CommandProcessor;

namespace HW {
class Context;
class UserConfig;
class Shader;
} // namespace HW

// The register state a draw or a dispatch reads when it executes: the command processor's live registers
// without a pipeline, snapshots of them with one.
struct GpuRegisterState {
	HW::Context*    context     = nullptr;
	HW::UserConfig* user_config = nullptr;
	HW::Shader*     shaders     = nullptr;
};

// NUM_INSTANCES as the command processor last set it. Indirect draws also leave an instance count, from
// arguments read when they execute; `sequence` counts the NUM_INSTANCES packets (and resets), so an execution
// can tell which of the two came last.
struct GpuNumInstances {
	uint32_t value    = 1;
	uint64_t sequence = 0;
};

// The SH registers (user SGPRs) a draw-indirect packet writes its offsets to, or Pm4::SH_NOP.
struct IndirectDrawRegisters {
	uint32_t vertex_offset;
	uint32_t instance_offset;
	uint32_t index_offset;
	uint32_t draw_index;
};

// A draw-indirect packet with the command processor state it uses. The records and the count are read when
// the draw executes: earlier GPU work may write them.
struct GpuDrawIndirectArgs {
	uint64_t                 args_base         = 0;
	uint32_t                 data_offset       = 0;
	uint32_t                 max_count         = 1;
	const volatile uint32_t* count_addr        = nullptr;
	uint32_t                 stride            = 0;
	uint32_t                 index_buffer_size = 0;
	uint32_t                 index_type        = 0;
	bool                     indexed           = false;
	uint64_t                 index_base        = 0;
	IndirectDrawRegisters    registers {};
};

struct GpuDispatchArgs {
	uint32_t thread_group_x = 0;
	uint32_t thread_group_y = 0;
	uint32_t thread_group_z = 0;
	uint32_t mode           = 0;
	uint64_t args_addr      = 0; // Indirect dispatches.
};

// Callbacks of queued operations live in the operation itself; larger ones go to the heap.
using GpuCallback = Common::InlineFunction<96>;

// Staged pipeline: how many operations the command processor may be ahead of the execution (the operations
// queue; the resolved queues hold a quarter of it, the register snapshot rings at least as many). Start-up:
// KYTY_PIPE_DEPTH, a power of two from 256 (the default) to 65536. With two execution lanes a deep pipeline lets
// the one command processor thread get past a long submission of one guest queue to the other queue's work.
[[nodiscard]] size_t GpuPipelineDepth() noexcept;

enum class GpuOperationKind : uint8_t {
	DrawIndex,
	DrawAuto,
	DrawIndirect,
	DispatchDirect,
	DispatchIndirect,
	// Any other guest-visible effect or renderer work, in command order.
	Callback,
};

// One unit of emulated GPU work produced by a command processor. Operations execute in the order the command
// processors produce them; every effect of a command buffer on the renderer or on what the guest sees
// (draws, dispatches, labels, interrupts, flips, memory writes) is an operation.
struct GpuOperation {
	GpuOperationKind  kind      = GpuOperationKind::Callback;
	CommandProcessor* processor = nullptr;
	// Position in the stream of a pipelined GPU (GuestGpu::EmitOperation), 0 without one.
	uint64_t         sequence = 0;
	GpuRegisterState state;
	GpuNumInstances  num_instances;
	// A packet that ends the buffer cache's draw window was processed since the operation before.
	bool end_draw_window = false;
	// Draws: what the resolve thread resolved ahead, if anything (RenderExecutor::ResolveDrawAhead).
	void* resolved = nullptr;
	// Two execution lanes (GuestGpu, exec2): the operation of the OTHER lane that must have executed before this
	// one starts (0: none); a host command comes after every operation emitted before it.
	uint64_t after   = 0;
	bool     barrier = false;
	// Two execution lanes, free order: the first operation its queue emitted after a guest synchronisation with the
	// other queue (`after` names a newer operation than before). What it and its successors record must reach the
	// GPU after the other lane's work up to `after` - see GuestGpu::ExecutionLane.
	bool sync_point = false;
	// [diag] KYTY_DIAG_IDLE=1: when the guest enqueued the operation's submission (0: a submission taken up again
	// after it waited for guest memory), when the command processor took it, and when it emitted the operation.
	uint64_t diag_enqueue_ns = 0, diag_pick_ns = 0, diag_emit_ns = 0;
	// [diag] queue trace (C:/Dev/kyty_trace_on): the unit of the command processor's work that emitted it.
	uint32_t diag_unit = 0;
	union {
		DrawIndexArgs       draw_index;
		DrawAutoArgs        draw_auto;
		GpuDrawIndirectArgs draw_indirect;
		GpuDispatchArgs     dispatch;
	};
	GpuCallback callback;

	GpuOperation(): draw_index {} {}
};

} // namespace Libs::Graphics

#endif // GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_GPU_OPERATION_H
