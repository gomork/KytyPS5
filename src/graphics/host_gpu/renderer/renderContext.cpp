#include "graphics/host_gpu/renderer/renderContext.h"

#include "common/diagSwitch.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "libs/errno.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <fmt/format.h>
#include <cstring>

#include <chrono>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {

// [diag] Host view of the mesh counters, also read when the device is lost.
static volatile uint32_t* g_diag_mesh_words = nullptr;

thread_local uint32_t g_context_lock_depth = 0;

RenderContext::RenderContext(GraphicContext& graphics, const std::filesystem::path& shader_store)
    : m_graphics(graphics), m_render_executor(*this), m_render_executor1(*this), m_render_executor2(*this), m_command_scheduler(*this, graphics),
      m_descriptor_heap(graphics, m_command_scheduler.GetMasterSemaphore()), m_sampler_cache(graphics),
      m_buffer_cache(graphics, m_command_scheduler, m_page_manager, m_texture_cache),
      m_resolve_cache(*this), m_texture_cache(graphics, m_command_scheduler, m_page_manager,
	                                          m_buffer_cache, m_resolve_cache),
      m_image_heap(*this, m_page_manager), m_pipeline_cache(graphics, &m_image_heap, shader_store),
      m_occlusion_queries(graphics, m_command_scheduler) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	DiagBreadcrumbInit(graphics);
	if (graphics.ray_query_enabled) {
		m_ray_tracing = std::make_unique<RayTracing>(*this);
	}
	if (ShaderRecompiler::SplitFingerprintEnabled()) {
		m_split_fingerprints = std::make_unique<Buffer>(
		    graphics, m_command_scheduler, MemoryUsage::DeviceLocal, 0,
		    vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress |
		        vk::BufferUsageFlagBits::eTransferDst,
		    ShaderRecompiler::SplitFingerprintBytes);
		ShaderRecompiler::SetSplitFingerprintAddress(m_split_fingerprints->BufferDeviceAddress());
	}
	if (const char* value = std::getenv("KYTY_DIAG_MESH_COUNT"); value != nullptr && value[0] == '1') {
		// [diag] Counters mesh shaders add their output to; DiagMeshCountersOnFlip reads them.
		m_diag_mesh_counters = std::make_unique<Buffer>(
		    graphics, m_command_scheduler, MemoryUsage::Download, 0,
		    vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress, 256);
		std::memset(m_diag_mesh_counters->Mapped().data(), 0, 256);
		g_diag_mesh_words = reinterpret_cast<volatile uint32_t*>(m_diag_mesh_counters->Mapped().data());
		ShaderRecompiler::SetDiagMeshCounterAddress(m_diag_mesh_counters->BufferDeviceAddress());
		std::fprintf(stderr, "[diag] mesh counters at device address 0x%llx\n",
		             static_cast<unsigned long long>(m_diag_mesh_counters->BufferDeviceAddress()));
	}
}

static void DiagMeshCountersReport(volatile uint32_t* words, const char* window) {
	const uint32_t primitives = words[0], groups = words[1], empty = words[2], vertices = words[3];
	const uint32_t allocations = words[4], allocation_or = words[5], allocation_max = words[6];
	std::string probes;
	for (uint32_t i = 0; i < 16; i++) {
		if (words[16 + i] != 0 || words[32 + i] != 0)
			probes += fmt::format(" p{}={}(v|=0x{:x})", i, words[16 + i], words[32 + i]);
		words[16 + i] = words[32 + i] = 0;
	}
	if (!probes.empty()) std::fprintf(stderr, "[diag] mesh probes %s:%s\n", window, probes.c_str());
	const uint32_t hash_max = words[7], hash_or = words[8], hash_count = words[9];
	for (const auto [base, kind]: {std::pair {48u, "task"}, std::pair {52u, "direct"}}) {
		if (words[base] != 0) {
			std::fprintf(stderr, "[diag] mesh positions %s (%s draws): %u vertices, %u NaN/Inf, %u w<=0, %u beyond 16w\n",
			             window, kind, words[base], words[base + 1], words[base + 2], words[base + 3]);
		}
		for (uint32_t i = 0; i < 4; i++) words[base + i] = 0;
	}
	for (uint32_t i = 0; i < 10; i++) words[i] = 0;
	std::fprintf(stderr,
	             "[diag] mesh output %s: %u workgroups (%u without output), %u primitives, %u vertices; "
	             "%u allocations, m0 OR 0x%x, max 0x%x; alloc-hash shader: %u allocations, OR 0x%x, max 0x%x\n",
	             window, groups, empty, primitives, vertices, allocations, allocation_or, allocation_max,
	             hash_count, hash_or, hash_max);
	std::fflush(stderr);
}

void DiagMeshCountersOnDeviceLost() {
	if (g_diag_mesh_words != nullptr) DiagMeshCountersReport(g_diag_mesh_words, "before device lost");
}

