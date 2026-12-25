#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/file.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/renderTarget.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/rectListShader.h"
#include "graphics/shader/shader.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <semaphore>
#include <set>
#include <shared_mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {

// The caller's recorder in the thread split by guest queue (render.h, commandScheduler.cpp).
extern thread_local uint32_t g_gpu_recorder;
// The resolve thread of the staged pipeline: lookup state of its own (commandScheduler.cpp).
extern thread_local bool g_gpu_resolve_thread;

struct GraphicContext;
struct ShaderParams;
class CommandBuffer;

namespace ShaderRecompiler {
struct CompileOptions;
struct ShaderSource;
struct TranslateResult;
} // namespace ShaderRecompiler

namespace ShaderRecompiler::IR {
class ImageHeapSource;
} // namespace ShaderRecompiler::IR

namespace ShaderRecompiler::Spirv {
struct Profile;
} // namespace ShaderRecompiler::Spirv

#pragma pack(push, 1)

struct PipelineStaticParameters {
	bool                       negative_one_to_one      = false;
	bool                       depth_clip_enable        = true;
	vk::PrimitiveTopology      topology                 = vk::PrimitiveTopology::ePointList;
	// 0 without tessellation, 3 for a rectangle list, else the input control points.
	uint32_t                   patch_control_points     = 0;
	bool                       primitive_restart_enable = false;
	uint32_t                   samples                  = 1;
	bool                       sample_shading_enable    = false;
	bool                       alpha_to_coverage_enable = false;
	uint32_t                   color_mask[RENDER_COLOR_ATTACHMENTS_MAX]           = {};
	bool                       provoking_vtx_last                                 = false;
	vk::PolygonMode            polygon_mode                                       = vk::PolygonMode::eFill;
	uint8_t                    color_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    color_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	uint8_t                    alpha_srcblend[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_comb_fcn[RENDER_COLOR_ATTACHMENTS_MAX]       = {};
	uint8_t                    alpha_destblend[RENDER_COLOR_ATTACHMENTS_MAX]      = {};
	bool                       separate_alpha_blend[RENDER_COLOR_ATTACHMENTS_MAX] = {};
	bool                       blend_enable[RENDER_COLOR_ATTACHMENTS_MAX]         = {};
};

struct PipelineRenderingState {
	std::array<vk::Format, RENDER_COLOR_ATTACHMENTS_MAX> color_formats {};
	vk::Format                                           depth_format   = vk::Format::eUndefined;
	vk::Format                                           stencil_format = vk::Format::eUndefined;
	uint32_t                                             color_count    = 0;
};

struct PipelineVertexInputState {
	struct Binding {
		uint32_t stride   = 0;
		uint8_t  instance = 0;
	};
	struct Attribute {
		uint32_t offset  = 0;
		uint8_t  binding = 0;
		uint8_t  format  = 0; // Guest buffer format.
	};

	std::array<Binding, ShaderVertexInputInfo::RES_MAX>   bindings {};
	std::array<Attribute, ShaderVertexInputInfo::RES_MAX> attributes {};
	uint8_t                                               binding_count   = 0;
	uint8_t                                               attribute_count = 0;
};

// Everything a graphics pipeline is made of besides the stage modules its ids name. Aligned so
// that rendering.color_formats can be passed to Vulkan.
struct alignas(4) GraphicsPipelineKey {
	// VS, LS or mesh; HS; TES; PS. 0 marks an absent stage.
	std::array<uint64_t, 4>  stage_ids {};
	PipelineRenderingState   rendering;
	PipelineVertexInputState vertex_input;
	PipelineStaticParameters static_params;

