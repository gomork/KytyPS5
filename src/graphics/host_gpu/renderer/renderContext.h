#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERCONTEXT_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERCONTEXT_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/samplerCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/occlusionQueries.h"
#include "graphics/host_gpu/renderer/pipeline/descriptorHeap.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/rayTracing.h"
#include "graphics/host_gpu/renderer/resolveCache.h"
#include "kernel/eventQueue.h"

#include <memory>
#include <shared_mutex>
#include <vector>

namespace Libs::VideoOut {
class VideoOutDriver;
}

namespace Libs::Graphics {

class GuestGpu;

class RenderContext {
public:
	explicit RenderContext(GraphicContext&              graphics,
	                       const std::filesystem::path& shader_store = ShaderStorePath());
	~RenderContext();
	KYTY_CLASS_NO_COPY(RenderContext);

	[[nodiscard]] GraphicContext&           GetGraphics() const noexcept { return m_graphics; }
	void                                    InitializeGpu(VideoOut::VideoOutDriver* video_out);
	void                                    ShutdownGpu();
	[[nodiscard]] GuestGpu&                 GetGpu() const;
	// [diag] KYTY_DIAG_MESH_COUNT=1: logs mesh shader output every 30 guest flips.
	void                                    DiagMeshCountersOnFlip();
	[[nodiscard]] VideoOut::VideoOutDriver& GetVideoOut() const;

	Common::Mutex&      GetMutex() { return m_mutex; }
	CommandScheduler&   GetCommandScheduler() { return m_command_scheduler; }
	PipelineCache&      GetPipelineCache() { return m_pipeline_cache; }
	DescriptorHeap&     GetDescriptorHeap() { return m_descriptor_heap; }
	ImageHeap&          GetImageHeap() { return m_image_heap; }
	// Split-pass workgroup fingerprints (ShaderRecompiler::SplitFingerprintAddress); null when off.
	Buffer*             GetSplitFingerprints() { return m_split_fingerprints.get(); }
	SamplerCache&       GetSamplerCache() { return m_sampler_cache; }
	BufferCache&        GetBufferCache() { return m_buffer_cache; }
	TextureCache&       GetTextureCache() { return m_texture_cache; }
	ResolveCache&       GetResolveCache() { return m_resolve_cache; }
	// Thread split by guest queue: the compute-queue thread, once it records into its own command
	// buffer, has an executor of its own (bindings and split-pass state of the dispatch in work).
	// (The resolve thread of the staged pipeline works with a third one.)
	RenderExecutor&     GetRenderExecutor() {
		return g_gpu_resolve_thread ? m_render_executor2 : g_gpu_recorder == 1u ? m_render_executor1 : m_render_executor;
	}
	OcclusionQueries&   GetOcclusionQueries() { return m_occlusion_queries; }
	RayTracing*         GetRayTracing() { return m_ray_tracing.get(); } // With ray queries only.

	[[nodiscard]] bool HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept;
	[[nodiscard]] bool InvalidateMemory(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsMapped(uint64_t vaddr, uint64_t size) const noexcept;
	void               MapMemory(uint64_t vaddr, uint64_t size);
	void               UnmapMemory(uint64_t vaddr, uint64_t size);
	void               PrepareBda();
	void               RunGarbageCollector();

	void AddInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id);
	void DeleteInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id);
	void TriggerInterrupt(int event_id, uint32_t context_id);

private:
	struct InterruptEqRegistration {
		LibKernel::EventQueue::KernelEqueue eq       = LibKernel::EventQueue::KERNEL_EQUEUE_INVALID;
		int                                 event_id = 0;
	};

	// Waits for the image write-backs over the range's pages; returns whether any overlapped.
	bool WaitWriteBacks(uint64_t vaddr, uint64_t size);

	GraphicContext&           m_graphics;
	Common::Mutex             m_mutex;
	RenderExecutor            m_render_executor;
	RenderExecutor            m_render_executor1;
	RenderExecutor            m_render_executor2;
	CommandScheduler          m_command_scheduler;
	DescriptorHeap            m_descriptor_heap;
	SamplerCache              m_sampler_cache;
	PageManager               m_page_manager;
	BufferCache               m_buffer_cache;
	ResolveCache              m_resolve_cache;
	TextureCache              m_texture_cache;
	ImageHeap                 m_image_heap;
	PipelineCache             m_pipeline_cache; // Warm-up needs the image heap's descriptor layout.
	OcclusionQueries          m_occlusion_queries;
	mutable std::shared_mutex m_mapped_ranges_mutex;
	RangeSet                  m_mapped_ranges;
	std::unique_ptr<GuestGpu> m_gpu;
	VideoOut::VideoOutDriver* m_video_out = nullptr;
	bool                      m_fault_process_pending = false;

	std::unique_ptr<RayTracing> m_ray_tracing;
	std::unique_ptr<Buffer>     m_diag_mesh_counters;
	std::unique_ptr<Buffer>     m_split_fingerprints;

	Common::Mutex                        m_interrupt_mutex;
	std::vector<InterruptEqRegistration> m_interrupt_eqs;
};

// The context mutex as the executor holds it for a draw or dispatch, counted per thread. Thread split by
// guest queue: a thread that hands the renderer to the other one in the middle of a draw or dispatch
// gives up every hold it has on the context mutex (the other thread's draws take it too), and takes
// them again afterwards.
extern thread_local uint32_t g_context_lock_depth;
class ContextLock {
public:
	explicit ContextLock(RenderContext& context): m_mutex(context.GetMutex()) {
		m_mutex.Lock();
		++g_context_lock_depth;
	}
	~ContextLock() {
		--g_context_lock_depth;
		m_mutex.Unlock();
	}
	KYTY_CLASS_NO_COPY(ContextLock);

private:
	Common::Mutex& m_mutex;
};
inline uint32_t ReleaseContextLocks(RenderContext& context) {
	const auto depth = g_context_lock_depth;
	for (uint32_t i = 0; i < depth; ++i) context.GetMutex().Unlock();
	g_context_lock_depth = 0;
	return depth;
}
inline void RestoreContextLocks(RenderContext& context, uint32_t depth) {
	for (uint32_t i = 0; i < depth; ++i) context.GetMutex().Lock();
	g_context_lock_depth = depth;
}

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERCONTEXT_H_