void RenderContext::DiagMeshCountersOnFlip() {
	if (!m_diag_mesh_counters) return;
	static uint32_t flips = 0;
	if (++flips % 30u != 0u) return;
	// Approximate: work still in flight adds to the next window.
	DiagMeshCountersReport(g_diag_mesh_words, "over 30 flips");
}

RenderContext::~RenderContext() {
	ShutdownGpu();
	m_command_scheduler.Shutdown();
}

void RenderContext::InitializeGpu(VideoOut::VideoOutDriver* video_out) {
	EXIT_IF(m_gpu != nullptr);
	m_video_out = video_out;
	m_gpu       = std::make_unique<GuestGpu>(*this);
}

void RenderContext::ShutdownGpu() {
	if (m_gpu != nullptr) {
		m_gpu->Shutdown();
		m_gpu.reset();
	}
	if (m_video_out != nullptr) {
		if (m_command_scheduler.Active()) {
			m_command_scheduler.Finish();
		}
		m_command_scheduler.DrainPriorityOperations();
		m_video_out = nullptr;
	}
}

GuestGpu& RenderContext::GetGpu() const {
	EXIT_IF(m_gpu == nullptr);
	return *m_gpu;
}

VideoOut::VideoOutDriver& RenderContext::GetVideoOut() const {
	EXIT_IF(m_video_out == nullptr);
	return *m_video_out;
}

namespace {
// [diag] Fault watch: counts guest faults by path and page from any thread and, from its own
// thread, prints the busiest pages every 2 s while faults happen (also when the GPU thread is idle,
// where the other diagnostics stay silent).
struct FaultWatch {
	std::mutex                             mutex;
	std::unordered_map<uint64_t, uint64_t> read_pages;
	uint64_t                               reads = 0, writes = 0, writebacks = 0;
};
FaultWatch& GetFaultWatch() {
	static FaultWatch* watch = [] {
		auto* w = new FaultWatch;
		std::thread([w] {
			for (;;) {
				std::this_thread::sleep_for(std::chrono::seconds(2));
				std::vector<std::pair<uint64_t, uint64_t>> top;
				uint64_t reads = 0, writes = 0, writebacks = 0;
				{
					std::scoped_lock lock(w->mutex);
					reads = w->reads, writes = w->writes, writebacks = w->writebacks;
					top.assign(w->read_pages.begin(), w->read_pages.end());
					w->read_pages.clear();
					w->reads = w->writes = w->writebacks = 0;
				}
				if (reads + writes + writebacks < 500u) continue;
				std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second > b.second; });
				std::string pages;
				for (size_t i = 0; i < top.size() && i < 6u; ++i)
					pages += fmt::format(" 0x{:x}:{}", top[i].first << 12u, top[i].second);
				std::fprintf(stderr, "[diag] fault watch 2s: %llu read, %llu write, %llu write-back waits; read pages (%zu):%s\n",
				             (unsigned long long)reads, (unsigned long long)writes, (unsigned long long)writebacks,
				             top.size(), pages.c_str());
				std::fflush(stderr);
			}
		}).detach();
		return w;
	}();
	return *watch;
}
} // namespace

bool RenderContext::HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept {
	// The host reports the faulting byte, not the instruction's access width. Both caches
	// resolve its page; guessing a width can cross the end of a valid guest mapping.
	constexpr uint64_t fault_size = 1;
	if (!IsMapped(fault_vaddr, fault_size)) {
		return false;
	}
	auto& watch = GetFaultWatch();
	// The access retries once the image write-backs over its page land.
	if (WaitWriteBacks(fault_vaddr, fault_size)) {
		std::scoped_lock lock(watch.mutex);
		++watch.writebacks;
		return true;
	}
	{
		std::scoped_lock lock(watch.mutex);
		if (access == PageFaultAccess::Write) {
			++watch.writes;
		} else {
			++watch.reads;
			++watch.read_pages[fault_vaddr >> 12u];
		}
	}
	if (access == PageFaultAccess::Write) {
		m_buffer_cache.InvalidateMemory(fault_vaddr, fault_size);
		m_texture_cache.InvalidateMemory(fault_vaddr, fault_size);
		m_image_heap.InvalidateMemory(fault_vaddr, fault_size);
	} else {
		m_buffer_cache.ReadMemory(fault_vaddr, fault_size);
	}
	return true;
}

bool RenderContext::WaitWriteBacks(uint64_t vaddr, uint64_t size) {
	const auto tick = m_texture_cache.WriteBackTick(vaddr, size);
	if (tick == 0) {
		return false;
	}
	// The GPU thread can fault inside a draw, so it submits without running deferred operations.
	if (GuestGpu::IsGpuThread()) {
		m_command_scheduler.Wait(tick);
	} else if (tick == m_command_scheduler.CurrentTick()) {
		// The GPU thread only submits the write-back; this thread waits for its publication (the
		// priority operation of the tick), so the GPU thread keeps processing meanwhile (idea from
		// the PaN1C27 fork, dca79b19). The file C:/Dev/kyty_wbwait_old restores the GPU-thread wait.
		static std::atomic<int64_t> checked {0};
		static std::atomic<bool>    old {false};
		if (const auto now = Common::CoarseNowNs();
		    now - checked.load(std::memory_order_relaxed) > 2'000'000'000ll) {
			checked.store(now, std::memory_order_relaxed);
			old.store(std::filesystem::exists("C:/Dev/kyty_wbwait_old"), std::memory_order_relaxed);
		}
		if (old.load(std::memory_order_relaxed)) {
			GetGpu().SendCommandSync([this, tick] { m_command_scheduler.Wait(tick); });
		} else {
			GetGpu().SendCommandSync([this, tick] {
				if (tick == m_command_scheduler.CurrentTick()) m_command_scheduler.Flush();
			});
		}
	}
	m_command_scheduler.WaitPriorityOperations(tick);
	return true;
}