	bool operator==(const GraphicsPipelineKey& other) const;
};

#pragma pack(pop)

// Keys are compared and hashed as bytes.
static_assert(std::has_unique_object_representations_v<GraphicsPipelineKey>);

// A compiled stage with what pipeline creation needs from it besides the key.
struct ShaderModule {
	uint64_t                                     id     = 0;
	vk::ShaderModule                             module = nullptr;
	ShaderRecompiler::IR::CompiledShaderInfo     info;
	ShaderRecompiler::IR::ResourceSpecialization specialization;
	std::vector<uint32_t>                        function_code;
	uint64_t                                     diag_spirv_hash = 0; // [diag]
	uint64_t                                     diag_split_target = UINT64_MAX; // [diag]
	// Rectangle-list PS: the parameters it reads.
	std::vector<RectListParameter>               rect_parameters;
	// Indirect mesh draw: a task shader reads the records and launches the groups.
	bool                                         mesh_task = false;
};

// A draw's depth target and its first color_count color targets.
struct DrawTargets {
	RenderDepthInfo depth;
	RenderColorInfo colors[RENDER_COLOR_ATTACHMENTS_MAX];
	uint32_t        color_count = 0;
};

// A draw's topology and shader stages (from PipelineCache::GetGraphicsPrograms).
struct DrawRenderState {
	// Color targets the pixel program writes.
	uint32_t                             mrt_mask = 0;
	vk::PrimitiveTopology                topology = vk::PrimitiveTopology::ePointList;
	bool                                 primitive_restart_enable = false;
	bool                                 ps_active                = false;
	std::array<ShaderVertexInputInfo, 3> vertex_info;
	ShaderPixelInputInfo                 ps_input_info;
	// Input: the user-data slots a GPU-read indirect draw patches.
	ShaderIndirectOffsets                indirect_offsets;
	bool                                 indirect_draw = false;

	[[nodiscard]] std::span<const ShaderVertexInputInfo> VertexStages() const {
		return {vertex_info.data(), vertex_info[1].stage ? 3u : 1u};
	}
};

// Writes the shader store on its own thread, running jobs in the order they were posted.
class ShaderStoreWriter {
public:
	ShaderStoreWriter();
	// Keeps the first `kept` bytes of the store at `path`, or starts it over with `header`.
	void Open(const std::filesystem::path& path, std::span<const uint8_t> header, uint64_t kept);
	// Whether the store is open.
	explicit operator bool() const { return !m_file.IsInvalid(); }
	// Compresses `record` and appends it on the store thread, in call order.
	void Append(std::vector<uint8_t>&& record);
	void Post(Common::UniqueFunction<void>&& job);
	// Runs the queued jobs and stops the thread; jobs posted later never run. Safe to call again.
	void Finish() { m_thread = {}; }

private:
	friend struct PipelineCacheTestAccess;

	Common::File                             m_file;
	std::mutex                               m_mutex;
	std::condition_variable_any              m_ready;
	std::queue<Common::UniqueFunction<void>> m_jobs;
	// Declared last, so it drains the queue and joins before the rest is destroyed.
	std::jthread m_thread;
};

// The owning renderer serializes access, including saves while the GPU is running.
class PipelineCache {
public:
	// Without a shader store path nothing is kept across runs.
	PipelineCache(GraphicContext& graphics, ShaderRecompiler::IR::ImageHeapSource* image_heap,
	              const std::filesystem::path& shader_store = {});
	~PipelineCache();
	KYTY_CLASS_NO_COPY(PipelineCache);
	// Finishes the queued writes and stops the store thread, then writes the driver cache if it
	// changed.
	void Save();

	struct Pipeline {
		vk::PipelineLayout      pipeline_layout       = nullptr;
		vk::Pipeline            pipeline              = nullptr;
		vk::DescriptorSetLayout descriptor_set_layout = nullptr;
		// The push constant range's stages, which every update names.
		vk::ShaderStageFlags    push_stages;
		bool                    uses_push_descriptors = false;
		bool                    uses_image_heap       = false;
	};

	// Reads the shaders and registers bound in `command` into the state's shader stages.
	void GetGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state);
	// Null skips the dispatch.
	const ShaderModule* GetComputeProgram(const HW::ComputeShaderInfo& regs,
	                                      ShaderComputeInputInfo&      input_info);

	Pipeline& GetGraphicsPipeline(const CommandBuffer& command, const DrawRenderState& state,
	                              const DrawTargets& targets);
	Pipeline& GetComputePipeline(const ShaderComputeInputInfo& input_info);

