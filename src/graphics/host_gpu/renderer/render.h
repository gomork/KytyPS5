#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/renderer/upscaler/upscaler.h"
#include "graphics/host_gpu/vulkanCommon.h"

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace Libs::Graphics {

namespace HW {
class Context;
class UserConfig;
class Shader;
} // namespace HW

struct GraphicContext;
struct DrawCallInfo;
struct DrawEmitInfo;
struct DrawIndexBufferSource;
class RenderContext;
class CommandScheduler;
struct RenderExecutorTestAccess;

enum class DrawOffsetSource : uint8_t {
	DrawState,
	IndirectArgs,
};

// Nonzero address: the GPU reads count Vulkan indirect draw records, stride bytes apart.
struct DrawIndirectArgs {
	uint64_t              address = 0;
	uint32_t              count   = 0;
	uint32_t              stride  = 0;
	ShaderIndirectOffsets offsets;
};

struct DrawIndexArgs {
	uint32_t         index_count         = 0;
	const void*      index_addr          = nullptr;
	uint32_t         instance_count      = 0;
	uint32_t         index_type_and_size = 0;
	int32_t          base_vertex         = 0;
	uint32_t         first_instance      = 0;
	DrawOffsetSource offset_source       = DrawOffsetSource::DrawState;
	// With indirect records, index_count is INDEX_BUFFER_SIZE.
	DrawIndirectArgs indirect;
};

struct DrawAutoArgs {
	uint32_t         vertex_count   = 0;
	uint32_t         instance_count = 0;
	uint32_t         first_vertex   = 0;
	uint32_t         first_instance = 0;
	DrawOffsetSource offset_source  = DrawOffsetSource::DrawState;
	DrawIndirectArgs indirect;
};

struct SubmitInfo {
	static constexpr uint32_t MaxSemaphores = 3;

	std::array<vk::Semaphore, MaxSemaphores>          wait_semaphores {};
	std::array<uint64_t, MaxSemaphores>               wait_ticks {};
	std::array<vk::PipelineStageFlags, MaxSemaphores> wait_stages {};
	std::array<vk::Semaphore, MaxSemaphores>          signal_semaphores {};
	std::array<uint64_t, MaxSemaphores>               signal_ticks {};
	uint32_t                                          num_wait_semaphores   = 0;
	uint32_t                                          num_signal_semaphores = 0;

	void AddWait(vk::Semaphore semaphore, uint64_t tick = 1,
	             vk::PipelineStageFlags stage = vk::PipelineStageFlagBits::eAllCommands) {
		EXIT_IF(semaphore == nullptr || num_wait_semaphores >= MaxSemaphores);
		wait_semaphores[num_wait_semaphores] = semaphore;
		wait_ticks[num_wait_semaphores]      = tick;
		wait_stages[num_wait_semaphores++]   = stage;
	}

	void AddSignal(vk::Semaphore semaphore, uint64_t tick = 1) {
		EXIT_IF(semaphore == nullptr || num_signal_semaphores >= MaxSemaphores);
		signal_semaphores[num_signal_semaphores] = semaphore;
		signal_ticks[num_signal_semaphores++]    = tick;
	}
};

// Compute dispatch batch (pipeline/shaderResourceBarrier.h): plain compute dispatches recorded
// without a barrier after each one. The barrier that used to follow every dispatch is recorded
// once, before the next command that is not such a dispatch: every recorder gets the command
// buffer through CommandBuffer::Handle(), which closes an open batch unless a dispatch of the
// batch is being recorded (ComputeBatchScope).
// Thread split, a recorder per thread: what is kept about "the open command buffer" is kept per
// recorder. g_gpu_recorder is the caller's: 1 on the compute-queue thread once it records into a command
// buffer of its own, 0 otherwise (commandScheduler.cpp).
extern thread_local uint32_t g_gpu_recorder;
extern bool                  g_compute_batch_close_due_by[2];
inline bool&                 RecorderBatchCloseDue() noexcept { return g_compute_batch_close_due_by[g_gpu_recorder]; }
void        ComputeBatchClose(CommandRecorder buffer);
bool        ComputeBatchPending();
// Second host queue, stage 2 bookkeeping (pipeline/shaderResourceBarrier.h): while set, the command
// buffer being recorded holds nothing but batched compute dispatches and buffer uploads; any other
// recorder taking the handle clears it.
extern bool  g_cb_plain_watch_by[2];
inline bool& RecorderPlainWatch() noexcept { return g_cb_plain_watch_by[g_gpu_recorder]; }
extern uint64_t g_render_pass_ends; // render passes ended so far (GPU thread)
extern bool     g_open_buffer_async; // the GPU thread's open command buffer is one of the compute-only family
void        CommandBufferHook(CommandRecorder buffer);
// [diag] What is being processed (a guest packet's opcode, and a note set by some paths), for the
// count of what first puts other work into a compute command buffer.
extern uint32_t    g_diag_cb_opcode;
extern const char* g_diag_cb_op;
void               CommandBufferNotePacket(uint32_t opcode); // [diag] a guest packet is processed

// Pipelined GPU, execution thread: the operations that follow the one being executed, as far as the command
// processor has produced them (graphicsRun.cpp). A dispatch's thread counts can be converted for the whole run of
// dispatches it starts (RenderExecutor::RecordThreadDimsConversion).
struct UpcomingOperation {
	uint64_t sequence      = 0; // GpuOperation::sequence
	bool     dispatch      = false;
	bool     indirect      = false;
	uint32_t mode          = 0;
	uint64_t args_addr     = 0;
	uint32_t group_size[3] = {};
};
// False: no operation n places behind the one being executed is known (yet, or the caller is not that thread).
[[nodiscard]] bool GpuPeekOperation(uint32_t n, UpcomingOperation& out);
// The sequence of the operation being executed (0: none, or no pipelined GPU).
[[nodiscard]] uint64_t GpuOperationSequence();
// The lane set, ON BY DEFAULT (off at start-up: KYTY_LANES=0 or the file C:/Dev/kyty_lanes_off): two execution lanes, a
// command stream each with reserved ticks, pipeline depth 8192, free order, and the renderer handed over during download
// waits. Only where the recording thread, the pipeline and the resolve thread are on.
[[nodiscard]] bool GpuLanesPreset();
// Its hand-over part (run-time off: the file C:/Dev/kyty_lanes_handover_off). Call with the renderer.
[[nodiscard]] bool GpuLanesHandOver();
// Two execution lanes with a command stream each (KYTY_EXEC2 + KYTY_EXEC2_STREAMS).
[[nodiscard]] bool GpuExecStreams();
// A pipelined GPU (command processor thread + execution thread) was started.
[[nodiscard]] bool GpuPipelined();

// The caller's place in the thread split by guest queue: 1 on the thread of the compute queues, 0 on
// every other thread (commandScheduler.cpp).
extern thread_local uint32_t g_gpu_thread_role;
// The resolve thread of the staged pipeline (commandScheduler.cpp): a register binding of its own.
extern thread_local bool g_gpu_resolve_thread;

class CommandBuffer {
public:
	~CommandBuffer() = default;

	KYTY_CLASS_NO_COPY(CommandBuffer);

	// With a stream (the recording thread, commandScheduler.h) there is no Vulkan buffer on this side.
	[[nodiscard]] bool IsInvalid() const noexcept { return m_stream != nullptr ? !m_open : m_buffer == nullptr; }

	void BeginRendering(const RenderState& state) const;
	void EndRendering() const;

	// The recorder of the open command buffer: it takes vk::CommandBuffer's calls (commandRecorder.h) and
	// either makes them at once or appends them to the stream the recording thread replays.
	[[nodiscard]] CommandRecorder Handle() const noexcept {
		if (!m_recorded) [[unlikely]] FirstUse();
		m_recorded = true;
		if (RecorderBatchCloseDue() | RecorderPlainWatch()) [[unlikely]] CommandBufferHook(Recorder());
		return Recorder();
	}
	// Whether anything took the handle since the buffer was begun: every recorder goes through
	// Handle(), so a buffer nobody asked for holds no work.
	[[nodiscard]] bool Recorded() const noexcept { return m_recorded; }
	[[nodiscard]] bool Rendering() const noexcept { return m_rendering; } // a render pass is open
	// [diag] The handle without the recorder bookkeeping, for timer stamps around a recorder.
	[[nodiscard]] CommandRecorder RawForDiag() const noexcept { return Recorder(); }
	// The recorder without the bookkeeping of Handle() (the scheduler's own begin/end commands).
	[[nodiscard]] CommandRecorder Recorder() const noexcept {
		return m_stream != nullptr ? CommandRecorder(m_stream) : CommandRecorder(m_buffer);
	}
	void FirstUse() const noexcept; // the buffer's first recorder: its scheduler may still change its lane
	[[nodiscard]] GraphicContext&   GetGraphics() const noexcept { return m_graphics; }
	[[nodiscard]] RenderContext&    GetContext() const noexcept { return m_context; }
	[[nodiscard]] HW::Context&      GetRegisters() const noexcept { return *m_bound[g_gpu_resolve_thread ? 2u : g_gpu_thread_role].registers; }
	[[nodiscard]] HW::UserConfig&   GetUserConfig() const noexcept { return *m_bound[g_gpu_resolve_thread ? 2u : g_gpu_thread_role].user_config; }
	[[nodiscard]] HW::Shader&       GetShaders() const noexcept { return *m_bound[g_gpu_resolve_thread ? 2u : g_gpu_thread_role].shaders; }

private:
	explicit CommandBuffer(CommandScheduler& scheduler);
	void Bind(HW::Context& registers, HW::UserConfig& user_config, HW::Shader& shaders) noexcept {
		m_bound[g_gpu_resolve_thread ? 2u : g_gpu_thread_role] = {&registers, &user_config, &shaders};
	}
	[[nodiscard]] bool Bound() const noexcept { return m_bound[g_gpu_resolve_thread ? 2u : g_gpu_thread_role].registers != nullptr; }

	void Begin();
	void End() const;

	RenderContext&      m_context;
	GraphicContext&     m_graphics;
	vk::CommandBuffer   m_buffer = nullptr;
	// The recording thread's stream instead of a Vulkan buffer, and whether a command buffer is open in it.
	CommandStream*      m_stream = nullptr;
	bool                m_open   = false;
	CommandScheduler*   m_owner  = nullptr;
	mutable bool        m_recorded = false;
	mutable RenderState m_render_state;
	mutable bool        m_rendering   = false;
	// The guest registers the recorders read. Thread split by guest queue: the two threads record
	// into the one open buffer in turns that change between packets, each with its own queue's
	// registers, so there is a binding per thread.
	struct Binding {
		HW::Context*    registers   = nullptr;
		HW::UserConfig* user_config = nullptr;
		HW::Shader*     shaders     = nullptr;
	};
	std::array<Binding, 3> m_bound {};

	friend class CommandScheduler;
};

namespace Pssr {
struct Request;
}

class RenderExecutor {
public:
	explicit RenderExecutor(RenderContext& context): m_context(context) {}
	~RenderExecutor();
	KYTY_CLASS_NO_COPY(RenderExecutor);

	void DispatchDirect(CommandBuffer& buffer, uint32_t thread_group_x, uint32_t thread_group_y,
	                    uint32_t thread_group_z, uint32_t mode, bool async_compute);
	void DispatchIndirect(CommandBuffer& buffer, uint64_t args_addr, uint32_t mode,
	                      bool async_compute);
	// One pass of a dispatch; table-call programs run several (PipelineCache::SplitPassCount).
	void DispatchDirectPass(CommandBuffer& buffer, uint32_t thread_group_x, uint32_t thread_group_y,
	                        uint32_t thread_group_z, uint32_t mode, bool async_compute);
	void DispatchIndirectPass(CommandBuffer& buffer, uint64_t args_addr, uint32_t mode,
	                          bool async_compute);
	// Set while the passes of a split dispatch only look up their programs and start their
	// pipeline builds, before any pass dispatches.
	bool m_split_prefetch = false;
	// Set while a pass of the main loop checks for a missing pipeline (m_split_stalled reports it).
	bool m_split_check_stall = false;
	bool m_split_stalled     = false;
	void RunSplitPasses(const std::function<void()>& dispatch_pass);

	// GPU thread: the last dispatches of this compute shader waited for the GPU themselves (a split dispatch's
	// census).
	[[nodiscard]] static bool DispatchWaits(uint64_t cs_address) noexcept;
	void ProcessPssr(CommandBuffer& buffer, const Pssr::Request& request);

	void PrepareBindings(const ShaderStageRuntime& runtime, PreparedBindings& prepared);
	void                           FindBuffers(std::span<PreparedBindings* const> stages);
	void                           RebindBuffers(PreparedBindings& bindings);
	void                           RebindImages(PreparedBindings& bindings);
	void CommitBindings(CommandBuffer& buffer, vk::PipelineBindPoint pipeline_bind_point,
	                    const PipelineCache::Pipeline&     pipeline,
	                    std::span<PreparedBindings* const> bindings);
	[[nodiscard]] TextureBinding ResolveTexture(const ShaderRecompiler::IR::ImageResource&   resource,
	                                            const ShaderRecompiler::IR::DescriptorValue& value);

private:
	// False, with nothing drawn, when the draw's indirect records need CPU counts.
	bool DrawIndex(CommandBuffer& buffer, const DrawIndexArgs& args);
	bool DrawAuto(CommandBuffer& buffer, const DrawAutoArgs& args);
	// Draw look-ahead (PipelineCache::BeginDrawScan): queues the SRT walks of the draw the registers
	// describe. It changes nothing else; what the draw really does is decided when it executes.
	void ScanDraw(CommandBuffer& buffer, const DrawIndirectArgs& indirect);

public:
	// Staged pipeline, resolve stage. Resolve thread: finds the programs of the draw the registers describe and
	// walks their resources ahead (PipelineCache::ResolveGraphicsPrograms); `indirect`: the draw's records are read
	// by the GPU, with these offsets. Null when nothing was resolved. GPU thread: the resolution the next draw may
	// use (it checks what was read), and its release after the draw.
	[[nodiscard]] void* ResolveDrawAhead(HW::Context& registers, HW::UserConfig& user_config, HW::Shader& shaders,
	                                     const ShaderIndirectOffsets* indirect);
	void                UseResolvedDraw(void* resolved);
	static void         ReleaseResolvedDraw(void* resolved);
	// Several draws of one operation: their resolutions in draw order.
	static void                LinkResolvedDraw(void* resolved, void* next);
	[[nodiscard]] static void* NextResolvedDraw(void* resolved);

private:

	struct GraphicsBindings {
		std::array<PreparedBindings, 3> vertex;
		PreparedBindings                pixel;
	};

	void PrepareGraphicsBindings(std::span<PreparedBindings* const> stages, DrawTargets& targets);
	void ResolveRenderColorTarget(CommandBuffer& buffer, RenderColorInfo& target,
	                              uint32_t render_target_slot, bool ignore_target_mask = false,
	                              bool exact_format = false);
	void ResolveRenderDepthTarget(CommandBuffer& buffer, RenderDepthInfo& target);
	[[nodiscard]] bool DepthStencilCopy(CommandBuffer& buffer);
	[[nodiscard]] bool CopyDepthToColor(CommandBuffer& buffer, const DrawCallInfo& draw,
	                                    const DrawEmitInfo& emit, const DrawRenderState& state);
	[[nodiscard]] bool PrepareDrawRenderState(CommandBuffer& buffer, const DrawCallInfo& draw,
	                                          DrawRenderState& state);
	void               ExecutePreparedDraw(CommandBuffer& buffer, const DrawCallInfo& draw,
	                                       const DrawRenderState& state, const DrawEmitInfo& emit,
	                                       const DrawIndexBufferSource& index_source);
	[[nodiscard]] RenderState AcquireRenderTargets(CommandBuffer& buffer, RenderColorInfo* colors,
	                                               uint32_t color_count, RenderDepthInfo& depth,
	                                               vk::ImageAspectFlags& feedback_aspects,
	                                               std::span<PreparedBindings* const> stages = {});
	[[nodiscard]] bool        ResolveColorTargets(CommandBuffer& buffer);
	[[nodiscard]] bool        ConsumeMetadataColorOperation(CommandBuffer& buffer);
	void                      BindImage(ImageId id, bool storage);
	void                      BindRenderTarget(ImageId id);
	void                      ResetBindings();
	[[nodiscard]] bool        TryConsumeComputeMetaClear(const ShaderComputeInputInfo& input,
	                                                     const CommandBuffer&          buffer);
	[[nodiscard]] bool TryConsumeComputeFill(const ShaderComputeInputInfo& input,
	                                        CommandBuffer& command, uint32_t group_x,
	                                        uint32_t group_y, uint32_t group_z, uint32_t mode);
	[[nodiscard]] bool        Upscale(vk::CommandBuffer command, const Pssr::Request& request,
	                                  Dlss::Inputs& inputs);

	// A null feature is one the upscaler refused or failed.
	struct UpscalerContext {
		uint64_t                           context;
		Dlss::Creation                     creation;
		std::unique_ptr<Upscaler::Feature> feature;
	};

	// GET_LOD_STATS counters since their last reset. With --lod-stats a bound T# with counting
	// enabled counts as sampled at its BASE_LEVEL, clamped when its MIN_LOD lies above that level.
	struct MipStatsCounter {
		uint8_t finest_level = 15; // no samples
		bool    clamped      = false;
		bool    unclamped    = false;
	};

	RenderContext&                        m_context;
	bool                                  m_lod_stats = Config::LodStatsEnabled();
	GraphicsBindings                     m_graphics_bindings;
	// The current draw's targets; PrepareDrawRenderState resolves them again for each draw.
	DrawTargets                           m_targets;
	PreparedBindings                     m_compute_bindings;
	std::vector<ImageId>                  m_bound_images;
	std::vector<vk::DescriptorImageInfo>  m_descriptor_images;
	std::vector<vk::WriteDescriptorSet>   m_descriptor_writes;
	vk::DescriptorSetLayout               m_pssr_descriptor_layout = nullptr;
	vk::PipelineLayout                    m_pssr_pipeline_layout   = nullptr;
	vk::Pipeline                          m_pssr_pipeline          = nullptr;
	// Thread-dimension indirect dispatches: thread counts -> workgroup counts on the GPU.
	vk::PipelineLayout                    m_thread_dims_layout     = nullptr;
	vk::Pipeline                          m_thread_dims_pipeline   = nullptr;
	std::unique_ptr<Buffer>               m_thread_dims_ring;
	// Split passes: the workgroup count of the pass 0 just recorded (direct counts, or the device
	// address of the indirect arguments), for the census of the call targets its workgroups use.
	struct SplitFingerprintDispatch {
		bool     recorded  = false;
		uint64_t arguments = 0;
		uint32_t groups[3] {};
	} m_split_fp;
	uint64_t m_dispatch_cs = 0; // the shader of the dispatch RunSplitPasses is running
	vk::PipelineLayout      m_fp_or_layout   = nullptr;
	vk::Pipeline            m_fp_or_pipeline = nullptr;
	std::unique_ptr<Buffer> m_fp_summary;
	// The census of a split dispatch: SplitCensusRecord records it after pass 0; SplitCensusRead waits
	// for the command buffer it was submitted in (tick) and gives the passes whose function is used.
	bool SplitCensusRecord(int ring_slot = -1);
	bool SplitCensusRead(uint64_t tick, std::vector<uint8_t>& run);
	// Experiment (file C:/Dev/kyty_splitnowait_on): a census nobody waits for. Its summary goes to a
	// slot of a ring; the passes recorded are the ones the program's memory predicts; the summary is
	// read when its command buffer has finished and only feeds the memory.
	struct SplitCensusPending {
		uint64_t                hash = 0, tick = 0;
		uint32_t                slot = 0;
		std::array<uint32_t, 8> recorded {}; // fingerprint bits of the passes that were recorded
	};
	std::unique_ptr<Buffer>         m_fp_ring;
	std::vector<SplitCensusPending> m_fp_pending;
	uint32_t                        m_fp_ring_next = 0;
	void SplitCensusHarvest();
	// Functions the last censuses of each split program used (census number + 1 per fingerprint
	// bit): their passes are recorded while the GPU still works towards the census.
	struct SplitCensusMemory {
		std::array<uint64_t, 256> seen {};
		uint64_t                  count = 0;
		uint64_t                  wait_until = 0; // censuses up to this count are waited for (no-wait experiment)
	};
	std::unordered_map<uint64_t, SplitCensusMemory> m_split_memory;
	// Submits the command buffer every few draws and dispatches, so the GPU works while the rest of a
	// frame is recorded and a wait for its results (split-pass census, readbacks) finds little queued.
	void                    SubmitPeriodically();
	uint64_t                m_periodic_tick  = 0;
	uint32_t                m_periodic_count = 0;
	uint32_t                              m_thread_dims_next       = 0;
	uint64_t                              m_diag_thread_dims_tag   = 0; // [diag] CS address of the conversion
	// Records the conversion; returns the offset of the converted VkDispatchIndirectCommand in
	// m_thread_dims_ring.
	uint64_t RecordThreadDimsConversion(CommandRecorder command, uint64_t threads_address,
	                                    const uint32_t (&group_size)[3], uint64_t args_addr = 0);
	// Chain dispatches side by side (ChainParallel): the counts converted ahead by the first dispatch of a run,
	// for the operations that follow it (by GpuOperation::sequence).
	struct CountsAhead {
		uint64_t sequence = 0, args_addr = 0, offset = 0;
		uint32_t group_size[3] = {};
	};
	std::vector<CountsAhead>              m_counts_ahead;
	std::vector<UpscalerContext>          m_upscaler_contexts;
	std::array<MipStatsCounter, 256>      m_mip_stats {};

	friend class CommandProcessor;
	friend struct RenderExecutorTestAccess;
};

[[nodiscard]] bool ResolveComputeBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x,
                                            uint32_t group_y, uint32_t group_z, uint32_t mode,
                                            ShaderBufferResource& descriptor,
                                            uint32_t& packed_clear, uint64_t& size);

} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRENDER_H_ */