bool RenderContext::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	// Host I/O into the range, even one running past its mapping, would fail on its inaccessible
	// pages, and a later write-back would overwrite it.
	(void)WaitWriteBacks(vaddr, size);
	if (!IsMapped(vaddr, size)) {
		return false;
	}
	m_buffer_cache.InvalidateMemory(vaddr, size);
	m_texture_cache.InvalidateMemory(vaddr, size);
	m_image_heap.InvalidateMemory(vaddr, size);
	return true;
}

bool RenderContext::IsMapped(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Contains(vaddr, size);
}

void RenderContext::MapMemory(uint64_t vaddr, uint64_t size) {
	std::lock_guard lock(m_mapped_ranges_mutex);
	m_mapped_ranges.Add(vaddr, size);
	m_buffer_cache.QueueBdaSync(vaddr, size);
}

void RenderContext::UnmapMemory(uint64_t vaddr, uint64_t size) {
	if (CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported memory unmap from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	const auto unmap = [this, vaddr, size] {
		// Check cache ownership on the GPU thread. Guest-memory callbacks can still
		// access a range with no cached data, so they must finish before it is unmapped.
		if (m_command_scheduler.Active() &&
		    (m_buffer_cache.IsRegionRegistered(vaddr, size) ||
		     m_texture_cache.IsRegionRegistered(vaddr, size) ||
		     m_command_scheduler.HasPendingPriorityOperations())) {
			const auto tick = m_command_scheduler.CurrentTick();
			m_command_scheduler.Finish();
			m_command_scheduler.WaitPriorityOperations(tick);
		}
		m_buffer_cache.InvalidateMemory(vaddr, size);
		m_texture_cache.UnmapMemory(vaddr, size);
		m_image_heap.UnmapMemory(vaddr, size);
		std::lock_guard lock(m_mapped_ranges_mutex);
		m_mapped_ranges.Subtract(vaddr, size);
	};
	// Shutdown still owns the GPU while queued rendering drains, but its command lane no
	// longer accepts external work. Use the guest GPU's state for the teardown route.
	if (m_gpu == nullptr || m_gpu->IsStopping()) {
		unmap();
		return;
	}
	m_gpu->SendCommandSync(unmap);
}

void RenderContext::PrepareBda() {
	[[maybe_unused]] static const bool logged = [] {
		Log::WriteToConsoleAndLog("GPU: using buffer device address (BDA) shader memory access.\n");
		return true;
	}();
	std::shared_lock lock(m_mapped_ranges_mutex);
	m_buffer_cache.SynchronizeBda(m_mapped_ranges);
	m_fault_process_pending = true;
}

void RenderContext::RunGarbageCollector() {
	if (m_fault_process_pending) {
		m_fault_process_pending = false;
		m_buffer_cache.ProcessFaultBuffer();
	}
	m_image_heap.RunGarbageCollector();
	m_texture_cache.ProcessDownloadImages();
	m_texture_cache.RunGarbageCollector();
	m_buffer_cache.RunGarbageCollector();
	if (m_ray_tracing) {
		m_ray_tracing->RunGarbageCollector();
	}
}

void RenderContext::AddInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it != m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.push_back({eq, event_id});
}

void RenderContext::DeleteInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it == m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.erase(it);
}

void RenderContext::TriggerInterrupt(int event_id, uint32_t context_id) {
	std::vector<InterruptEqRegistration> registrations;
	{
		Common::LockGuard lock(m_interrupt_mutex);
		for (const auto& registration: m_interrupt_eqs) {
			if (registration.event_id == event_id) {
				registrations.push_back(registration);
			}
		}
	}

	const auto ident = static_cast<uintptr_t>(event_id);
	auto*      data  = reinterpret_cast<void*>((static_cast<uintptr_t>(context_id) << 16u) | ident);
	for (const auto& registration: registrations) {
		const auto result = LibKernel::EventQueue::KernelTriggerEvent(
		    registration.eq, ident, LibKernel::EventQueue::KERNEL_EVFILT_GRAPHICS, data);
		if (result == LibKernel::KERNEL_ERROR_EBADF || result == LibKernel::KERNEL_ERROR_ENOENT) {
			DeleteInterruptEq(registration.eq, registration.event_id);
			continue;
		}
		EXIT_NOT_IMPLEMENTED(result != OK);
	}
}

} // namespace Libs::Graphics