	// Split table calls: a compute dispatch whose shader picks material functions from a call
	// table runs once per linked function (see ShaderSource::split_target). The renderer starts
	// at pass 0; GetComputeProgram for pass 0 records the passes that follow.
	void     BeginSplitDispatch() { Rec().split_pass = 0; Rec().split_targets.clear(); ++Rec().split_generation; }
	// Split-pass pre-walks: while collecting, program lookups of passes 1..N queue their SRT walk and
	// return no program; RunPrewalks then walks them on worker threads.
	void SetSplitPrewalk(bool on) { Rec().split_prewalk = on; }
	[[nodiscard]] bool SplitPrewalkActive() const { return Rec().split_prewalk; }
	void RunPrewalks();
	[[nodiscard]] static bool SplitPrewalkEnabled();
	// Draw look-ahead: the command processor scans the draws that follow (BeginDrawScan .. EndDrawScan),
	// during which graphics program lookups only queue the SRT walk of each cached program and return
	// none. Worker threads then walk them while the GPU thread executes the same draws, whose lookups
	// take the finished walks (same program, shader address and user data) instead of walking.
	void BeginDrawScan();
	void EndDrawScan();
	void CancelDrawWalks(); // before a program's plan may change, and before the next scan
	[[nodiscard]] bool DrawScanActive() const { return m_draw_scan; }
	[[nodiscard]] bool DrawScanFull() const { return m_draw_job_count >= DrawWalkJobsMax; }
	[[nodiscard]] static bool DrawPrewalkEnabled();
	// Staged pipeline, resolve stage (design of the KytyPS5-GTA fork; built on the draw look-ahead above). The
	// resolve thread looks a draw's programs up ahead of its execution and walks their resources with a scratch of
	// its own, keeping the value of every dword the walks loaded. When the draw executes, the GPU thread uses a
	// walk if the program's plan has not changed since and every load still reads the same from a page the GPU has
	// not written meanwhile; otherwise it walks itself, as without the stage.
	struct ResolvedDraw;
	// Resolve thread. Null: nothing resolved.
	[[nodiscard]] ResolvedDraw* ResolveGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state);
	// GPU thread.
	void        UseResolvedDraw(ResolvedDraw* draw) noexcept { m_use_resolved = draw; }
	static void ReleaseResolvedDraw(ResolvedDraw* draw) noexcept; // (with the draws linked behind it)
	static void LinkResolvedDraw(ResolvedDraw* draw, ResolvedDraw* next) noexcept;
	[[nodiscard]] static ResolvedDraw* NextResolvedDraw(ResolvedDraw* draw) noexcept;
	// [diag] KYTY_DIAG_REPEAT=1: at each flip, how many stage lookups repeated the previous frame's
	// program and user data, with the same walk and the same resources, on unchanged pages.
	void DiagFrameEnd();
	void     SetSplitPass(uint32_t pass) { Rec().split_pass = pass; }
	[[nodiscard]] uint32_t SplitPassCount() const { return 1u + static_cast<uint32_t>(Rec().split_targets.size()); }
	[[nodiscard]] const std::vector<uint64_t>& SplitTargets() const { return Rec().split_targets; }
	[[nodiscard]] uint64_t SplitHash() const { return Rec().split_hash; }
	[[nodiscard]] uint32_t SplitPass() const { return Rec().split_pass; }
	// Whether a pass after the first may still need its pipeline built (it has not dispatched yet).
	[[nodiscard]] bool SplitPrefetchNeeded() const;
	// Starts building the pipeline of this program's module on a worker thread, so the passes of
	// a split dispatch compile in parallel; GetComputePipeline waits for it.
	void PrefetchComputePipeline(const ShaderComputeInputInfo& input_info);
	// [diag] Where a split dispatch spends its CPU time (milliseconds, reset by the renderer).
	struct SplitDiag {
		double program = 0, refresh = 0, find = 0, prepare = 0, get_program = 0, restore = 0, materialize = 0, find0 = 0, refresh0 = 0;
	} m_split_diag;
	// KYTY_ASYNC_PASS_COMPILE=1 (off by default; for faster test runs only): a linked material program
	// whose pipeline is not built yet starts building on a worker and its dispatch is skipped until
	// the build finishes. False means skip this dispatch.
	// Consequences: rendering is incomplete and nondeterministic while builds are pending, so never
	// use it to judge rendering, and skipped passes leave their outputs unwritten for the game. It
	// also changes pacing: without compile stalls Wolverine's first cinematic plays further and
	// reaches a draw that binds ~14000 images and runs video memory out (synchronous runs reach it
	// too once they get that far). Prefer it for title-screen runs; it still warms the driver cache.
	[[nodiscard]] bool ComputePipelineReadyOrStart(const ShaderComputeInputInfo& input_info);
	// Whether this program's module has no pipeline yet, built or being built.
	[[nodiscard]] bool NeedsComputePipeline(const ShaderComputeInputInfo& input_info) const {
		const auto id = input_info.stage.module->id;
		return !m_compute_pipelines.contains(id) && !m_pending_compute.contains(id);
	}

