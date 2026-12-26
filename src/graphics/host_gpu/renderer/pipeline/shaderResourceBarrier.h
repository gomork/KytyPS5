#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SHADERRESOURCEBARRIER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SHADERRESOURCEBARRIER_H_

#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/graphicContext.h"

#include <array>
#include <span>
#include <string>
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

namespace Libs::Graphics {

struct ShaderStageRuntime;

vk::ShaderStageFlagBits NativeShaderStage(ShaderType stage);
vk::PipelineStageFlags  ShaderPipelineStages(vk::ShaderStageFlags stages);
vk::MemoryBarrier       MakeShaderWriteDependency();
vk::BufferMemoryBarrier MakeGdsDependency(vk::Buffer buffer);
bool HasShaderBufferWrites(const ShaderStageRuntime& runtime);
void ShaderAccessBarrier(CommandRecorder vk_buffer, vk::PipelineStageFlags source_stages);
void ShaderWriteHazardBarrier(CommandRecorder vk_buffer,
                              vk::PipelineStageFlags destination_stages);
void ShaderWriteBarrier(CommandRecorder vk_buffer, vk::PipelineStageFlags source_stages);

// Compute dispatch batch. Every compute dispatch used to be fenced: a barrier from all commands
// before a writing one and a barrier to all commands after each. On AMD such a barrier waits
// for the compute shaders in flight, so the GPU ran one dispatch at a time; Wolverine issues
// about 25,000 a second, most of them one wave, and separates only one in nine with a sync of
// its own. Plain dispatches (buffers only, no address writes, GDS, shared memory or images) now
// form a batch without barriers between them: a dispatch that reads a range the batch wrote, or
// writes one it read or wrote, gets a compute-to-compute barrier first, the guest's own
// CS_PARTIAL_FLUSH does the same, and the batch is closed by the old closing barrier before any
// other recorded command (CommandBuffer::Handle()), a render pass, or the end of the command
// buffer. Idea from the PaN1C27 fork of KytyPS5 (commit 4ec7d365, "replace per-dispatch global
// barriers with PM4 compute sync"); here the dependencies are tracked by range as well.
// Off with the file C:/Dev/kyty_computebatch_off.
struct ComputeAccess {
	uint64_t address = 0;
	uint64_t size    = 0;
	bool     written = false;
};
// [diag] Dispatch sequence: with the file C:/Dev/kyty_dispatch_seq_on the next 60000 events of the compute
// dispatch stream go to C:/Dev/kyty_dispatch_seq<n>.txt (n counts the traces of the run; remove the file and set it
// again for another): what the guest issues in which order, where it syncs, and which of our own recordings (fills,
// count conversions, barriers) stand between two dispatches.
[[nodiscard]] bool DiagSeqOn();
void               DiagSeq(const char* format, ...);
// Chain dispatches side by side (with the staged pipeline; off while the file C:/Dev/kyty_chainpar_off exists,
// polled, or with KYTY_CHAINPAR=0; measured 2026-12-24 in one boot: +21..30% fps, GPU time per operation
// -29..35%). Wolverine issues each
// shader of its per-object chain for all objects in a row, with its own sync only between the runs (trace of
// 2026-12-24), so a run could execute side by side; what kept every dispatch apart was ours. The parts (bits;
// [diag] KYTY_CHAINPAR=<mask> takes a subset):
//  1  flat DWORDs the walker left to the GPU are read by address in the shader (ShaderInfo::flat_by_address)
//     instead of copied into the uploaded table between two barriers;
//  2  GPU-held thread counts are converted for the whole run of dispatches at its first one (the operations
//     that follow are known: GpuPeekOperation), with one barrier, and such dispatches join a batch;
//  4  consecutive dispatches of ONE program do not conflict with each other in a batch: the guest issues them
//     without a sync between, on the console they run side by side;
//  8  linked programs (function code) join batches like plain ones.
// Nothing is reordered: only barriers go.
[[nodiscard]] uint32_t ChainParallel();
[[nodiscard]] bool ComputeBatchEnabled();
[[nodiscard]] bool ComputeBatchPending();
// Records the dispatch about to be issued: the barrier it needs, then its accesses.
// reads_anything: it can read memory outside its buffers (device-address loads).
// program: its shader hash (0: none), for ChainParallel's same-program runs.
void ComputeBatchDispatch(CommandRecorder vk_buffer, std::span<const ComputeAccess> accesses, bool reads_anything,
                          uint64_t program = 0);
// A guest compute sync point: what follows must see what the batch wrote.
void ComputeBatchSync(CommandRecorder vk_buffer);
// While alive, CommandBuffer::Handle() leaves the batch open (a dispatch of it is being recorded).
class ComputeBatchScope {
public:
	ComputeBatchScope();
	~ComputeBatchScope();
	ComputeBatchScope(const ComputeBatchScope&)            = delete;
	ComputeBatchScope& operator=(const ComputeBatchScope&) = delete;

private:
	bool m_plain_watch = false;
};

// Second host queue, stage 2 bookkeeping (MEASURE ONLY so far: nothing is submitted differently).
// A compute-queue command buffer could run without waiting for unfinished graphics-queue buffers
// if (a) it holds only batched compute dispatches, whose buffer ranges are known, and buffer
// uploads, and (b) none of those ranges was modified on the GPU by an unfinished graphics-queue
// buffer (a written binding, an upload, a fill, a copy, a merge). "[diag] queue2 sizing 2s" says
// how many qualify.
void CommandBufferBegin(uint64_t tick = 0); // a new command buffer starts recording (tick: the one it will get)

// Second host queue, overlap (MEASURE ONLY so far; file C:/Dev/kyty_overlap_measure): what the command
// buffer being recorded touches, so that a compute-queue buffer need only wait for the newest unfinished
// graphics-queue buffer it conflicts with. Guest buffer ranges are tracked per queue in 64 KiB blocks
// (last write tick, last read tick): a write conflicts with the other queue's reads and writes, a read
// with its writes. Shaders that address memory directly count as reading (or writing) anywhere. Any use
// of an image conflicts with the other queue's last use of it. Anything else the queues share is
// reported with OverlapNoteShared and keeps the full order.
void OverlapNoteBuffer(uint64_t vaddr, uint64_t size, bool write); // bound to a shader
void OverlapNoteCopy(uint64_t vaddr, uint64_t size, bool write);   // copied by the emulator
void OverlapNoteCopyAs(uint64_t vaddr, uint64_t size, bool write, const char* why); // [diag] with a named reason
void OverlapNoteAnywhere(bool write);
void OverlapNoteProgram(uint64_t shader_hash); // [diag] KYTY_DIAG_ORDER: the shader the next notes belong to
void OverlapNoteReadsEverything();
void OverlapNoteImmediateLabel();
// The image heap: its users sample images that are not transited per use, through index tables the
// emulator updates in place. A user follows the other queue's table updates and image transitions; an
// update follows its users and updates; a transition follows its users.
void OverlapNoteHeapUse();
void OverlapNoteHeapUpdate();
void OverlapNoteImageTransition();
void OverlapNoteImage(std::array<uint64_t, 2>& last_use);
void OverlapNoteShared(const char* what);
void OverlapSizing(uint64_t tick, uint64_t done);
// [diag] Why the buffer OverlapSizing saw last keeps (or does not keep) the full order: a literal.
[[nodiscard]] const char* OverlapLastCategory();
// Overlap for real (OPT-IN: file C:/Dev/kyty_queue2_overlap, with kyty_queue2_on and kyty_queue2_lanes):
// the tick of the graphics queue the open compute-queue buffer has to wait for. `newest` is the
// graphics queue's newest unfinished buffer, which is also the answer whenever the buffer holds an
// undeclared recorder or a shared resource, and for the first seconds after the switch appears.
[[nodiscard]] uint64_t OverlapDependency(int lane, uint64_t newest);
// While alive, taking the command buffer's handle does not end its "plain work only" state: for
// buffer uploads.
class CommandBufferPlainScope {
public:
	CommandBufferPlainScope();
	~CommandBufferPlainScope();
	CommandBufferPlainScope(const CommandBufferPlainScope&)            = delete;
	CommandBufferPlainScope& operator=(const CommandBufferPlainScope&) = delete;

private:
	bool m_plain_watch = false;
};
// A range of guest memory whose buffer-cache copy the command buffer being recorded modifies.
void NoteCacheModification(uint64_t vaddr, uint64_t size, uint64_t tick);
// At a command buffer's submission: counts what it could have skipped (tick: its own; done: the
// newest tick known finished).
void DiagQueue2Sizing(uint64_t tick, uint64_t done);
// [diag] The kinds of other work in the command buffer being recorded (0: plain; UINT32_MAX: kinds
// are not being collected, see C:/Dev/kyty_queue2_reasons), and a kind set's names.
[[nodiscard]] uint32_t    CommandBufferOtherWork();
[[nodiscard]] std::string CommandBufferOtherWorkNames(uint32_t kinds);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_SHADERRESOURCEBARRIER_H_