private:
	friend struct PipelineCacheTestAccess;

	struct Program {
		std::unique_ptr<ShaderRecompiler::ShaderSource> call_source;
		ShaderRecompiler::IR::ResourcePlan           resource_plan;
		ShaderRecompiler::IR::ResourceSnapshot       resources;
		ShaderRecompiler::IR::ResourceSpecialization specialization;
		std::vector<ShaderModule>                    modules;
		bool                                         skip_dispatch = false;
		// Resource plans of recently linked call targets (by linked function code), so a call
		// table that switches back to a version seen before reuses its plan and compiled module
		// instead of translating the whole linked program again.
		std::vector<std::pair<std::vector<uint32_t>, ShaderRecompiler::IR::ResourcePlan>> linked_plans;
		std::vector<uint32_t> active_plan_code; // Linked function code of resource_plan.
		// Split passes: the SRT walk done ahead on a worker thread for this dispatch and user data.
		ShaderRecompiler::IR::SrtPrewalk prewalk;
		std::vector<uint32_t>            prewalk_user_data;
		uint64_t                         prewalk_generation = 0;

		[[nodiscard]] std::span<const uint32_t> FunctionCode() const;
		void RememberLinkedPlan();
		bool RestoreLinkedPlan();
		bool RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime);
		template <bool HasCalls>
		ShaderModule* FindModule(const ShaderRecompiler::IR::SrtRuntime& runtime,
		                         ShaderRecompiler::IR::PushData::Window  push_data,
		                         const ShaderRecompiler::IR::SrtPrewalk* prewalk = nullptr,
		                         ShaderRecompiler::IR::ResourcePremat*   premat  = nullptr);
	};

	struct ProgramKey {
		ShaderType            stage           = ShaderType::Unknown;
		uint64_t              hash            = 0;
		uint32_t              user_data_count = 0;
		std::vector<uint32_t> static_state;
		uint64_t              split_target    = UINT64_MAX; // Split table-call pass, or none.
		// Thread split by guest queue: a Program keeps what its last lookup worked out (resource plan,
		// resources, specialization, modules), and a lookup can now be in the middle of its walk while
		// the other thread looks the same shader up. So each recorder has Program objects of its own.
		uint32_t              recorder        = 0;

		bool operator==(const ProgramKey&) const = default;
	};

	// Variants of one source share a bucket; ProgramKey equality compares the state.
	struct ProgramKeyHash {
		std::size_t operator()(const ProgramKey& key) const { return key.hash; }
	};

	struct GraphicsPipelineKeyHash {
		std::size_t operator()(const GraphicsPipelineKey& key) const;
	};

	using ModuleMap = std::unordered_map<uint64_t, const ShaderModule*>;

	GraphicContext&                        m_graphics;
	ShaderRecompiler::IR::ImageHeapSource* m_image_heap;
	std::unordered_map<ProgramKey, Program, ProgramKeyHash> m_program_cache;
	static constexpr size_t ProgramCacheRoom = size_t {1} << 17u;
	// Modules compiled per stage.
	std::array<uint32_t, static_cast<size_t>(ShaderType::TessellationEvaluation) + 1> m_compiled {};
	struct PrewalkJob {
		Program*                         program = nullptr;
		std::vector<uint32_t>            user_data;
		ShaderRecompiler::IR::SrtRuntime runtime;
	};
	// What belongs to the dispatch or draw being worked on. Thread split by guest queue: each recorder
	// (g_gpu_recorder) works on one of its own, so there is a set per recorder.
	struct PerRecorder {
		ProgramKey              lookup_key;
		uint32_t                split_pass    = 0;
		bool                    split_prewalk = false;
		std::vector<PrewalkJob> prewalk_jobs;
		std::vector<uint64_t>   split_targets;
		uint64_t                split_hash = 0; // Shader of the split dispatch.
		// Counts the recorder's compute dispatches. What is read once per dispatch is kept under this
		// number, also in the shared Program objects, so the two recorders count in ranges of their own.
		uint64_t                split_generation = 0;
	};
	// (The third set is the resolve thread's.)
	std::array<PerRecorder, 3>       m_per_recorder {PerRecorder {}, PerRecorder {.split_generation = uint64_t {1} << 62u},
	                                                PerRecorder {.split_generation = uint64_t {1} << 61u}};
	[[nodiscard]] PerRecorder&       Rec() noexcept { return m_per_recorder[g_gpu_resolve_thread ? 2u : g_gpu_recorder]; }
	[[nodiscard]] const PerRecorder& Rec() const noexcept { return m_per_recorder[g_gpu_resolve_thread ? 2u : g_gpu_recorder]; }
	// Draw look-ahead walks. The array never moves or resizes: workers reach a job by index and own
	// it only between winning its state (Pending -> Running) and storing Done.
	static constexpr size_t DrawWalkJobsMax = 384;
	struct DrawWalkJob {
		enum : uint8_t { Pending, Running, Done, Closed };
		Program*                         program     = nullptr;
		uint64_t                         shader_base = 0;
		std::vector<uint32_t>            user_data;
		ShaderRecompiler::IR::SrtPrewalk walk;
		std::atomic<uint8_t>             state {Closed};
	};
	std::unique_ptr<DrawWalkJob[]> m_draw_jobs;
	size_t                         m_draw_job_count  = 0; // queued (scan) or published (execution)
	size_t                         m_draw_job_cursor = 0; // next job the GPU thread expects
	bool                           m_draw_scan       = false;
	struct DrawWalkDiag {
		uint64_t scans = 0, jobs = 0, used = 0, self = 0, failed = 0, unmatched = 0, unpublished = 0;
		std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
	} m_draw_walk_diag;
	void RunDrawWalk(size_t index);
	const ShaderRecompiler::IR::SrtPrewalk* TakeDrawWalk(Program& program, const ShaderRecompiler::IR::SrtRuntime& runtime);
	// Resolve stage. The program cache is read by the resolve thread (shared) while the GPU thread, its only
	// writer, adds programs or changes their plans (exclusive, PlanWriteScope); m_plan_epoch counts those changes.
	std::shared_mutex     m_program_mutex;
	std::atomic<uint64_t> m_plan_epoch {1};
	uint32_t              m_plan_write_depth = 0; // GPU thread
	struct PlanWriteScope;
public:
	struct ResolvedDraw {
		struct Stage {
			Program*                         program     = nullptr;
			uint64_t                         shader_base = 0;
			std::vector<uint32_t>            user_data;
			ShaderRecompiler::IR::SrtPrewalk walk;
			// The resource sections that follow from the walk alone, evaluated ahead (taken with the walk).
			ShaderRecompiler::IR::ResourcePremat premat;
			std::vector<uint32_t>            read_values; // the dword each of walk.reads loaded
			uint64_t                         epoch = 0;
			bool                             taken = false; // GPU thread
		};
		std::array<Stage, 4> stages;
		uint32_t             count = 0;
		// The resolution of the next draw of the same operation (indirect packets whose records the CPU reads).
		ResolvedDraw* next = nullptr;
		// Resolve thread sets it when it hands the draw over, the GPU thread clears it after the draw.
		std::atomic<bool> busy {false};
	};

private:
	static constexpr size_t         ResolvedDrawRing = 4096;
	std::unique_ptr<ResolvedDraw[]> m_resolved_ring;          // resolve thread
	size_t                          m_resolved_next = 0;      // resolve thread
	ResolvedDraw*                   m_use_resolved  = nullptr; // GPU thread
	struct ResolveDiag {
		uint64_t used = 0, stale = 0, dirty = 0, changed = 0, unmatched = 0, lookups = 0;
		std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
	} m_resolve_diag; // GPU thread
	std::atomic<uint64_t> m_resolve_walked {0}, m_resolve_bailed {0}, m_resolve_dirty {0}, m_resolve_unknown {0}, m_resolve_no_slot {0};
	// [diag] Stages whose buffers / images / samplers / image specialization the resolve thread evaluated.
	std::array<std::atomic<uint64_t>, 4> m_resolve_sections {};
	// premat: the sections evaluated ahead with the walk, or null.
	const ShaderRecompiler::IR::SrtPrewalk* TakeResolvedWalk(Program& program, const ShaderRecompiler::IR::SrtRuntime& runtime,
	                                                         ShaderRecompiler::IR::ResourcePremat*& premat);
	std::set<std::pair<uint64_t, uint64_t>> m_split_ready;   // (shader, target) passes dispatched before.
	std::unordered_map<uint64_t, std::future<Pipeline>> m_pending_compute; // By module id.
	vk::PipelineCache             m_driver_cache = nullptr;
	std::filesystem::path         m_driver_cache_path;
	// Buffer layout memory (ShaderRecompiler::IR::BufferLayoutRecord), kept across runs.
	std::filesystem::path                 m_layouts_path;
	std::chrono::steady_clock::time_point m_next_layouts_save;
	void LoadBufferLayouts();
	void SaveBufferLayouts(bool force);
	std::chrono::steady_clock::time_point m_next_driver_cache_save;
	bool                          m_driver_cache_dirty = false;
	size_t                        m_driver_cache_loaded_size = 0; // bytes loaded at start
	mutable bool                  m_driver_cache_backed_up   = false;
	std::unordered_map<GraphicsPipelineKey, Pipeline, GraphicsPipelineKeyHash> m_graphics_pipelines;
	std::unordered_map<uint64_t, Pipeline>                                     m_compute_pipelines;
	std::unordered_map<uint64_t, ShaderTessellationInputInfo>                  m_tess_layouts;
	// Records everything first created if a shader store is open, and writes the driver cache.
	ShaderStoreWriter m_store;

	template <typename InputInfo>
	const ShaderModule* GetProgram(const ShaderParams& params, InputInfo& input_info,
	                               ShaderRecompiler::IR::PushData::Window& push_data);
	ShaderModule& CompileModule(Program& program, const ProgramKey& key,
	                            ShaderRecompiler::CompileOptions       options,
	                            ShaderRecompiler::TranslateResult      translated,
	                            ShaderRecompiler::IR::PushData::Window push_data);
	void InitializeDriverCache();
	// Marks the driver cache changed and, once per interval, has the store thread write it.
	void CheckpointDriverCache();
	void WriteDriverCache() const;

	// pipelineSerialization.cpp
	void WarmUp(const std::filesystem::path& path);
	bool LoadRecord(std::span<const uint8_t>& records);
	void StoreModule(const ProgramKey& key, const Program& program, const ShaderModule& module,
	                 const std::vector<uint32_t>& spirv);
	void StorePipeline(const GraphicsPipelineKey& key);
	void StoreLayout(uint64_t key, const ShaderTessellationInputInfo& layout);
	// Every module by id, with id 0 naming an absent stage.
	[[nodiscard]] ModuleMap MapModules() const;
	// False when a stage id of the key is not in `modules`.
	bool CreateGraphicsPipeline(Pipeline& pipeline, const GraphicsPipelineKey& key,
	                            const ModuleMap& modules);
};

// The shader store of the running title; empty unless --shader-cache is on in a Release build
// without debug dumps, which change the SPIR-V.
std::filesystem::path ShaderStorePath();
// Host capabilities that change the emitted SPIR-V.
ShaderRecompiler::Spirv::Profile SpirvProfile(const GraphicContext& graphics);

// Stages are indexed like GraphicsPipelineKey::stage_ids.
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const GraphicsPipelineKey&                 key,
                            const std::array<const ShaderModule*, 4>& stages,
                            vk::PipelineCache                          driver_cache);
void CreatePipelineInternal(GraphicContext& graphics, PipelineCache::Pipeline& pipeline,
                            const ShaderModule& module, vk::PipelineCache driver_cache);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_PIPELINECACHE_H_
