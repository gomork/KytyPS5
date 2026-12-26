#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"

#include "common/diagSwitch.h"
#include "common/alignment.h"
#include "common/assert.h"
#include "common/threads.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "common/debugCounters.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "kernel/memory.h"

#include <immintrin.h>
#include <thread>
#include <atomic>
#include <bit>
#include <cstdio>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>
#include <vk_mem_alloc.h>

#include "gpu_blit_shaders/gpu_tracked_collect_spv.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include <deque>
#include <filesystem>
#include <functional>
#include <string>
#include <fmt/format.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#undef MemoryBarrier
#endif

namespace Libs::Graphics {

void DiagSetWaitKind(const char* kind); // [diag] commandScheduler.cpp: what this thread's next GPU waits are for

extern BufferCache* g_known_dword_cache; // defined with KnownGpuDword below

// [diag] Buffer synchronizations by bound size (< 64 KB, 1 MB, 16 MB, 256 MB, 1 GB, larger) and whether
// the binding is written: calls and CPU ms ("[diag] buffer sync 2s").
struct DiagSync {
	std::array<std::array<uint64_t, 6>, 2> calls {};
	std::array<std::array<double, 6>, 2>   ms {};
};
static DiagSync g_diag_sync;

// [diag] Shadow of a binding memo for read bindings of cached buffers: how many repeat a binding
// (same address and size, no buffer created or deleted since) within the draw window or at all, and
// how many of those repeats still had CPU-written bytes to upload (what a memo would have missed).
struct DiagBindMemo {
	uint64_t reads = 0, texel = 0, window_hits = 0, window_hits_uploading = 0, any_hits = 0, any_hits_uploading = 0,
	         windows = 0, last_window = 0, memo_hits = 0;
};
static DiagBindMemo g_diag_bind_memo;

// Run-time A/B switches (files, polled every 2 s).
static bool PolledSwitch(std::atomic<bool>& enabled, std::atomic<int64_t>& next, const char* off_file) {
	const auto now = Common::CoarseNowNs();
	if (now >= next.load(std::memory_order_relaxed)) {
		next.store(now + 2'000'000'000ll, std::memory_order_relaxed);
		enabled.store(!std::filesystem::exists(off_file), std::memory_order_relaxed);
	}
	return enabled.load(std::memory_order_relaxed);
}
static bool BindMemoEnabled() {
	static std::atomic<bool>    enabled {true};
	static std::atomic<int64_t> next {0};
	return PolledSwitch(enabled, next, "C:/Dev/kyty_bindmemo_off");
}
static bool TrackedAddGapsEnabled() {
	static std::atomic<bool>    enabled {true};
	static std::atomic<int64_t> next {0};
	return PolledSwitch(enabled, next, "C:/Dev/kyty_trackgaps_off");
}
static bool         g_diag_sync_uploaded = false;


namespace {

constexpr uint64_t MiB           = 1024 * 1024;
constexpr uint64_t GdsBufferSize = 64 * 1024;
// GPU-modified ranges come as many small scattered islands, so a readback widens to a window.
constexpr uint64_t DownloadWindowSize = 512 * 1024;

std::pair<Buffer*, uint64_t> UploadMemory(GraphicContext& graphics, CommandScheduler& scheduler,
                                        StreamBuffer& staging, uint64_t size, uint64_t alignment,
                                        vk::BufferUsageFlags usage, const auto& write) {
	const auto [mapped, offset] = staging.Map(size, alignment);
	if (mapped != nullptr) {
		write(mapped, offset);
		staging.Commit();
		return {&staging, offset};
	}

	// Large transfers use the same one-time host allocation as ordinary buffer uploads.
	auto temporary = std::make_unique<Buffer>(graphics, scheduler, MemoryUsage::Upload, 0,
	                                         usage, size);
	write(temporary->Mapped().data(), 0);
	temporary->Flush(0, size);
	auto* buffer = temporary.get();
	scheduler.DeferOperation([owner = std::move(temporary)]() mutable { owner.reset(); });
	return {buffer, 0};
}

} // namespace

void BufferCache::WriteDataBuffer(Buffer& buffer, uint64_t address, const void* source,
                                  uint64_t size) {
	auto* bytes = static_cast<const uint8_t*>(source);
	while (size != 0) {
		const auto chunk  = std::min(size, m_staging_buffer.Size());
		// Copy waits for ring reuse and flushes the fresh host data before submission.
		const auto offset = m_staging_buffer.Copy(bytes, chunk, 4);
		const auto destination_offset = buffer.Offset(address);
		EXIT_IF(destination_offset > buffer.Size() || chunk > buffer.Size() - destination_offset);
		m_scheduler.EndRendering();
		NoteCacheModification(address, chunk, m_scheduler.CurrentTick());
		OverlapNoteCopy(address, chunk, true);
		const CommandBufferPlainScope plain_scope;
		const DiagGpuScope            gpu_scope(m_scheduler, "write data");
		const auto command = m_scheduler.Current().Handle();
		vk::BufferMemoryBarrier2 before {};
		before.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		before.srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		before.dstStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		before.dstAccessMask = vk::AccessFlagBits2::eTransferWrite;
		before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		before.buffer        = buffer.Handle();
		before.offset        = destination_offset;
		before.size          = chunk;
		vk::DependencyInfo dependency {};
		dependency.dependencyFlags          = vk::DependencyFlagBits::eByRegion;
		dependency.bufferMemoryBarrierCount = 1;
		dependency.pBufferMemoryBarriers    = &before;
		command.pipelineBarrier2(dependency);
		const vk::BufferCopy copy {offset, destination_offset, chunk};
		command.copyBuffer(m_staging_buffer.Handle(), buffer.Handle(), 1, &copy);
		auto after          = before;
		after.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		after.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
		after.dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		after.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		dependency.pBufferMemoryBarriers = &after;
		command.pipelineBarrier2(dependency);
		bytes += chunk;
		address += chunk;
		size -= chunk;
	}
}

void BufferCache::Register(BufferId id) {
	ChangeRegister<true>(id);
}

void BufferCache::Unregister(BufferId id) {
	ChangeRegister<false>(id);
}

template <bool insert>
void BufferCache::ChangeRegister(BufferId id) {
	auto& buffer = m_slot_buffers[id];
	PageTable::PageRange pages {};
	EXIT_IF(!(GuestRange {buffer.CpuAddress(), buffer.Size()}.Valid()) ||
	        !PageTable::TryGetPageRange(buffer.CpuAddress(), buffer.Size(), pages));
	for (size_t page = pages.first; page < pages.last_exclusive; ++page) {
		if constexpr (insert) {
			m_page_table[page] = id;
		} else {
			m_page_table[page] = {};
		}
	}
	const auto size_pages = pages.last_exclusive - pages.first;
	const auto table_offset = PageIndex(buffer.CpuAddress()) * sizeof(vk::DeviceAddress);
	if constexpr (insert) {
		m_buffers.emplace(buffer.CpuAddress(), id);
		m_total_used_memory += buffer.Size();
		buffer.lru_id = m_lru_cache.Insert(id, m_gc_tick);
		std::vector<vk::DeviceAddress> addresses;
		addresses.reserve(size_pages);
		for (uint64_t i = 0; i < size_pages; ++i) {
			addresses.push_back(buffer.BufferDeviceAddress() + (i << CACHING_PAGEBITS));
		}
		WriteDataBuffer(m_bda_pagetable_buffer, table_offset,
		                addresses.data(), addresses.size() * sizeof(vk::DeviceAddress));
		QueueBdaSync(buffer.CpuAddress(), buffer.Size());
	} else {
		m_buffers.erase(m_buffers.find(buffer.CpuAddress()));
		m_total_used_memory -= buffer.Size();
		m_lru_cache.Free(buffer.lru_id);
		OverlapNoteShared("the address table of the buffers (an entry cleared)");
		m_bda_pagetable_buffer.Fill(table_offset,
		                            size_pages * sizeof(vk::DeviceAddress), 0);
		buffer.is_deleted = true;
	}
}

void BufferCache::TouchBuffer(const Buffer& buffer) {
	m_lru_cache.Touch(buffer.lru_id, m_gc_tick);
}

void BufferCache::DeleteBuffer(BufferId id) {
	m_buffer_generation++;
	Unregister(id);
	if (m_scheduler.Active()) {
		m_scheduler.DeferOperation([this, id] { m_slot_buffers.erase(id); });
	} else {
		m_slot_buffers.erase(id);
	}
}

// [diag] Tick of the last GPU write per 4 KB page, and synchronous downloads by where their newest
// writer is: already submitted (a side copy would not wait for the current command buffer) or
// still in the current one. Reported every 2 s with the time spent waiting.
namespace {
std::unordered_map<uint64_t, uint64_t> g_diag_page_tick;
uint64_t                               g_page_tick_cleared = 0; // tick of the last clear of g_diag_page_tick
uint64_t                               g_page_tick_clears  = 0; // how often it was cleared
struct DiagMarker { uint64_t program, vaddr, size; };
std::unordered_map<uint64_t, DiagMarker> g_diag_page_marker; // page -> last written binding
thread_local bool                      g_diag_download_write = false; // set by ReadMemory
thread_local const char*               g_diag_read_site      = nullptr; // DiagReadSite
const char*                            g_diag_download_site  = "";      // GPU thread: cause of the current download
struct DiagFlush {
	uint64_t count = 0, bytes = 0;
	double   ms    = 0;
};
std::unordered_map<std::string, DiagFlush> g_diag_flush; // site|class|newest writer program
// [diag] Native stacks of untagged GPU-thread reads that flushed (frames hashed; resolved when printed).
struct DiagStack {
	std::array<void*, 24> frames {};
	uint16_t              count = 0;
	DiagFlush             flush;
};
std::unordered_map<uint64_t, DiagStack> g_diag_flush_stacks;
thread_local DiagStack                  g_diag_pending_stack; // captured in ReadMemory on the calling thread
const DiagStack*                        g_diag_download_stack = nullptr; // GPU thread: stack of the current download

std::string DiagSymbol(void* address) {
#ifdef _WIN32
	static bool initialized = [] {
		SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
		return SymInitialize(GetCurrentProcess(), nullptr, TRUE) != FALSE;
	}();
	static std::unordered_map<void*, std::string> cache;
	if (const auto found = cache.find(address); found != cache.end()) return found->second;
	std::string name = fmt::format("0x{:x}", reinterpret_cast<uint64_t>(address) -
	                                             reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr)));
	if (initialized) {
		alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256] {};
		auto*                     symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
		symbol->SizeOfStruct             = sizeof(SYMBOL_INFO);
		symbol->MaxNameLen               = 255;
		DWORD64 displacement             = 0;
		if (SymFromAddr(GetCurrentProcess(), reinterpret_cast<DWORD64>(address), &displacement, symbol)) {
			name = symbol->Name;
			if (name.size() > 60) name = name.substr(name.size() - 60);
		}
	}
	cache.emplace(address, name);
	return name;
#else
	return fmt::format("{}", address);
#endif
}

// A download whose bytes were all last written in an already submitted command buffer copies them
// in a one-off command buffer of its own: its leading barrier orders it after every earlier
// submission, so it waits for those, not for the work recorded in the current command buffer.
struct SideCopy {
	vk::Device        device;
	vk::CommandPool   pool;
	vk::CommandBuffer buffer;
	vk::Fence         fence;
};
SideCopy* g_side_copy = nullptr;

// Opt-in (C:/Dev/kyty_sidecopy_on): with marks taken at bind time it read GPU-written arguments
// before their writer ran (stale indirect-dispatch sizes, GPU hangs); 3 boots with it off were clean.
// Its gain was within noise (7.3 vs 7.1 fps).
bool SideCopyEnabled() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_sidecopy_on"); // [diag] run-time A/B
	}
	return on;
}
struct DiagDownloads {
	uint64_t older = 0, current = 0, unknown = 0;
	double   older_ms = 0, current_ms = 0, unknown_ms = 0;
	std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> regions; // 1 MB region -> count, bytes
	uint64_t reads = 0, writes = 0;
	uint64_t fault_exact = 0, fault_page_only = 0; // read fault byte inside an exact GPU-written range, or only its page
	std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> fault_programs; // marker of the faulting page -> exact, page only
	uint64_t copied = 0, changed = 0; // bytes downloaded, and how many differed from guest memory
	// What one download asks of the GPU: copy commands, their regions and bytes; the regions by size class.
	uint64_t copy_calls = 0, copy_regions = 0, copy_bytes = 0, copy_most = 0;
	std::array<uint64_t, 5> copy_region_sizes {}; // < 64 B, < 4 KB, < 64 KB, < 1 MB, larger
	uint64_t side = 0;
	double   side_ms = 0;
	struct ByProgram { uint64_t pages = 0, changed = 0, binding = 0, bindings = 0; uint64_t last_vaddr = 0; };
	std::unordered_map<uint64_t, ByProgram> programs; // marking program -> downloaded pages
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_diag_downloads;
} // namespace

// [diag] For diagnostics elsewhere (this file has the Windows headers): the cycles the calling
// thread has run, and the cycle counter now.
uint64_t DiagThreadCycles() {
#ifdef _WIN32
	ULONG64 cycles = 0;
	QueryThreadCycleTime(GetCurrentThread(), &cycles);
	return cycles;
#else
	return 0;
#endif
}
uint64_t DiagCycleCounter() {
#ifdef _WIN32
	return static_cast<uint64_t>(__rdtsc());
#else
	return 0;
#endif
}

// [diag] For diagnostics elsewhere: the function an address lies in.
std::string DiagSymbolName(void* address) {
	return DiagSymbol(address);
}

namespace {
// Marks of written ranges over 1 MB: a per-page entry would cost a map insert per 4 KB page
// for every dispatch (a 2.8 GB binding is 700k pages).
struct LargeMark {
	uint64_t begin, end, tick;
	uint64_t seq = 0; // write sequence of the newest stamp (background readback)
};
std::unordered_map<uint64_t, uint64_t> g_page_seq; // 4 KB page -> write sequence of its newest stamp
uint64_t                               g_page_seq_floor = 0; // after a clear of g_page_seq

void NoteWriteSeq(uint64_t vaddr, uint64_t size, uint64_t seq);
uint64_t NewestWriteSeq(uint64_t begin, uint64_t end);
std::vector<LargeMark> g_large_marks;
uint64_t               g_large_evicted_tick = 0; // newest tick of a dropped mark: applies anywhere
// The same for the write sequence of a dropped mark. Without it a background readback recorded before a write
// whose mark was dropped since could publish over that write (many ranges over 1 MB - the bounds of buffers
// written by address, 2026-12-23 - push each other out of the list: garbage V#s in the next shader's walk).
uint64_t               g_large_evicted_seq = 0;

void NoteLargeMark(uint64_t begin, uint64_t end, uint64_t tick) {
	for (auto& mark: g_large_marks) {
		if (mark.begin == begin && mark.end == end) {
			mark.tick = tick;
			return;
		}
	}
	if (g_large_marks.size() >= 2048u) {
		auto oldest = std::ranges::min_element(g_large_marks, {}, &LargeMark::tick);
		g_large_evicted_tick = std::max(g_large_evicted_tick, oldest->tick);
		g_large_evicted_seq  = std::max(g_large_evicted_seq, oldest->seq);
		*oldest = g_large_marks.back();
		g_large_marks.pop_back();
	}
	g_large_marks.push_back({begin, end, tick});
}

// Newest tick of a large mark over [begin, end), 0 if none.
uint64_t NewestLargeMark(uint64_t begin, uint64_t end) {
	uint64_t newest = g_large_evicted_tick;
	for (const auto& mark: g_large_marks) {
		if (mark.begin < end && begin < mark.end) newest = std::max(newest, mark.tick);
	}
	return newest;
}

// [diag] The last events of the cache's GPU-written bookkeeping, for DiagStalePage: 'W' written binding (extra 1 =
// tracked), 'S' download recorded and ranges subtracted (extra = which place), 'R' label readback recorded,
// 'P' label readback published, 'K' label readback skipped as older than a write, 'U' unmarked (extra = path).
struct DiagEvent {
	char     type = 0;
	uint32_t extra = 0;
	uint64_t begin = 0, end = 0, tick = 0;
};
constexpr size_t       DiagEventCount = size_t {1} << 18u;
std::vector<DiagEvent> g_diag_events(DiagEventCount);
uint64_t               g_diag_event_next = 0;
inline void DiagEventNote(char type, uint64_t begin, uint64_t end, uint64_t tick, uint32_t extra = 0) {
	g_diag_events[g_diag_event_next++ % DiagEventCount] = {type, extra, begin, end, tick};
}

// [diag] Which path last took the GPU-written mark off a page (and at which tick): 1, 2 SettleDownloaded (whole
// window, gaps), 3 TryFastReadFault, 4 shared granule, 5 PublishReadback, 6 ReadMemory, 7 garbage collector.
struct DiagUnmark {
	uint32_t reason = 0;
	uint64_t tick = 0, count = 0;
};
std::unordered_map<uint64_t, DiagUnmark> g_diag_unmarks;
void DiagNoteUnmark(uint64_t vaddr, uint64_t size, uint32_t reason, uint64_t tick) {
	if (size == 0u) return;
	DiagEventNote('U', vaddr, vaddr + size, tick, reason);
	if (g_diag_unmarks.size() > (size_t {1} << 20u)) g_diag_unmarks.clear();
	for (uint64_t page = vaddr >> 12u; page <= (vaddr + size - 1u) >> 12u; ++page) {
		auto& entry  = g_diag_unmarks[page];
		entry.reason = reason;
		entry.tick   = tick;
		entry.count++;
	}
}

bool WriteTrackOff() {
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_writetrack_off"); // [diag] run-time A/B
	}
	return off;
}

// Wide windows are opt-in: two runs with them on lost the device in a heavy scene (cause unknown).
bool WideWindowOff() {
	static int64_t checked = 0;
	static bool    off     = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = !std::filesystem::exists("C:/Dev/kyty_widewindow_on"); // [diag] run-time A/B
	}
	return off;
}

struct DiagCollect {
	uint64_t collects = 0, entries = 0, pages = 0, skipped = 0, no_slot = 0, sync_downloads = 0, sync_pages = 0;
	uint64_t marked = 0, expired = 0, hot_full = 0, sync_skipped = 0, hot_skipped_binds = 0;
	double   sync_ms = 0, sync_skipped_ms = 0;
	uint64_t gpu_fill_binds = 0, gpu_fill_dwords = 0;
} g_diag_collect;

struct DiagReadback {
	uint64_t batches = 0, recorded_bytes = 0, published_bytes = 0, skipped_newer = 0, released_pages = 0;
	uint64_t lazy_skipped_bytes = 0, lazy_learned = 0, lazy_again = 0; // lazy readback: left out; chunks new / met again
	uint64_t lazy_window_left_bytes = 0, lazy_windows_left = 0;        // downloads: left in their windows
} g_diag_readback;

constexpr uint32_t ReadbackChunkBits = 16;

// [diag] The window part of lazy readback alone can be switched off: file C:/Dev/kyty_lazywindows_off (polled).
bool LazyWindowsOn() {
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_lazywindows_off");
	}
	return !off;
}

// Lazy readback, the download of a window (ReadMemory -> DownloadBufferMemory): the pages the access needs, and
// whether untracked GPU-written ranges outside them and outside every wanted chunk were left as they are.
struct LazyDownload {
	bool     active = false, left = false;
	uint64_t need_begin = 0, need_end = 0;
};
thread_local LazyDownload t_lazy_download;

// Walker window batch. On by default (2026-12-25; clean from boot in four gameplay boots, same-boot A/B: the
// execution thread's wait per operation -55%, its time per operation -15%). Off: polled file
// C:/Dev/kyty_windowbatch_off, or KYTY_WINDOW_BATCH=0.
// A resource walk that meets GPU-written memory downloads its 512 KB window: copy, submit, wait. A run of dispatches
// walks one object each, the objects lie in windows of their own, and the run's writers have all finished before it
// starts: ~40 GPU round trips a frame in Wolverine, none of them waiting for GPU work. With the batch, the windows
// walks had bytes copied from are remembered; a walk's download that has bytes to copy also records the copies of
// every remembered window that is GPU-written now and whose large marks are all in submitted command buffers, and
// one wait serves them all. Every window goes through DownloadBufferMemory as an access at that moment would send
// it: the same bytes, the same bit rule, the same settle granularity. Nothing is reordered; the copies of one frame
// are recorded together instead of one command buffer each.
// (One execution thread: not with the thread split's download hand-over.)
bool WalkerBatchOn() {
	static const bool disabled = [] {
		const char* value = std::getenv("KYTY_WINDOW_BATCH");
		return value != nullptr && value[0] == '0';
	}();
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_windowbatch_off"); // (safe to change at run time)
	}
	return !disabled && !off;
}
// A sync download leaves its publish in this list instead of waiting for its copy (taken by DownloadBufferMemory
// on entry, as t_lazy_download is, so that nothing running inside it meets the list).
thread_local std::vector<Common::UniqueFunction<void>>* t_defer_publish = nullptr;
struct WalkerBatch {
	bool                                       active = false;
	uint64_t                                   main_begin = 0, main_end = 0; // the walk's own window
	std::vector<Common::UniqueFunction<void>>  publishes;                    // copies recorded, bytes not in guest memory yet
	std::vector<std::pair<uint64_t, uint64_t>> windows;                      // the remembered windows that joined
} g_walker_batch; // execution thread
struct WalkerWindow {
	int64_t walked = 0; // a walk's own download last had bytes to copy from it
};
std::unordered_map<uint64_t, WalkerWindow> g_walker_windows; // by window start; execution thread
struct DiagWalkerBatch {
	uint64_t batches = 0, added = 0, with_bytes = 0, not_submitted = 0, forgotten = 0;
	double   wait_ms = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_diag_walker_batch;
// Pages of a window whose copy is recorded and whose bytes are not published yet keep their GPU-written mark.
bool WalkerBatchHolds(uint64_t vaddr, uint64_t size) {
	const auto& batch = g_walker_batch;
	if (!batch.active) return false;
	if (batch.main_begin < vaddr + size && vaddr < batch.main_end) return true;
	for (const auto& [begin, end]: batch.windows)
		if (begin < vaddr + size && vaddr < end) return true;
	return false;
}

bool LazyReadbackOn() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_LAZY_READBACK");
		return value == nullptr || value[0] != '0';
	}();
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_lazyreadback_off"); // (safe to change at run time)
	}
	return enabled && !off;
}

struct DiagWriteTrack {
	uint64_t filtered_pages = 0, kept_pages = 0, windows = 0, skipped_windows = 0, not_settled = 0;
	uint64_t waits_done = 0; // newest tracked writer already finished
	uint64_t wide = 0;       // faults that settled a TrackedWindowSize window
	uint64_t untracked_kept = 0; // untracked dirty ranges a tracked binding left untracked
	double   wait_ms = 0, fault_ms = 0;
	uint64_t faults = 0;
} g_diag_write_track;

// [diag] Which GPU-written pages the game actually touches (read or write fault), per 2 s and
// since start: sizes a "copy only what the CPU reads" collector and shows how fast the set churns.
struct DiagReadSet {
	std::unordered_set<uint64_t> cur, prev, ever, cur_windows; // 4 KB pages / 512 KB windows
	uint64_t                     faults = 0, writes = 0, untracked_faults = 0, ever_at_last = 0;
	void Note(uint64_t vaddr, uint64_t window_start, bool tracked, bool is_write) {
		if (!tracked) {
			untracked_faults++;
			return;
		}
		faults++;
		writes += is_write ? 1u : 0u;
		cur.insert(vaddr >> 12u);
		ever.insert(vaddr >> 12u);
		cur_windows.insert(window_start >> 19u);
	}
} g_diag_read_set;
} // namespace

void BufferCache::DiagDescribe(uint64_t vaddr, uint64_t size) {
	const auto page   = vaddr >> 12u;
	const auto found  = g_diag_page_tick.find(page);
	uint32_t   bit    = 2u;
	if (m_write_track != nullptr && vaddr + size <= ShaderRecompiler::WriteTrackCoverage) {
		const auto* words = reinterpret_cast<const uint32_t*>(m_write_track->Mapped().data());
		bit               = (words[page >> 5u] >> (page & 31u)) & 1u;
	}
	std::fprintf(stderr,
	             "[diag]   state 0x%llx+%llu: page gpu-modified %d, dirty bytes %d, tracked %d, bitmap bit %u (2 = n/a), "
	             "page tick %lld, newest large mark %llu, current tick %llu\n",
	             (unsigned long long)vaddr, (unsigned long long)size, m_memory_tracker.IsRegionGpuModified(vaddr, size),
	             m_gpu_modified_ranges.Intersects(vaddr, size), m_tracked_ranges.Intersects(vaddr, size), bit,
	             found != g_diag_page_tick.end() ? (long long)found->second : -1LL,
	             (unsigned long long)NewestLargeMark(vaddr, vaddr + size), (unsigned long long)m_scheduler.CurrentTick());
}

// [diag] A walk read garbage from this page: its tracking state, who unmarked it last, and where guest memory
// differs from the GPU buffer right now (copy + wait).
void BufferCache::DiagStalePage(uint64_t vaddr) {
	const auto page = vaddr & ~uint64_t {4095};
	DiagDescribe(page, 4096u);
	if (const auto found = g_diag_unmarks.find(page >> 12u); found != g_diag_unmarks.end())
		std::fprintf(stderr, "[diag]   last unmarked by path %u at tick %llu (%llu times in all)\n", found->second.reason,
		             (unsigned long long)found->second.tick, (unsigned long long)found->second.count);
	else
		std::fprintf(stderr, "[diag]   never unmarked\n");
	{
		// The events over this page, oldest first (the last 90 of them).
		std::vector<DiagEvent> hits;
		const auto             count = std::min<uint64_t>(g_diag_event_next, DiagEventCount);
		for (uint64_t back = count; back >= 1u; --back) {
			const auto& event = g_diag_events[(g_diag_event_next - back) % DiagEventCount];
			if (event.begin < page + 4096u && page < event.end) hits.push_back(event);
		}
		std::string text;
		for (size_t i = hits.size() > 90u ? hits.size() - 90u : 0u; i < hits.size(); ++i)
			text += fmt::format(" [{}{} 0x{:x}+0x{:x} t{}]", hits[i].type, hits[i].extra, hits[i].begin,
			                    hits[i].end - hits[i].begin, hits[i].tick);
		std::fprintf(stderr, "[diag]   %zu events over the page in the last %llu, write seq now %llu:%s\n", hits.size(),
		             (unsigned long long)count, (unsigned long long)m_write_seq, text.c_str());
	}
	std::vector<uint32_t> gpu(1024), guest(1024);
	if (!LibKernel::Memory::TryReadBacking(page, guest.data(), 4096u) || !DiagReadGpuBuffer(page, 4096u, gpu.data())) {
		std::fprintf(stderr, "[diag]   (no buffer or no backing to compare)\n");
		return;
	}
	{
		// Is the buffer's content still changing (work in flight that the wait above did not cover)? And which
		// buffer is it?
		std::vector<uint32_t> again(1024), guest_again(1024);
		const bool            read = DiagReadGpuBuffer(page, 4096u, again.data());
		(void)LibKernel::Memory::TryReadBacking(page, guest_again.data(), 4096u);
		uint32_t moved = 0, guest_moved = 0;
		for (uint32_t i = 0; i < 1024u; ++i) {
			moved += again[i] != gpu[i] ? 1u : 0u;
			guest_moved += guest_again[i] != guest[i] ? 1u : 0u;
		}
		const auto  id     = FindBuffer(page, 4096u);
		const auto& buffer = m_slot_buffers[id];
		std::fprintf(stderr, "[diag]   second GPU read %d: %u dwords changed since the first; guest memory: %u changed; buffer at "
		             "0x%llx size 0x%llx sparse %d shared %d; the header at +0x500: guest %08x %08x %08x %08x gpu %08x %08x %08x %08x\n",
		             read ? 1 : 0, moved, guest_moved, (unsigned long long)buffer.CpuAddress(), (unsigned long long)buffer.Size(),
		             buffer.sparse ? 1 : 0, buffer.shared ? 1 : 0, guest[0x140], guest[0x141], guest[0x142], guest[0x143], gpu[0x140],
		             gpu[0x141], gpu[0x142], gpu[0x143]);
	}
	uint32_t    differ = 0;
	std::string text;
	for (uint32_t i = 0; i < 1024u; ++i) {
		if (gpu[i] == guest[i]) continue;
		if (differ++ < 24u) text += fmt::format(" +0x{:x}: guest {:08x} gpu {:08x}", i * 4u, guest[i], gpu[i]);
	}
	std::fprintf(stderr, "[diag]   page 0x%llx: %u of 1024 dwords differ between guest memory and the GPU buffer:%s\n",
	             (unsigned long long)page, differ, text.c_str());
	std::fflush(stderr);
}

bool BufferCache::DiagReadGpuBuffer(uint64_t vaddr, uint64_t size, void* out) {
	const auto id = FindBuffer(vaddr, size);
	if (IsBufferInvalid(id)) return false;
	auto&      buffer   = m_slot_buffers[id];
	auto       download = m_download_buffer.MapDownload(size, 64);
	auto&      command  = m_scheduler.Current();
	command.EndRendering();
	const auto        native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1, &before,
	                       0, nullptr, 0, nullptr);
	const vk::BufferCopy copy {buffer.Offset(vaddr), download.offset, size};
	native.copyBuffer(buffer.Handle(), download.buffer->Handle(), 1, &copy);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 1, &after, 0,
	                       nullptr, 0, nullptr);
	const auto tick = m_scheduler.CurrentTick();
	m_scheduler.Wait(tick);
	download.buffer->Invalidate(download.offset, size);
	std::memcpy(out, download.mapped, size);
	return true;
}

bool BufferCache::WriteTrackActive(uint64_t vaddr, uint64_t size) {
	return m_write_track != nullptr && vaddr != 0 && size != 0 &&
	       vaddr + size <= ShaderRecompiler::WriteTrackCoverage && !WriteTrackOff();
}

uint64_t BufferCache::WriteTrackAddress() const {
	return m_write_track != nullptr ? m_write_track->BufferDeviceAddress() : 0;
}

void BufferCache::StampWrites() {
	if (m_unstamped_writes.empty()) return;
	const auto tick    = m_scheduler.CurrentTick();
	const auto seq     = ++m_write_seq;
	auto       pending = std::move(m_unstamped_writes);
	m_unstamped_writes.clear();
	for (const auto& [vaddr, size]: pending) {
		DiagNoteGpuWrite(vaddr, size, tick);
		NoteWriteSeq(vaddr, size, seq);
	}
	m_unstamped_writes.clear(); // DiagNoteGpuWrite queues them again
	m_readback_pending.insert(m_readback_pending.end(), m_unstamped_readback.begin(), m_unstamped_readback.end());
	m_unstamped_readback.clear();
}

namespace {
void NoteWriteSeq(uint64_t vaddr, uint64_t size, uint64_t seq) {
	if (size > (1u << 20u)) {
		for (auto& mark: g_large_marks)
			if (mark.begin == vaddr && mark.end == vaddr + size) mark.seq = seq;
		return;
	}
	if (g_page_seq.size() > (1u << 20u)) {
		g_page_seq.clear();
		g_page_seq_floor = seq; // every dropped entry was stamped at or before this sequence
	}
	for (uint64_t page = vaddr >> 12u; page <= (vaddr + size - 1u) >> 12u; ++page) g_page_seq[page] = seq;
}

// Newest write sequence over [begin, end): page stamps, large marks, or the floors of dropped ones.
uint64_t NewestWriteSeq(uint64_t begin, uint64_t end) {
	uint64_t newest = std::max(g_page_seq_floor, g_large_evicted_seq);
	for (uint64_t page = begin >> 12u; page <= (end - 1u) >> 12u; ++page)
		if (const auto found = g_page_seq.find(page); found != g_page_seq.end()) newest = std::max(newest, found->second);
	for (const auto& mark: g_large_marks)
		if (mark.begin < end && begin < mark.end) newest = std::max(newest, mark.seq);
	return newest;
}
} // namespace

bool BufferCache::HonestLabelsEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_HONEST_LABELS");
		return value == nullptr || value[0] != '0';
	}();
	// [diag] Run-time A/B: C:/Dev/kyty_honestlabels_off. Labels already queued keep their order
	// (CommandProcessor::ReleaseMem queues a later label at the same address behind them).
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_honestlabels_off");
	}
	return enabled && !off;
}

uint64_t BufferCache::RecordReadback() {
	constexpr uint64_t StagingSize = uint64_t {64} << 20u;
	constexpr uint64_t MaxRange    = uint64_t {4} << 20u;
	if (m_readback_pending.empty()) return 0;
	RangeSet wanted;
	for (const auto& [vaddr, size]: m_readback_pending) wanted.Add(vaddr, size);
	m_readback_pending.clear();
	// The parts still GPU-written and not tracked (tracked ranges keep the fault path until phase 3).
	std::vector<std::pair<uint64_t, uint64_t>> ranges;
	uint64_t                                   total = 0;
	wanted.ForEach([&](uint64_t begin, uint64_t end) {
		if (end - begin > MaxRange) return;
		m_gpu_modified_ranges.ForEachInRange(begin, end - begin, [&](uint64_t first, uint64_t last) {
			uint64_t at = first;
			m_tracked_ranges.ForEachInRange(first, last - first, [&](uint64_t t0, uint64_t t1) {
				if (at < t0) ranges.emplace_back(at, t0);
				at = std::max(at, t1);
			});
			if (at < last) ranges.emplace_back(at, last);
		});
	});
	if (LazyReadbackOn()) {
		// Only what lies in chunks a CPU access met GPU-written (NoteReadbackWanted).
		const auto                                 now = Common::CoarseNowNs();
		std::vector<std::pair<uint64_t, uint64_t>> kept;
		for (const auto& [b, e]: ranges) {
			bool open = false; // the last kept piece belongs to this range and ends where the next chunk begins
			for (uint64_t at = b; at < e;) {
				const auto chunk = at >> ReadbackChunkBits;
				const auto next  = std::min(e, (chunk + 1u) << ReadbackChunkBits);
				const auto found = m_readback_wanted.find(chunk);
				if (found != m_readback_wanted.end() && found->second.until > now) {
					if (open) kept.back().second = next;
					else kept.emplace_back(at, next);
					open = true;
				} else {
					g_diag_readback.lazy_skipped_bytes += next - at;
					open = false;
				}
				at = next;
			}
		}
		ranges = std::move(kept);
	}
	for (const auto& [b, e]: ranges) total += Common::AlignUp(e - b, 16);
	if (ranges.empty() || total > StagingSize) return 0;
	if (m_readback_staging == nullptr) {
		m_readback_staging = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
		                                              vk::BufferUsageFlagBits::eTransferDst, StagingSize);
	}
	// Ring allocation in submission order; a batch that does not fit is left to the fault path.
	auto offset = m_readback_head % StagingSize;
	if (offset + total > StagingSize) offset = 0, m_readback_head += StagingSize - m_readback_head % StagingSize;
	if (m_readback_head + total - m_readback_tail > StagingSize) return 0;
	ReadbackBatch batch;
	batch.seq   = m_write_seq;
	batch.begin = m_readback_head;
	const CommandBufferPlainScope overlap_scope; // copies of known ranges
	const DiagGpuScope            gpu_scope(m_scheduler, "readback copies");
	for (const auto& [b, e]: ranges) OverlapNoteCopy(b, e - b, false);
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto        native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1, &before,
	                       0, nullptr, 0, nullptr);
	uint64_t at = offset;
	for (const auto& [b, e]: ranges) {
		const auto id = FindBuffer(b, e - b);
		if (IsBufferInvalid(id)) continue;
		auto& buffer = m_slot_buffers[id];
		if (buffer.shared || (buffer.sparse && buffer.AnyGranuleShared(buffer.Offset(b), e - b)))
			continue; // their faults only wait for the writer
		const vk::BufferCopy copy {buffer.Offset(b), at, e - b};
		native.copyBuffer(buffer.Handle(), m_readback_staging->Handle(), 1, &copy);
		batch.copies.push_back({b, e - b, at});
		DiagEventNote('R', b, e, m_scheduler.CurrentTick(), static_cast<uint32_t>(batch.seq));
		at += Common::AlignUp(e - b, 16);
	}
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 1, &after, 0,
	                       nullptr, 0, nullptr);
	m_readback_head += total;
	batch.end       = m_readback_head;
	const auto id   = ++m_readback_next;
	m_readback_batches.emplace(id, std::move(batch));
	g_diag_readback.recorded_bytes += total;
	g_diag_readback.batches++;
	return id;
}

// Phase A of docs/shared-memory.md: a buffer of at least SharedMinimumSize whose guest bytes are
// one backing run lives on that imported guest RAM. Boot-time switch: KYTY_SHARED_HEAP=1 or the file
// C:/Dev/kyty_sharedheap_on (a buffer cannot change memory at run time).
bool SharedHeapEnabled(const GraphicContext& graphics) {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SHARED_HEAP");
		return (value != nullptr && value[0] == '1') || std::filesystem::exists("C:/Dev/kyty_sharedheap_on");
	}();
	return enabled && graphics.external_memory_host_enabled;
}

// Phase B: KYTY_SPARSE_HEAP=1 or C:/Dev/kyty_sparseheap_on at boot.
bool SparseHeapEnabled(const GraphicContext& graphics) {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SPARSE_HEAP");
		return (value != nullptr && value[0] == '1') || std::filesystem::exists("C:/Dev/kyty_sparseheap_on");
	}();
	return enabled && graphics.external_memory_host_enabled && graphics.sparse_buffer_enabled;
}

struct DiagSparse {
	uint64_t heap_faults = 0, queued = 0, migrated = 0, migrations = 0, skipped_copies = 0, waits = 0;
	double   migration_ms = 0, wait_ms = 0;
} g_diag_sparse;

// [diag] Faults from other threads: time until the GPU thread runs them vs time running them.
struct DiagFaultLatency {
	uint64_t remote = 0, during_gpu_wait = 0, fast_done = 0, fast_rejected = 0;
	// [diag] "fault kinds 2s": [0 read, 1 write][0 nothing left to do, 1 settled without a copy, 2 downloaded].
	uint64_t kind_count[2][3] {};
	double   kind_ms[2][3] {};
	// Why the fast path said no: 0 blocked (walker batch / GC), 1 no buffer or not plain, 2 a guarded or waiting window,
	// 3 no finished tracked writer known, 4 needs a copy.
	uint64_t fast_no[5] {};
	double   queue_ms = 0, work_ms = 0, during_gpu_wait_ms = 0;
} g_diag_fault_latency;
// [diag] Fault join (BufferCache::FlushWriteFault), and its run-time switch: the file C:/Dev/kyty_faultjoin_on.
std::atomic<uint64_t> g_diag_fault_joined {0}, g_diag_fault_join_saved {0}, g_diag_fault_join_ns {0};
bool FaultJoinOn() {
	static std::atomic<int64_t> checked {0};
	static std::atomic<bool>    on {false};
	const auto now = Common::CoarseNowNs();
	if (auto last = checked.load(std::memory_order_relaxed);
	    now - last > 2'000'000'000ll && checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
		std::error_code ec;
		on.store(std::filesystem::exists("C:/Dev/kyty_faultjoin_on", ec), std::memory_order_relaxed);
	}
	return on.load(std::memory_order_relaxed);
}

struct DiagLazy {
	uint64_t scans = 0, sync_scans = 0, words = 0, written_pages = 0, unprotected_binds = 0;
} g_diag_lazy;

struct DiagShared {
	uint64_t downloads = 0, waits = 0, skipped_uploads = 0, skipped_upload_bytes = 0;
	double   wait_ms = 0;
} g_diag_shared;

bool BufferCache::TrackedReadbackEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_TRACKED_READBACK");
		return value != nullptr && value[0] == '1';
	}();
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_trackedreadback_on");
	}
	return (enabled || on) && HonestLabelsEnabled() && ShaderRecompiler::WriteTrackingEnabled();
}

void BufferCache::AddGpuModifiedExceptHot(uint64_t vaddr, uint64_t size) {
	const auto end = vaddr + size;
	uint64_t   at  = vaddr;
	for (auto it = m_hot_pages.lower_bound(vaddr >> 12u); it != m_hot_pages.end() && (*it << 12u) < end; ++it) {
		const auto page_begin = std::max(*it << 12u, vaddr);
		const auto page_end   = std::min((*it + 1u) << 12u, end);
		if (m_memory_tracker.IsRegionGpuModified(page_begin, page_end - page_begin)) continue;
		if (at < page_begin) m_gpu_modified_ranges.Add(at, page_begin - at);
		at = page_end;
		g_diag_collect.hot_skipped_binds++;
	}
	if (at < end) m_gpu_modified_ranges.Add(at, end - at);
}

bool BufferCache::HotWritePending(uint64_t begin, uint64_t end) const {
	if (m_collect_ranges.Intersects(begin, end - begin)) return true;
	return false;
}

void BufferCache::CopyGpuDwords(std::span<const std::pair<uint32_t, uint64_t>> fills, vk::Buffer dst,
                                uint64_t dst_offset) {
	if (fills.empty()) return;
	std::vector<std::pair<vk::Buffer, vk::BufferCopy>> copies, readbacks;
	const auto                                         tick = m_scheduler.CurrentTick();
	for (const auto& [index, address]: fills) {
		if (index == UINT32_MAX) {
			// Once per address and tick: every dispatch of a batch asks for the same headers.
			if (m_dword_readback_tick.size() > (size_t {1} << 16u)) m_dword_readback_tick.clear();
			auto& last = m_dword_readback_tick[address];
			if (last == tick + 1u) continue;
			last = tick + 1u;
		}
		const auto id = FindBuffer(address, 4u);
		if (IsBufferInvalid(id)) continue;
		// A copy that reads what a shader wrote: after the other recorder's writes of it (thread split).
		OverlapNoteCopyAs(address, 4u, false, "the walker's dwords copied on the GPU");
		const auto& buffer = m_slot_buffers[id];
		if (index == UINT32_MAX) {
			if (m_dword_readback == nullptr) {
				m_dword_readback = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
				                                            vk::BufferUsageFlagBits::eTransferDst, uint64_t {DwordReadbackSlots} * 4u);
			}
			// (the oldest entry's slot is the one the ring hands out next)
			if (m_dword_readbacks.size() >= DwordReadbackSlots) m_dword_readbacks.pop_front();
			const auto slot = m_dword_readback_next++ % DwordReadbackSlots;
			m_dword_readbacks.push_back({address, tick, slot});
			readbacks.push_back({buffer.Handle(), vk::BufferCopy {buffer.Offset(address), uint64_t {slot} * 4u, 4u}});
			continue;
		}
		copies.push_back({buffer.Handle(), vk::BufferCopy {buffer.Offset(address), dst_offset + uint64_t {index} * 4u, 4u}});
	}
	if (copies.empty() && readbacks.empty()) return;
	const DiagGpuScope gpu_scope(m_scheduler, "walker dword fills");
	if (DiagSeqOn()) DiagSeq("F fill copies: %zu flat dwords, %zu read back (barrier, copies, barrier)", copies.size(), readbacks.size());
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto        native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1, &before,
	                       0, nullptr, 0, nullptr);
	for (const auto& [source, copy]: copies) native.copyBuffer(source, dst, 1, &copy);
	for (const auto& [source, copy]: readbacks) native.copyBuffer(source, m_dword_readback->Handle(), 1, &copy);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eUniformRead | vk::AccessFlagBits::eMemoryRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, 1, &after,
	                       0, nullptr, 0, nullptr);
	if (!readbacks.empty()) m_scheduler.RequestHostReadBarrier();
	g_diag_collect.gpu_fill_binds++;
	g_diag_collect.gpu_fill_dwords += copies.size();
}

static const uint32_t* g_diag_drop_words = nullptr; // the 32 flag words, mapped

void DiagWindowDropsAtLoss() {
	if (g_diag_drop_words == nullptr) return;
	std::string text;
	for (uint32_t word = 0; word < 32u; ++word)
		for (uint32_t bits = g_diag_drop_words[word]; bits != 0u; bits &= bits - 1u)
			text += fmt::format(" {}", 1023u - (word * 32u + static_cast<uint32_t>(std::countr_zero(bits))));
	std::fprintf(stderr, "[diag] stores by address outside their bound, flag slots (shader hash & 1023) set at the loss:%s\n",
	             text.empty() ? " none" : text.c_str());
}

void BufferCache::TakeWindowDrops(std::vector<uint32_t>& slots) {
	if (m_write_track == nullptr) return;
	g_diag_drop_words = reinterpret_cast<const uint32_t*>(m_write_track->Mapped().data()) +
	                    (((ShaderRecompiler::WriteTrackCoverage >> 12u) - 1024u) >> 5u);
	constexpr uint64_t Pages = ShaderRecompiler::WriteTrackCoverage >> 12u;
	constexpr uint64_t First = (Pages - 1024u) >> 5u; // first of the 32 flag words
	m_write_track->Invalidate(First * 4u, 32u * 4u);
	auto* words = reinterpret_cast<uint32_t*>(m_write_track->Mapped().data()) + First;
	bool  any   = false;
	for (uint32_t word = 0; word < 32u; ++word) {
		uint32_t bits = words[word];
		while (bits != 0u) {
			const auto bit = static_cast<uint32_t>(std::countr_zero(bits));
			bits &= bits - 1u;
			slots.push_back(1023u - (word * 32u + bit));
			any = true;
		}
	}
	if (any) {
		std::memset(words, 0, 32u * 4u);
		m_write_track->Flush(First * 4u, 32u * 4u);
	}
}

void BufferCache::TakeDwordReadbacks(std::vector<std::pair<uint64_t, uint32_t>>& out) {
	if (m_dword_readbacks.empty() || !m_scheduler.IsFree(m_dword_readbacks.front().tick)) return;
	m_dword_readback->Invalidate(0, m_dword_readback->Size());
	const auto* words = reinterpret_cast<const uint32_t*>(m_dword_readback->Mapped().data());
	uint64_t    done  = m_dword_readbacks.front().tick; // ticks up to here are known to be done
	while (!m_dword_readbacks.empty()) {
		const auto& entry = m_dword_readbacks.front();
		if (entry.tick > done) {
			if (!m_scheduler.IsFree(entry.tick)) break;
			done = entry.tick;
		}
		out.emplace_back(entry.address, words[entry.slot]);
		m_dword_readbacks.pop_front();
	}
}

void BufferCache::MarkHot(uint64_t vaddr, uint64_t size) {
	for (uint64_t page = vaddr >> 12u; page <= (vaddr + size - 1u) >> 12u; ++page) {
		if (m_hot_pages.size() >= CollectCapacity) {
			g_diag_collect.hot_full++;
			return;
		}
		const auto address = page << 12u;
		if (m_hot_pages.contains(page) || m_memory_tracker.IsRegionGpuModified(address, 4096u)) continue;
		m_memory_tracker.SetHot(address, 4096u, true);
		m_hot_pages.insert(page);
		g_diag_collect.marked++;
	}
}

void BufferCache::ExpireHot() {
	// Collections in flight list these pages and clear the bits of what they copy: publish them
	// first, so a bit left set afterwards marks every write no collection will publish.
	PublishPendingCollects();
	for (const auto page: m_hot_pages) {
		const auto address = page << 12u;
		m_memory_tracker.SetHot(address, 4096u, false);
		// A clean page may still get writes recorded since the last collection (their bits are
		// set): it becomes GPU-dirty, and its next fault downloads it when its bit says so.
		// A CPU-dirty page holds the newest data; its next binding uploads it.
		if (m_memory_tracker.MarkGpuModifiedIfClean(address, 4096u)) m_gpu_modified_ranges.Add(address, 4096u);
		g_diag_collect.expired++;
	}
	m_hot_pages.clear();
	m_hot_epoch = std::chrono::steady_clock::now();
}

bool BufferCache::LazyProtectEnabled() const {
	// On unless KYTY_LAZY_PROTECT=0 or C:/Dev/kyty_lazyprotect_off at boot.
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_LAZY_PROTECT");
		return (value == nullptr || value[0] != '0') && !std::filesystem::exists("C:/Dev/kyty_lazyprotect_off");
	}();
	return enabled && m_write_track != nullptr && HonestLabelsEnabled() && !TrackedReadbackEnabled() &&
	       !SparseHeapEnabled(m_graphics) && !SharedHeapEnabled(m_graphics);
}

void BufferCache::SetUnprotectedClean(uint64_t begin, uint64_t end) {
	// The iteration holds the region lock, so the changes come after it.
	std::vector<std::pair<uint64_t, uint64_t>> clean;
	uint64_t                                   at = begin;
	m_memory_tracker.ForEachDownloadRange<false>(begin, end - begin, [&](uint64_t address, uint64_t bytes) noexcept {
		if (at < address) clean.emplace_back(at, address);
		at = std::max(at, address + bytes);
	});
	if (at < end) clean.emplace_back(at, end);
	for (const auto& [b, e]: clean) m_memory_tracker.SetUnprotected(b, e - b);
}

void BufferCache::RestoreLazy(uint64_t begin, uint64_t end) {
	if (m_lazy_ranges.Empty()) return;
	m_lazy_ranges.ForEachInRange(begin, end - begin, [&](uint64_t first, uint64_t last) { SetUnprotectedClean(first, last); });
}

void BufferCache::ProtectWrittenFromBits(const uint32_t* words, uint64_t first_word, uint64_t count) {
	for (uint64_t i = 0; i < count; ++i) {
		uint32_t bits = words[i];
		while (bits != 0u) {
			const auto bit   = static_cast<uint32_t>(std::countr_zero(bits));
			const auto run   = static_cast<uint32_t>(std::countr_one(bits >> bit));
			const auto first = ((first_word + i) << 5u) + bit;
			m_memory_tracker.ProtectWritten(first << 12u, uint64_t {run} << 12u);
			g_diag_lazy.written_pages += run;
			bits = run + bit >= 32u ? 0u : bits & ~(((1u << run) - 1u) << bit);
		}
	}
}

uint64_t BufferCache::RecordLazyScan() {
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return 0;
	LazyScanSlot* slot = nullptr;
	uint64_t      index = 0;
	for (; index < m_lazy_slots.size(); ++index) {
		if (!m_lazy_slots[index]->busy) {
			slot = m_lazy_slots[index].get();
			break;
		}
	}
	constexpr uint64_t StagingSize = uint64_t {1} << 20u; // bitmap bytes: 32 GiB of guest pages
	if (slot == nullptr) {
		m_lazy_slots.push_back(std::make_unique<LazyScanSlot>());
		slot          = m_lazy_slots.back().get();
		slot->staging = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0,
		                                         vk::BufferUsageFlagBits::eTransferDst, StagingSize);
	}
	slot->words.clear();
	std::vector<vk::BufferCopy> copies;
	uint64_t                    at = 0;
	m_lazy_pending.ForEach([&](uint64_t begin, uint64_t end) {
		const auto first = (begin >> 12u) >> 5u;
		const auto last  = ((end - 1u) >> 12u) >> 5u;
		const auto count = last - first + 1u;
		if (at + count * 4u > StagingSize) return; // stays pending for the synchronous scan below
		copies.push_back({first * 4u, at, count * 4u});
		slot->words.emplace_back(first, count);
		at += count * 4u;
	});
	const bool complete = at != 0u && slot->words.size() == copies.size();
	m_lazy_pending      = {};
	if (copies.empty()) return 0;
	(void)complete;
	// The scan reads the write-tracking bits of what was written: whatever wrote them must be done.
	const CommandBufferPlainScope overlap_scope;
	const DiagGpuScope            gpu_scope(m_scheduler, "write-tracking scan");
	OverlapNoteReadsEverything();
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto        native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1, &before,
	                       0, nullptr, 0, nullptr);
	native.copyBuffer(m_write_track->Handle(), slot->staging->Handle(), static_cast<uint32_t>(copies.size()), copies.data());
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 1, &after, 0,
	                       nullptr, 0, nullptr);
	m_scheduler.RequestHostReadBarrier();
	slot->busy = true;
	slot->generation++;
	g_diag_lazy.scans++;
	g_diag_lazy.words += at / 4u;
	return (slot->generation << 16u) | (index + 1u);
}

void BufferCache::PublishLazyScan(uint64_t id) {
	if (id == 0) return;
	const auto index = (id & 0xffffu) - 1u;
	if (index >= m_lazy_slots.size()) return;
	auto& slot = *m_lazy_slots[index];
	if (!slot.busy || slot.generation != (id >> 16u)) return;
	slot.busy = false;
	uint64_t total = 0;
	for (const auto& [first, count]: slot.words) total += count * 4u;
	slot.staging->Invalidate(0, total);
	const auto* words = reinterpret_cast<const uint32_t*>(slot.staging->Mapped().data());
	uint64_t    at    = 0;
	for (const auto& [first, count]: slot.words) {
		ProtectWrittenFromBits(words + at, first, count);
		at += count;
	}
}

void BufferCache::LazyScanNow() {
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return;
	m_scheduler.Wait(m_scheduler.CurrentTick());
	g_diag_lazy.sync_scans++;
	m_lazy_pending.ForEach([&](uint64_t begin, uint64_t end) {
		const auto first = (begin >> 12u) >> 5u;
		const auto count = (((end - 1u) >> 12u) >> 5u) - first + 1u;
		std::vector<uint32_t> words(count);
		m_write_track->Invalidate(first * 4u, count * 4u);
		std::memcpy(words.data(), m_write_track->Mapped().data() + first * 4u, count * 4u);
		ProtectWrittenFromBits(words.data(), first, count);
	});
	m_lazy_pending = {};
}

namespace {
// Thread split, stage 3c (run-time switch: file C:/Dev/kyty_threadsplit_pause_dl, with kyty_threadsplit_pause):
// a sync download for a GAME FAULT (it runs between two packets, where its thread keeps no other state)
// hands the renderer to the other guest queue thread while the GPU copies. From the moment the copy is
// recorded the window is clean in the cache's books, but its bytes reach guest memory only when the
// waiting thread publishes them, which it does without the renderer. Until then the other thread keeps
// off the window: whatever asks about its bytes waits for the publish (it waits holding the renderer,
// which the publisher does not need).
struct DownloadWindow {
	std::atomic<uint64_t> begin {0}, end {0}; // end != 0: a download is waiting
};
std::array<DownloadWindow, 2> g_download_windows; // by g_gpu_thread_role
// Published, but its thread has not got the renderer back to settle the pages: whoever meets the window
// first settles it (the bytes are there; only the tracker still calls the pages GPU-written).
std::array<DownloadWindow, 2> g_download_settle;
// The same for a walker window batch that handed the renderer over for its wait (two execution lanes; run-time file
// C:/Dev/kyty_exec2_batchpause): every window of the batch. Written by the batch's lane - the entries, then the count -
// before it gives up the renderer; read by the other lane while it holds the renderer.
struct DownloadWindowSet {
	static constexpr uint32_t Max = 130; // the walk's own window + the batch's (MaxWindows)
	std::atomic<uint32_t>                  count {0};
	std::array<std::atomic<uint64_t>, Max> begin {}, end {};
	[[nodiscard]] bool Covers(uint64_t vaddr, uint64_t size) const {
		const auto n = count.load(std::memory_order_acquire);
		for (uint32_t i = 0; i < n; ++i) {
			if (begin[i].load(std::memory_order_relaxed) < vaddr + size && vaddr < end[i].load(std::memory_order_relaxed)) return true;
		}
		return false;
	}
};
std::array<DownloadWindowSet, 2> g_batch_windows; // waiting: the other lane keeps off
std::array<DownloadWindowSet, 2> g_batch_settle;  // published, not settled (an entry's end is 0 once somebody settled it)
std::atomic<uint64_t>            g_diag_batch_handed {0}, g_diag_batch_handed_ns {0}, g_diag_batch_settled_by_other {0};
thread_local bool             t_fault_command   = false; // the running ReadMemory serves another thread's fault
// The running ReadMemory serves this thread's own resource walk (a draw or dispatch is being prepared: its
// programs are looked up before it binds or records anything of its own).
thread_local bool             t_walker_download = false;
bool WalkPauseOn() {
	static int64_t checked = 0; // read and written with the renderer
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = GpuLanesHandOver() || std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_walk");
	}
	return on;
}
thread_local bool             t_download_handed = false; // the last sync download handed the renderer over
thread_local bool             t_no_handover     = false; // this fault is being handled again: keep the renderer
std::atomic<uint64_t>         g_diag_dl_again {0}, g_diag_dl_walker {0}, g_diag_dl_fault {0};
std::atomic<uint64_t>         g_diag_dl_handed {0}, g_diag_dl_handed_ns {0}, g_diag_dl_window_waits {0}, g_diag_dl_window_wait_ns {0};

// Pipelined GPU (one execution thread): a sync download for a GAME FAULT runs between two operations. While the
// GPU copies, the execution thread goes on with the operations that follow instead of waiting, under the rules
// of stage 3c above: the window is clean in the cache's books from the moment the copy is recorded, its bytes
// reach guest memory at the publish, and whatever asks about its bytes before that has them published first
// (WaitOtherDownload: here the asker itself waits for the copy and publishes). The fault's thread waits as
// before. Run-time switch: the file C:/Dev/kyty_faultnest_off.
struct NestedDownload {
	bool                         active    = false; // operations are being executed inside a fault's download
	bool                         published = false;
	uint64_t                     begin = 0, end = 0;
	const std::function<void()>* complete = nullptr; // waits for the copy and publishes
};
NestedDownload g_nested_download; // execution thread only
struct NestedSettle {
	uint64_t begin = 0, end = 0; // published inside the nested operations, pages not settled yet
} g_nested_settle;
thread_local bool     t_nest_allowed = false; // the running sync download is a game fault's own (ReadMemory)
std::atomic<uint64_t> g_diag_nest_downloads {0}, g_diag_nest_early {0}, g_diag_nest_ns {0}, g_diag_nest_again {0},
    g_diag_nest_kept {0};
// Pages the game writes and the GPU keeps writing: an operation executed inside such a fault's download wrote
// the page again, so it had to be downloaded a second time (see ReadMemory). Their next faults wait as before.
struct NestRedoPage {
	uint64_t page  = 0;
	uint32_t skips = 0;
};
std::array<NestRedoPage, 256> g_nest_redo_pages {}; // execution thread only
constexpr uint32_t            NestRedoSkips = 64;
bool NestRedoKnown(uint64_t vaddr) {
	auto& entry = g_nest_redo_pages[(vaddr >> 14u) & 255u];
	if (entry.page != (vaddr >> 14u) || entry.skips == 0u) return false;
	--entry.skips;
	return true;
}
void NestRedoNote(uint64_t vaddr) {
	g_nest_redo_pages[(vaddr >> 14u) & 255u] = {vaddr >> 14u, NestRedoSkips};
}

bool FaultNestOn() {
	static int64_t checked = 0; // execution thread
	static bool    on      = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = !std::filesystem::exists("C:/Dev/kyty_faultnest_off");
	}
	return on;
}

// [diag] "bytes the GPU actually changed" per sync download (see the publish in DownloadBufferMemory).
bool DiagDownloadDiffOn() {
	static std::atomic<int64_t> checked {0};
	static std::atomic<bool>    on {false};
	const auto now = Common::CoarseNowNs();
	if (auto last = checked.load(std::memory_order_relaxed);
	    now - last > 2'000'000'000ll && checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
		std::error_code ec;
		on.store(std::filesystem::exists("C:/Dev/kyty_diag_downloads", ec), std::memory_order_relaxed);
	}
	return on.load(std::memory_order_relaxed);
}

bool DownloadPauseOn() {
	static int64_t checked = 0; // read and written with the renderer
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = GpuLanesHandOver() || std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_dl");
	}
	return on;
}
// Two execution lanes: the walker window batch stays on and hands the renderer over for its wait.
bool BatchPauseOn() {
	static int64_t checked = 0; // read and written with the renderer
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = GpuExecStreams() && std::filesystem::exists("C:/Dev/kyty_exec2_batchpause");
	}
	return on;
}

// The other guest queue thread's waiting download covers part of the range?
bool OtherDownloadCovers(uint64_t vaddr, uint64_t size) {
	if (g_batch_windows[1u - g_gpu_thread_role].Covers(vaddr, size)) return true;
	const auto& window = g_download_windows[1u - g_gpu_thread_role];
	const auto  end    = window.end.load(std::memory_order_acquire);
	return end != 0u && window.begin.load(std::memory_order_acquire) < vaddr + size && vaddr < end;
}

// Until its bytes are in guest memory.
void WaitOtherDownload(uint64_t vaddr, uint64_t size) {
	if (g_nested_download.active && GuestGpu::IsGpuThread() && !g_nested_download.published &&
	    g_nested_download.begin < vaddr + size && vaddr < g_nested_download.end) {
		// An operation executed inside a fault's download asks about its window: the bytes first.
		(*g_nested_download.complete)();
		g_diag_nest_early.fetch_add(1, std::memory_order_relaxed);
	}
	if (g_download_windows[1u - g_gpu_thread_role].end.load(std::memory_order_relaxed) == 0u &&
	    g_batch_windows[1u - g_gpu_thread_role].count.load(std::memory_order_relaxed) == 0u)
		return;
	if (!GuestGpu::IsGpuThread() || RendererPaused() || !OtherDownloadCovers(vaddr, size)) return;
	const auto start = std::chrono::steady_clock::now();
	SplitMark(g_gpu_thread_role, 5u);
	for (uint32_t spin = 0; OtherDownloadCovers(vaddr, size); ++spin) {
		if (spin < 2000u) {
			_mm_pause();
		} else {
			std::this_thread::yield();
		}
	}
	SplitMark(g_gpu_thread_role, 0u);
	g_diag_dl_window_waits.fetch_add(1, std::memory_order_relaxed);
	g_diag_dl_window_wait_ns.fetch_add(
	    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
	    std::memory_order_relaxed);
}
} // namespace

// [diag] For the stall report.
void DiagDownloadWindowsReport() {
	for (uint32_t thread = 0; thread < 2u; ++thread) {
		std::fprintf(stderr, "[stall]   thread %u: download window 0x%llx..0x%llx, published and not settled 0x%llx..0x%llx\n", thread,
		             static_cast<unsigned long long>(g_download_windows[thread].begin.load()),
		             static_cast<unsigned long long>(g_download_windows[thread].end.load()),
		             static_cast<unsigned long long>(g_download_settle[thread].begin.load()),
		             static_cast<unsigned long long>(g_download_settle[thread].end.load()));
	}
}

void BufferCache::SettleDownloaded(uint64_t start, uint64_t end) {
	if (!m_gpu_modified_ranges.Intersects(start, end - start)) {
		DiagNoteUnmark(start, end - start, 1u, m_scheduler.CurrentTick());
		m_memory_tracker.UnmarkRegionAsGpuModified(start, end - start);
		RestoreLazy(start, end);
		return;
	}
	// GPU writes were recorded into the window since the download: only the pages between them.
	uint64_t   at     = start;
	const auto settle = [&](uint64_t first, uint64_t last) {
		first = Common::AlignUp(first, uint64_t {4096});
		last  = Common::AlignDown(last, uint64_t {4096});
		if (first >= last) return;
		DiagNoteUnmark(first, last - first, 2u, m_scheduler.CurrentTick());
		m_memory_tracker.UnmarkRegionAsGpuModified(first, last - first);
		RestoreLazy(first, last);
	};
	m_gpu_modified_ranges.ForEachInRange(start, end - start, [&](uint64_t first, uint64_t last) {
		settle(at, first);
		at = std::max(at, last);
	});
	settle(at, end);
}

void BufferCache::SettleOtherDownload(uint64_t vaddr, uint64_t size) {
	if (!GuestGpu::IsGpuThread() || RendererPaused()) return;
	if (g_nested_settle.end != 0u && g_nested_settle.begin < vaddr + size && vaddr < g_nested_settle.end)
		SettleDownloaded(g_nested_settle.begin, g_nested_settle.end);
	if (auto& set = g_batch_settle[1u - g_gpu_thread_role]; set.count.load(std::memory_order_acquire) != 0u) {
		const auto n = set.count.load(std::memory_order_acquire);
		for (uint32_t i = 0; i < n; ++i) {
			const auto window_begin = set.begin[i].load(std::memory_order_relaxed);
			const auto window_end   = set.end[i].load(std::memory_order_relaxed);
			if (window_end == 0u || window_begin >= vaddr + size || vaddr >= window_end) continue;
			if (set.end[i].exchange(0u, std::memory_order_acq_rel) == 0u) continue;
			SettleDownloaded(window_begin, window_end);
			g_diag_batch_settled_by_other.fetch_add(1, std::memory_order_relaxed);
		}
	}
	const auto& pending = g_download_settle[1u - g_gpu_thread_role];
	const auto  end     = pending.end.load(std::memory_order_acquire);
	if (end == 0u) return;
	const auto begin = pending.begin.load(std::memory_order_acquire);
	if (begin < vaddr + size && vaddr < end) SettleDownloaded(begin, end);
}

bool BufferCache::TryFastReadFault(uint64_t vaddr, uint64_t size) {
	auto& diag_no = g_diag_fault_latency.fast_no;
	if (m_fast_fault_blocked != 0 || m_write_track == nullptr || WriteTrackOff() || TrackedReadbackEnabled()) {
		diag_no[0]++;
		return false;
	}
	if (!m_memory_tracker.IsRegionGpuModified(vaddr, size)) {
		g_diag_fault_latency.fast_done++;
		return true; // settled meanwhile
	}
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner == nullptr || !*owner) {
		diag_no[1]++;
		return false;
	}
	const auto& buffer = m_slot_buffers[*owner];
	if (!buffer.IsInBounds(vaddr, size) || buffer.shared || buffer.sparse) {
		diag_no[1]++;
		return false;
	}
	const auto start = std::max(Common::AlignDown(vaddr, DownloadWindowSize), buffer.CpuAddress());
	const auto end   = std::min(std::max(start + DownloadWindowSize, vaddr + size), buffer.CpuAddress() + buffer.Size());
	if (end > ShaderRecompiler::WriteTrackCoverage) {
		diag_no[1]++;
		return false;
	}
	for (size_t thread = 0; thread < 2u; ++thread) {
		if (m_download_guard_begin[thread] < end && start < m_download_guard_end[thread]) {
			diag_no[2]++;
			return false;
		}
	}
	// Nor the window of a fault's download inside which operations are being executed.
	if (g_nested_download.active && g_nested_download.begin < end && start < g_nested_download.end) {
		diag_no[2]++;
		return false;
	}
	// Nor a window of a walker batch whose lane handed the renderer over (either lane's).
	for (const auto& set: g_batch_windows) {
		if (set.Covers(start, end - start)) {
			diag_no[2]++;
			return false;
		}
	}
	// Nor the window of a download whose thread handed the renderer over (either thread's).
	for (const auto& window: g_download_windows) {
		if (const auto window_end = window.end.load(std::memory_order_acquire);
		    window_end != 0u && window.begin.load(std::memory_order_acquire) < end && start < window_end) {
			diag_no[2]++;
			return false;
		}
	}
	// Every tracked writer of the window finished, as DownloadBufferMemory requires to trust the bits.
	constexpr uint64_t word_bytes = uint64_t {32} << 12u;
	const auto         begin_w    = Common::AlignDown(start, word_bytes);
	const auto         end_w      = Common::AlignUp(end, word_bytes);
	const auto         newest     = NewestLargeMark(begin_w, end_w);
	if (newest == 0u || newest >= m_scheduler.CurrentTick() || !m_scheduler.IsFree(newest)) {
		diag_no[3]++;
		return false;
	}
	std::vector<uint32_t> bits((end_w - begin_w) >> 17u);
	m_write_track->Invalidate(begin_w >> 17u << 2u, bits.size() * sizeof(uint32_t));
	std::memcpy(bits.data(), m_write_track->Mapped().data() + (begin_w >> 17u << 2u), bits.size() * sizeof(uint32_t));
	const auto first_page = begin_w >> 12u;
	// Nothing to copy: every GPU-written byte is tracked and its page's bit is clear.
	bool needs_copy = false;
	m_memory_tracker.ForEachDownloadRange<false>(start, end - start, [&](uint64_t address, uint64_t bytes) noexcept {
		m_gpu_modified_ranges.ForEachInRange(address, bytes, [&](uint64_t first, uint64_t last) {
			for (uint64_t at = first; at < last && !needs_copy;) {
				const auto page     = at >> 12u;
				const auto page_end = std::min(last, (page + 1u) << 12u);
				const auto local    = page - first_page;
				const bool written  = (bits[local >> 5u] >> (local & 31u) & 1u) != 0u;
				needs_copy          = written || !m_tracked_ranges.Contains(at, page_end - at);
				at                  = page_end;
			}
		});
	});
	if (needs_copy) {
		g_diag_fault_latency.fast_rejected++;
		diag_no[4]++;
		return false;
	}
	m_memory_tracker.ForEachDownloadRange<false>(start, end - start, [&](uint64_t address, uint64_t bytes) noexcept {
		DiagEventNote('S', address, address + bytes, m_scheduler.CurrentTick(), 1u);
		m_gpu_modified_ranges.Subtract(address, bytes);
		ForgetKnownDwords(address, bytes);
		m_tracked_ranges.Subtract(address, bytes);
		ForgetColorMetadataChecks(address, bytes);
	});
	DiagNoteUnmark(start, end - start, 3u, m_scheduler.CurrentTick());
	m_memory_tracker.UnmarkRegionAsGpuModified(start, end - start);
	RestoreLazy(start, end);
	g_diag_fault_latency.fast_done++;
	return true;
}

void BufferCache::NoteHeapReadFault(Buffer& buffer, uint64_t vaddr) {
	constexpr uint32_t Threshold     = 2;    // read faults before a granule moves
	constexpr uint64_t MaximumShared = 8192; // granules (512 MiB at 64 KiB)
	g_diag_sparse.heap_faults++;
	const auto granule = buffer.Offset(vaddr) / buffer.GranuleSize();
	if (buffer.IsGranuleShared(buffer.Offset(vaddr))) return;
	if (++m_granule_faults[granule] != Threshold) return;
	if (m_shared_granules + m_pending_share.size() >= MaximumShared) return;
	m_pending_share.push_back(granule);
	g_diag_sparse.queued++;
}

void BufferCache::MigrateSharedGranules() {
	if (m_pending_share.empty()) return;
	const auto now = std::chrono::steady_clock::now();
	if (now - m_last_migration < std::chrono::milliseconds(250)) return;
	m_last_migration = now;
	Buffer* heap     = nullptr;
	for (const auto& [vaddr, id]: m_buffers) {
		if (m_slot_buffers[id].sparse) {
			heap = &m_slot_buffers[id];
			break;
		}
	}
	if (heap == nullptr) {
		m_pending_share.clear();
		return;
	}
	auto pending = std::move(m_pending_share);
	m_pending_share.clear();
	std::ranges::sort(pending);
	pending.erase(std::unique(pending.begin(), pending.end()), pending.end());
	const auto granule = heap->GranuleSize();
	// GPU idle, VRAM data of GPU-written pages in guest RAM, then the rebind.
	m_scheduler.Wait(m_scheduler.CurrentTick());
	for (const auto g: pending) {
		const auto vaddr = heap->CpuAddress() + g * granule;
		if (m_memory_tracker.IsRegionGpuModified(vaddr, granule) && DownloadBufferMemory<false>(*heap, vaddr, granule)) {
			DiagNoteUnmark(vaddr, granule, 4u, m_scheduler.CurrentTick());
			m_memory_tracker.UnmarkRegionAsGpuModified(vaddr, granule);
		}
	}
	m_scheduler.Wait(m_scheduler.CurrentTick());
	if (!heap->BindGranulesShared(pending)) return;
	for (const auto g: pending) m_memory_tracker.SetUnprotected(heap->CpuAddress() + g * granule, granule);
	m_shared_granules += pending.size();
	g_diag_sparse.migrated += pending.size();
	g_diag_sparse.migrations++;
	g_diag_sparse.migration_ms +=
	    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count();
}

uint64_t BufferCache::RecordTrackedCollect() {
	constexpr auto HotLifetime = std::chrono::seconds(10);
	MigrateSharedGranules();
	if (!TrackedReadbackEnabled()) {
		if (!m_hot_pages.empty()) ExpireHot(); // switched off at run time
		m_collect_ranges = {};
		return 0;
	}
	if (std::chrono::steady_clock::now() - m_hot_epoch > HotLifetime) ExpireHot();
	if (m_collect_ranges.Empty() || m_write_track == nullptr) return 0;
	if (m_hot_pages.empty()) {
		m_collect_ranges = {};
		return 0;
	}
	auto& slot = m_collect_slots[m_collect_next % CollectSlots];
	if (slot.busy) {
		g_diag_collect.no_slot++;
		return 0; // the ranges stay queued for the next label
	}
	// The hot pages written by the bindings since the last collection: clean ones only (a GPU-dirty
	// page downloads on its fault; a CPU-dirty one was written after its binding uploaded it).
	struct Entry {
		uint64_t source;
		uint32_t page, pad;
	};
	std::vector<Entry> entries;
	slot.pages.clear();
	m_collect_ranges.ForEach([&](uint64_t begin, uint64_t end) {
		auto it = m_hot_pages.lower_bound(begin >> 12u);
		if (it == m_hot_pages.end() || (*it << 12u) >= end) return;
		const auto id = FindBuffer(begin, end - begin);
		if (IsBufferInvalid(id)) return;
		const auto& buffer = m_slot_buffers[id];
		for (; it != m_hot_pages.end() && (*it << 12u) < end; ++it) {
			const auto address = *it << 12u;
			if (address < buffer.CpuAddress() || address + 4096u > buffer.CpuAddress() + buffer.Size()) continue;
			if (m_memory_tracker.IsRegionGpuModified(address, 4096u) ||
			    m_memory_tracker.IsRegionCpuModified(address, 4096u))
				continue;
			entries.push_back({buffer.BufferDeviceAddress() + (address - buffer.CpuAddress()),
			                   static_cast<uint32_t>(*it), 0u});
			slot.pages.push_back(*it);
		}
	});
	m_collect_ranges = {};
	if (entries.empty()) return 0;
	m_collect_next++;
	if (m_collect_pipeline == nullptr) {
		const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0, 48u};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(m_graphics.device.createPipelineLayout(&layout_info, nullptr, &m_collect_layout),
		                     "create tracked-collect pipeline layout");
		m_collect_pipeline = CreateComputePipeline(m_graphics.device, GPU_TRACKED_COLLECT_SPV, m_collect_layout,
		                                           "create tracked-collect pipeline");
	}
	if (slot.staging == nullptr) {
		const auto flags = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress |
		                   vk::BufferUsageFlagBits::eTransferDst;
		slot.staging = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0, flags,
		                                        uint64_t {CollectCapacity} * 4096u);
		slot.flags   = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0, flags,
		                                        uint64_t {CollectCapacity} * 4u);
		slot.entries = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Stream, 0, flags,
		                                        uint64_t {CollectCapacity} * sizeof(Entry));
	}
	std::memcpy(slot.entries->Mapped().data(), entries.data(), entries.size() * sizeof(Entry));
	slot.entries->Flush(0, entries.size() * sizeof(Entry));

	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto        native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eTransferWrite;
	before.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eComputeShader, {}, 1,
	                       &before, 0, nullptr, 0, nullptr);
	native.bindPipeline(vk::PipelineBindPoint::eCompute, m_collect_pipeline);
	struct {
		uint64_t bitmap, entries, staging, flags;
		uint32_t count, pad0, pad1, pad2;
	} parameters {m_write_track->BufferDeviceAddress(), slot.entries->BufferDeviceAddress(),
	              slot.staging->BufferDeviceAddress(), slot.flags->BufferDeviceAddress(),
	              static_cast<uint32_t>(entries.size()), 0u, 0u, 0u};
	native.pushConstants(m_collect_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(parameters), &parameters);
	native.dispatch(static_cast<uint32_t>(entries.size()), 1, 1);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead | vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                       vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eAllCommands, {}, 1, &after, 0,
	                       nullptr, 0, nullptr);
	m_scheduler.RequestHostReadBarrier();
	slot.busy = true;
	slot.tick = m_scheduler.CurrentTick();
	slot.generation++;
	g_diag_collect.collects++;
	g_diag_collect.entries += entries.size();
	return (slot.generation << 8u) | ((m_collect_next - 1u) % CollectSlots) | 0x80u;
}

void BufferCache::PublishTrackedCollect(uint64_t id) {
	if (id == 0) return;
	auto& slot = m_collect_slots[(id & 0x7fu) % CollectSlots];
	if (!slot.busy || slot.generation != (id >> 8u)) return; // published already
	slot.busy        = false;
	const auto count = slot.pages.size();
	slot.flags->Invalidate(0, count * 4u);
	slot.staging->Invalidate(0, count * 4096u);
	const auto* copied = reinterpret_cast<const uint32_t*>(slot.flags->Mapped().data());
	const auto* pages  = slot.staging->Mapped().data();
	for (size_t i = 0; i < count; ++i) {
		if (copied[i] == 0u) continue;
		const auto address = slot.pages[i] << 12u;
		// A GPU-dirty page downloads whole on its fault; a CPU-dirty one holds newer data.
		if (m_memory_tracker.IsRegionGpuModified(address, 4096u) || m_memory_tracker.IsRegionCpuModified(address, 4096u)) {
			// Its bit is cleared: a GPU-dirty page's next download must not skip it as unwritten.
			if (m_memory_tracker.IsRegionGpuModified(address, 4096u)) m_force_download.insert(slot.pages[i]);
			g_diag_collect.skipped++;
			continue;
		}
		if (Libs::LibKernel::Memory::TryWriteBacking(address, pages + i * 4096u, 4096u)) g_diag_collect.pages++;
	}
}

void BufferCache::PublishPendingCollects() {
	// In slot order, which is submission order.
	for (uint32_t i = 0; i < CollectSlots; ++i) {
		auto& slot = m_collect_slots[(m_collect_next + i) % CollectSlots];
		if (!slot.busy) continue;
		m_scheduler.Wait(slot.tick);
		PublishTrackedCollect((slot.generation << 8u) | ((m_collect_next + i) % CollectSlots) | 0x80u);
	}
}

// A read of, or a game write to, hot pages: guest memory first takes the GPU writes the collector
// has not published yet.
void BufferCache::DownloadTrackedNow(uint64_t vaddr, uint64_t size) {
	const auto begin = Common::AlignDown(vaddr, uint64_t {4096});
	const auto end   = Common::AlignUp(vaddr + size, uint64_t {4096});
	if (m_write_track == nullptr || end > ShaderRecompiler::WriteTrackCoverage ||
	    !m_memory_tracker.IsHot(begin, end - begin))
		return;
	struct SyncTimer {
		double& ms;
		std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		~SyncTimer() { ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
	};
	const bool pending = HotWritePending(begin, end);
	SyncTimer  timer {pending ? g_diag_collect.sync_ms : g_diag_collect.sync_skipped_ms};
	if (!pending) {
		// No binding wrote these pages since the last collection: at most a collection in flight
		// holds their newest GPU data.
		g_diag_collect.sync_skipped++;
		const auto first = begin >> 12u, last = (end - 1u) >> 12u;
		for (uint32_t i = 0; i < CollectSlots; ++i) { // in slot order, which is submission order
			const auto index = (m_collect_next + i) % CollectSlots;
			auto&      slot  = m_collect_slots[index];
			if (!slot.busy) continue;
			const auto it = std::ranges::lower_bound(slot.pages, first);
			if (it == slot.pages.end() || *it > last) continue;
			m_scheduler.Wait(slot.tick);
			PublishTrackedCollect((slot.generation << 8u) | index | 0x80u);
		}
		return;
	}
	g_diag_collect.sync_downloads++;
	PublishPendingCollects();
	const auto newest = NewestLargeMark(Common::AlignDown(begin, uint64_t {32} << 12u),
	                                    Common::AlignUp(end, uint64_t {32} << 12u));
	if (newest == 0) return;
	m_scheduler.Wait(std::min(newest, m_scheduler.CurrentTick()));
	const auto  first_page = begin >> 12u;
	const auto  last_page  = (end - 1u) >> 12u;
	const auto  word_begin = first_page >> 5u;
	const auto  word_count = (last_page >> 5u) - word_begin + 1u;
	std::vector<uint32_t> words(word_count);
	m_write_track->Invalidate(word_begin * 4u, word_count * 4u);
	std::memcpy(words.data(), m_write_track->Mapped().data() + word_begin * 4u, word_count * 4u);
	std::vector<uint64_t> pages;
	for (auto page = first_page; page <= last_page; ++page) {
		auto&      word    = words[(page >> 5u) - word_begin];
		const auto address = page << 12u;
		if ((word >> (page & 31u) & 1u) == 0u || !m_memory_tracker.IsHot(address, 4096u) ||
		    m_memory_tracker.IsRegionGpuModified(address, 4096u) || m_memory_tracker.IsRegionCpuModified(address, 4096u))
			continue;
		pages.push_back(page);
		word &= ~(1u << (page & 31u));
	}
	if (pages.empty()) return;
	auto  download = m_download_buffer.MapDownload(pages.size() * 4096u, 64);
	auto& command  = m_scheduler.Current();
	command.EndRendering();
	const auto        native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, 1, &before,
	                       0, nullptr, 0, nullptr);
	for (size_t i = 0; i < pages.size(); ++i) {
		const auto id = FindBuffer(pages[i] << 12u, 4096u);
		if (IsBufferInvalid(id)) continue;
		const auto&          buffer = m_slot_buffers[id];
		const vk::BufferCopy copy {buffer.Offset(pages[i] << 12u), download.offset + i * 4096u, 4096u};
		native.copyBuffer(buffer.Handle(), download.buffer->Handle(), 1, &copy);
	}
	native.updateBuffer(m_write_track->Handle(), word_begin * 4u, word_count * 4u, words.data());
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead | vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eAllCommands, {}, 1, &after, 0,
	                       nullptr, 0, nullptr);
	m_scheduler.Wait(m_scheduler.CurrentTick());
	download.buffer->Invalidate(download.offset, pages.size() * 4096u);
	for (size_t i = 0; i < pages.size(); ++i)
		(void)Libs::LibKernel::Memory::TryWriteBacking(pages[i] << 12u, download.mapped + i * 4096u, 4096u);
	g_diag_collect.sync_pages += pages.size();
}

void BufferCache::PublishReadback(uint64_t id) {
	const auto found = m_readback_batches.find(id);
	if (found == m_readback_batches.end()) return;
	auto batch = std::move(found->second);
	m_readback_batches.erase(found);
	m_readback_tail = std::max(m_readback_tail, batch.end);
	if (batch.seq < m_seq_floor) return;
	const auto* staging = m_readback_staging->Mapped().data();
	m_readback_staging->Invalidate(0, m_readback_staging->Size());
	std::vector<uint64_t> touched_pages;
	for (const auto& copy: batch.copies) {
		const auto end = copy.vaddr + copy.size;
		// A write marked after the copy holds newer data than the staging bytes.
		if (NewestWriteSeq(copy.vaddr, end) > batch.seq) {
			g_diag_readback.skipped_newer++;
			DiagEventNote('K', copy.vaddr, end, m_scheduler.CurrentTick(), static_cast<uint32_t>(batch.seq));
			continue;
		}
		std::vector<std::pair<uint64_t, uint64_t>> dirty;
		m_gpu_modified_ranges.ForEachInRange(copy.vaddr, copy.size,
		                                     [&](uint64_t b, uint64_t e) { dirty.emplace_back(b, e); });
		for (const auto& [b, e]: dirty) {
			if (!Libs::LibKernel::Memory::TryWriteBacking(b, staging + copy.offset + (b - copy.vaddr), e - b)) continue;
			DiagEventNote('P', b, e, m_scheduler.CurrentTick(), static_cast<uint32_t>(batch.seq));
			m_gpu_modified_ranges.Subtract(b, e - b);
			ForgetKnownDwords(b, e - b);
			m_tracked_ranges.Subtract(b, e - b);
			g_diag_readback.published_bytes += e - b;
			for (uint64_t page = b >> CACHING_PAGEBITS; page <= (e - 1u) >> CACHING_PAGEBITS; ++page)
				touched_pages.push_back(page);
		}
	}
	// A tracker page is clean once none of its bytes are GPU-written any more.
	for (const auto page: touched_pages) {
		const auto vaddr = page << CACHING_PAGEBITS;
		if (!m_gpu_modified_ranges.Intersects(vaddr, CACHING_PAGESIZE) &&
		    m_memory_tracker.IsRegionGpuModified(vaddr, CACHING_PAGESIZE) &&
		    !WalkerBatchHolds(vaddr, CACHING_PAGESIZE)) { // (its bytes are not published yet; settled after that)
			DiagNoteUnmark(vaddr, CACHING_PAGESIZE, 5u, m_scheduler.CurrentTick());
			m_memory_tracker.UnmarkRegionAsGpuModified(vaddr, CACHING_PAGESIZE);
			g_diag_readback.released_pages++;
		}
	}
}

void BufferCache::NoteReadbackWanted(uint64_t vaddr, uint64_t size) {
	constexpr int64_t Base     = 30'000'000'000ll;
	constexpr uint8_t MaxLevel = 5;
	if (size == 0u) return;
	if (m_readback_wanted.size() > (size_t {1} << 20u)) m_readback_wanted.clear();
	const auto now = Common::CoarseNowNs();
	for (uint64_t chunk = vaddr >> ReadbackChunkBits; chunk <= (vaddr + size - 1u) >> ReadbackChunkBits; ++chunk) {
		const auto [found, fresh] = m_readback_wanted.try_emplace(chunk);
		auto&      wanted         = found->second;
		if (fresh) {
			g_diag_readback.lazy_learned++;
		} else if (wanted.until <= now) {
			// It lapsed and is met again: it is read at longer intervals than its time was, so the time doubles.
			wanted.level = static_cast<uint8_t>(std::min<uint32_t>(wanted.level + 1u, MaxLevel));
			g_diag_readback.lazy_again++;
		}
		wanted.until = std::max(wanted.until, now + (Base << wanted.level));
	}
}

void BufferCache::DiagNoteGpuWrite(uint64_t vaddr, uint64_t size, uint64_t tick) {
	m_unstamped_writes.emplace_back(vaddr, size);
	if (m_unstamped_writes.size() > (1u << 16u)) {
		// A path that never stamps: keep the list bounded (a later tick is the safe direction).
		// Their sequence numbers are lost, so no batch recorded so far may publish.
		m_unstamped_writes.clear();
		m_unstamped_readback.clear();
		m_seq_floor = ++m_write_seq;
	}
	if (size > (1u << 20u)) {
		NoteLargeMark(vaddr, vaddr + size, tick);
		return;
	}
	if (g_diag_page_tick.size() > (1u << 20u)) {
		g_diag_page_tick.clear();
		g_page_tick_cleared = tick; // every dropped entry was written at or before this tick
		g_page_tick_clears++;
	}
	if (g_diag_page_marker.size() > (1u << 20u)) g_diag_page_marker.clear();
	if (g_diag_marking_program == 0xfb3ca6c727da6121ull || g_diag_marking_program == 0x0f28200e45df66dbull) {
		static uint32_t logged = 0;
		if (logged++ < 40u)
			std::fprintf(stderr, "[diag] small writer 0x%016llx marks 0x%llx size %llu tick %llu\n",
			             (unsigned long long)g_diag_marking_program, (unsigned long long)vaddr,
			             (unsigned long long)size, (unsigned long long)tick);
	}
	// The same range written again in the same tick (each material pass of one dispatch binds the
	// dispatch's outputs) leaves every page's tick as it is: ticks only grow, so no other write can
	// have lowered them since. The table below remembers the last ranges noted.
	struct Noted {
		uint64_t vaddr, size, tick, clears;
	};
	static std::array<Noted, 1024> noted {};
	auto& memo = noted[((vaddr ^ (size << 24u)) * 0x9e3779b97f4a7c15ull) >> 54u];
	if (memo.vaddr == vaddr && memo.size == size && memo.tick == tick && memo.clears == g_page_tick_clears) return;
	memo = {vaddr, size, tick, g_page_tick_clears};
	for (uint64_t page = vaddr >> 12u; page <= (vaddr + size - 1u) >> 12u; ++page) {
		g_diag_page_tick[page]   = tick;
		g_diag_page_marker[page] = {g_diag_marking_program, vaddr, size};
	}
}

template <bool async>
bool BufferCache::DownloadBufferMemory(Buffer& buffer, uint64_t vaddr, uint64_t size) {
	// (Lazy readback: this download's request; taken here, so that nothing that runs inside its waits or that it
	// calls meets it. What was left is reported through t_lazy_download.left before any wait.)
	const LazyDownload lazy = t_lazy_download;
	t_lazy_download.active  = false;
	// (Walker window batch: the same for the list this download's publish is to be left in.)
	auto* const defer_publish = t_defer_publish;
	t_defer_publish           = nullptr;
	(void)defer_publish;
	WaitOtherDownload(vaddr, size);
	SettleOtherDownload(vaddr, size);
	const CommandBufferPlainScope overlap_scope; // a copy of a known range, then a wait
	const DiagGpuScope            gpu_scope(m_scheduler, "buffer downloads");
	OverlapNoteCopy(vaddr, size, false);
	if constexpr (!async) t_download_handed = false;
	// Fast faults served inside this download's GPU waits must not touch its range.
	struct Guard {
		BufferCache& cache;
		uint64_t     begin, end;
		uint32_t     thread;
		Guard(BufferCache& c, uint64_t b, uint64_t e)
		    : cache(c), begin(c.m_download_guard_begin[g_gpu_thread_role]), end(c.m_download_guard_end[g_gpu_thread_role]),
		      thread(g_gpu_thread_role) {
			cache.m_download_guard_begin[thread] = b;
			cache.m_download_guard_end[thread]   = e;
		}
		~Guard() {
			cache.m_download_guard_begin[thread] = begin;
			cache.m_download_guard_end[thread]   = end;
		}
	} guard {*this, vaddr, vaddr + size};
	if (buffer.shared) {
		// The GPU wrote guest RAM itself: only its writers must have finished. Writes are marked
		// with the tick of the command buffer that records them (StampWrites).
		g_diag_shared.downloads++;
		if constexpr (!async) {
			uint64_t newest = NewestLargeMark(vaddr, vaddr + size);
			for (uint64_t page = vaddr >> 12u; page <= (vaddr + size - 1u) >> 12u; ++page)
				if (const auto found = g_diag_page_tick.find(page); found != g_diag_page_tick.end())
					newest = std::max(newest, found->second);
			if (newest != 0u && !m_scheduler.IsFree(std::min(newest, m_scheduler.CurrentTick()))) {
				const auto start = std::chrono::steady_clock::now();
				m_scheduler.Wait(std::min(newest, m_scheduler.CurrentTick()));
				g_diag_shared.waits++;
				g_diag_shared.wait_ms +=
				    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			}
		}
		m_memory_tracker.ForEachDownloadRange<false>(vaddr, size, [&](uint64_t address, uint64_t bytes) noexcept {
			DiagEventNote('S', address, address + bytes, m_scheduler.CurrentTick(), 2u);
			m_gpu_modified_ranges.Subtract(address, bytes);
			ForgetKnownDwords(address, bytes);
			m_tracked_ranges.Subtract(address, bytes);
			ForgetColorMetadataChecks(address, bytes);
		});
		return true;
	}
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size     = 0;
	const auto                  buffer_address = buffer.CpuAddress();
	// Write tracking: once every shader that recorded pages in the bitmap words over this window
	// has finished, a tracked page without its bit was not written and needs no download.
	// The bitmap is device memory mapped over PCIe: uncached, so a window's words are copied in
	// once and written back once instead of touched per page.
	uint32_t*             bits = nullptr;
	std::vector<uint32_t> local_bits;
	uint64_t              bits_first_page = 0;
	bool                  bits_changed    = false;
	if constexpr (!async) {
		if (m_write_track != nullptr && vaddr + size <= ShaderRecompiler::WriteTrackCoverage &&
		    m_tracked_ranges.Intersects(vaddr, size)) {
			constexpr uint64_t word_bytes = uint64_t {32} << 12u;
			const auto         begin      = Common::AlignDown(vaddr, word_bytes);
			const auto         end        = Common::AlignUp(vaddr + size, word_bytes);
			const auto         newest     = NewestLargeMark(begin, end);
			g_diag_write_track.windows++;
			if (newest != 0u && newest < m_scheduler.CurrentTick()) {
				const auto wait_start = std::chrono::steady_clock::now();
				if (m_scheduler.IsFree(newest)) g_diag_write_track.waits_done++;
				m_scheduler.Wait(newest);
				g_diag_write_track.wait_ms +=
				    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_start).count();
				m_write_track->Invalidate(begin >> 17u << 2u, (end - begin) >> 17u << 2u);
				local_bits.resize((end - begin) >> 17u);
				std::memcpy(local_bits.data(), m_write_track->Mapped().data() + (begin >> 17u << 2u),
				            local_bits.size() * sizeof(uint32_t));
				bits            = local_bits.data();
				bits_first_page = begin >> 12u;
			} else {
				g_diag_write_track.not_settled++;
			}
		}
	}
	bool filtered = false;
	bool       shared_skipped = false; // sparse heap: GPU-written bytes already in guest RAM
	const auto emit_one = [&](uint64_t start, uint64_t end) {
		DiagEventNote('C', start, end, m_scheduler.CurrentTick(), static_cast<uint32_t>(buffer_address >> 12u)); // [diag] copied
		copies.emplace_back(start - buffer_address, total_size, end - start);
		// Start each packed range on its own 64-byte cache line.
		total_size += Common::AlignUp(end - start, 64);
	};
	const auto emit = [&](uint64_t start, uint64_t end) {
		if (!buffer.sparse || !buffer.AnyGranuleShared(start - buffer_address, end - start)) {
			emit_one(start, end);
			return;
		}
		const auto granule = buffer.GranuleSize();
		for (uint64_t at = start; at < end;) {
			const auto next = std::min(end, Common::AlignDown(at - buffer_address, granule) + granule + buffer_address);
			if (buffer.IsGranuleShared(at - buffer_address)) {
				shared_skipped = true;
				g_diag_sparse.skipped_copies++;
			} else {
				emit_one(at, next);
			}
			at = next;
		}
	};
	m_memory_tracker.ForEachDownloadRange<false>(
	    vaddr, size, [&](uint64_t address, uint64_t bytes) noexcept {
		    m_memory_tracker.ValidateGpuDirtyPages(m_gpu_modified_ranges, address, bytes,
		                                           "buffer download");
		    // Lazy readback: untracked GPU-written bytes in chunks no CPU access asked for, off the pages this access
		    // needs, stay GPU-written (and their pages protected): nothing reads them.
		    std::vector<std::pair<uint64_t, uint64_t>> left;
		    const auto                                 lazy_now = lazy.active ? Common::CoarseNowNs() : 0;
		    const auto leave = [&](uint64_t at, uint64_t next) {
			    if (!lazy.active || (at < lazy.need_end && lazy.need_begin < next)) return false;
			    if (m_tracked_ranges.Intersects(at, next - at)) return false;
			    const auto found = m_readback_wanted.find(at >> ReadbackChunkBits);
			    return found == m_readback_wanted.end() || found->second.until <= lazy_now;
		    };
		    m_gpu_modified_ranges.ForEachInRange(address, bytes, [&](uint64_t range_start, uint64_t range_end) {
			  const auto process = [&](uint64_t start, uint64_t end) {
			    if (bits == nullptr) {
				    emit(start, end);
				    return;
			    }
			    uint64_t run = start; // start of the pending copy
			    for (uint64_t at = start; at < end;) {
				    const auto page      = at >> 12u;
				    const auto page_end  = std::min(end, (page + 1u) << 12u);
				    const auto local     = page - bits_first_page;
				    const bool written   = (bits[local >> 5u] >> (local & 31u) & 1u) != 0u;
				    const bool skip      = !written && m_tracked_ranges.Contains(at, page_end - at) &&
				                      (m_force_download.empty() || !m_force_download.contains(page));
				    if (skip) {
					    DiagEventNote('F', at, page_end, m_scheduler.CurrentTick()); // [diag] not copied: its bit is clear
					    if (run < at) emit(run, at);
					    run      = page_end;
					    filtered = true;
					    g_diag_write_track.filtered_pages++;
				    } else {
					    g_diag_write_track.kept_pages++;
				    }
				    at = page_end;
			    }
			    if (run < end) emit(run, end);
			  };
			  if (!lazy.active) {
				  process(range_start, range_end);
				  return;
			  }
			  // Chunk by chunk; what is not left goes on as one piece, as without the switch.
			  uint64_t run_start = range_start;
			  for (uint64_t at = range_start; at < range_end;) {
				  const auto next = std::min(range_end, ((at >> ReadbackChunkBits) + 1u) << ReadbackChunkBits);
				  if (leave(at, next)) {
					  if (run_start < at) process(run_start, at);
					  run_start = next;
					  if (!left.empty() && left.back().second == at) left.back().second = next;
					  else left.emplace_back(at, next);
					  g_diag_readback.lazy_window_left_bytes += next - at;
				  }
				  at = next;
			  }
			  if (run_start < range_end) process(run_start, range_end);
		    });
		    if (!left.empty()) {
			    // The rest of the run is settled as always; the bits of its pages are cleared below (they tell of
			    // tracked writes only, and those were all handled).
			    t_lazy_download.left = true;
			    g_diag_readback.lazy_windows_left++;
			    if (bits != nullptr) {
				    for (uint64_t page = address >> 12u; page <= (address + bytes - 1u) >> 12u; ++page) {
					    const auto local = page - bits_first_page;
					    bits[local >> 5u] &= ~(1u << (local & 31u));
				    }
				    bits_changed = true;
			    }
			    const auto settle = [&](uint64_t begin, uint64_t stop) {
				    if (begin >= stop) return;
				    DiagEventNote('S', begin, stop, m_scheduler.CurrentTick(), 3u);
				    m_gpu_modified_ranges.Subtract(begin, stop - begin);
				    ForgetKnownDwords(begin, stop - begin);
				    m_tracked_ranges.Subtract(begin, stop - begin);
				    ForgetColorMetadataChecks(begin, stop - begin);
			    };
			    uint64_t at = address;
			    for (const auto& [begin, stop]: left) {
				    settle(at, begin);
				    at = stop;
			    }
			    settle(at, address + bytes);
			    if (!m_force_download.empty())
				    for (uint64_t page = address >> 12u; page <= (address + bytes - 1u) >> 12u; ++page)
					    m_force_download.erase(page);
			    filtered = true; // (the caller settles the window's pages that hold nothing GPU-written any more)
			    return;
		    }
		    if (bits != nullptr) {
			    // Every writer of these pages has finished (newest above), so no shader sets
			    // these bits now; later dispatches are recorded after this returns.
			    for (uint64_t page = address >> 12u; page <= (address + bytes - 1u) >> 12u; ++page) {
				    const auto local = page - bits_first_page;
				    bits[local >> 5u] &= ~(1u << (local & 31u));
			    }
			    bits_changed = true;
		    }
		    DiagEventNote('S', address, address + bytes, m_scheduler.CurrentTick(), 3u);
		    m_gpu_modified_ranges.Subtract(address, bytes);
		    ForgetKnownDwords(address, bytes);
		    m_tracked_ranges.Subtract(address, bytes);
		    if (!m_force_download.empty())
			    for (uint64_t page = address >> 12u; page <= (address + bytes - 1u) >> 12u; ++page)
				    m_force_download.erase(page);
		    ForgetColorMetadataChecks(address, bytes);
	    });
	if (bits != nullptr && bits_changed) {
		// The GPU clears the bits, in order with its own work: a CPU store to the mapping does not
		// reach a copy of the word in the GPU's L2, and a shader that finds its bit still set there
		// would not set it again. Every writer of these words has finished (newest above) and none
		// is recorded in the current command buffer, so the words equal the local copy until then.
		// A read before this update executes sees the old bits and downloads again: conservative.
		const auto offset = bits_first_page >> 5u << 2u;
		auto&      command = m_scheduler.Current();
		command.EndRendering();
		const auto native = command.Handle();
		native.updateBuffer(m_write_track->Handle(), offset, local_bits.size() * sizeof(uint32_t), local_bits.data());
		vk::MemoryBarrier after {};
		after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		after.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
		                      vk::AccessFlagBits::eHostRead;
		native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
		                       vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, 1,
		                       &after, 0, nullptr, 0, nullptr);
	}
	if (copies.empty()) {
		if (shared_skipped) {
			// Only shared granules: their writers must have finished, nothing to copy.
			if constexpr (!async) {
				uint64_t newest = NewestLargeMark(vaddr, vaddr + size);
				for (uint64_t page = vaddr >> 12u; page <= (vaddr + size - 1u) >> 12u; ++page)
					if (const auto found = g_diag_page_tick.find(page); found != g_diag_page_tick.end())
						newest = std::max(newest, found->second);
				const auto tick = std::min(newest, m_scheduler.CurrentTick());
				if (newest != 0u && !m_scheduler.IsFree(tick)) {
					const auto start = std::chrono::steady_clock::now();
					m_scheduler.Wait(tick);
					g_diag_sparse.waits++;
					g_diag_sparse.wait_ms +=
					    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
				}
			}
			return true;
		}
		if (filtered) g_diag_write_track.skipped_windows++;
		return filtered;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferDownloadBytes, total_size);
	{
		auto& d = g_diag_downloads;
		d.copy_calls++;
		d.copy_regions += copies.size();
		d.copy_bytes += total_size;
		d.copy_most = std::max<uint64_t>(d.copy_most, copies.size());
		for (const auto& copy: copies)
			d.copy_region_sizes[copy.size < 64u ? 0 : copy.size < 4096u ? 1 : copy.size < 65536u ? 2 : copy.size < (1u << 20u) ? 3 : 4]++;
	}

	auto download = m_download_buffer.MapDownload(total_size, 64);
	for (auto& copy: copies) {
		copy.dstOffset += download.offset;
	}

	if constexpr (!async) {
		// All pages last written in a submitted command buffer: copy them on the side.
		const auto current = m_scheduler.CurrentTick();
		bool       side    = SideCopyEnabled() && defer_publish == nullptr;
		const auto large = NewestLargeMark(vaddr, vaddr + size);
		side             = side && large < current;
		for (uint64_t page = vaddr >> 12u; side && page <= (vaddr + size - 1u) >> 12u; ++page) {
			const auto found = g_diag_page_tick.find(page);
			// A page without an entry was last written (if ever) by a large mark, checked above, or
			// before the map's last clear.
			side = found != g_diag_page_tick.end() ? found->second < current : g_page_tick_cleared < current;
		}
		if (side) {
			auto& graphics = m_scheduler.Graphics();
			if (g_side_copy == nullptr) {
				auto* created   = new SideCopy;
				created->device = graphics.device;
				vk::CommandPoolCreateInfo pool_info {};
				pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
				pool_info.queueFamilyIndex = graphics.queue_family;
				EXIT_IF(created->device.createCommandPool(&pool_info, nullptr, &created->pool) != vk::Result::eSuccess);
				vk::CommandBufferAllocateInfo allocate {};
				allocate.commandPool        = created->pool;
				allocate.level              = vk::CommandBufferLevel::ePrimary;
				allocate.commandBufferCount = 1;
				EXIT_IF(created->device.allocateCommandBuffers(&allocate, &created->buffer) != vk::Result::eSuccess);
				vk::FenceCreateInfo fence_info {};
				EXIT_IF(created->device.createFence(&fence_info, nullptr, &created->fence) != vk::Result::eSuccess);
				g_side_copy = created;
			}
			auto&                      side_copy = *g_side_copy;
			vk::CommandBufferBeginInfo begin {};
			begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
			(void)side_copy.buffer.reset();
			(void)side_copy.buffer.begin(begin);
			vk::MemoryBarrier before {};
			before.srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
			before.dstAccessMask = vk::AccessFlagBits::eTransferRead;
			side_copy.buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer,
			                                 {}, 1, &before, 0, nullptr, 0, nullptr);
			side_copy.buffer.copyBuffer(buffer.Handle(), download.buffer->Handle(), static_cast<uint32_t>(copies.size()),
			                            copies.data());
			vk::MemoryBarrier after {};
			after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
			after.dstAccessMask = vk::AccessFlagBits::eHostRead;
			side_copy.buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost, {}, 1,
			                                 &after, 0, nullptr, 0, nullptr);
			(void)side_copy.buffer.end();
			vk::SubmitInfo submit_info {};
			submit_info.commandBufferCount = 1;
			submit_info.pCommandBuffers    = &side_copy.buffer;
			const auto wait_start = std::chrono::steady_clock::now();
			// The copy reads what submitted command buffers wrote: with the recording thread they must
			// have reached the queue first.
			m_scheduler.WaitRecorded();
			{
				Common::LockGuard lock(graphics.queue_mutex);
				if (const auto result = graphics.queue.submit(1, &submit_info, side_copy.fence); result != vk::Result::eSuccess) {
					if (result == vk::Result::eErrorDeviceLost) {
						DiagMeshCountersOnDeviceLost();
						DiagReportDeviceFault(graphics);
					}
					EXIT("side copy submit failed: %s, %zu copies, %llu bytes, window 0x%llx+0x%llx\n",
					     vk::to_string(result).c_str(), copies.size(), (unsigned long long)total_size,
					     (unsigned long long)vaddr, (unsigned long long)size);
				}
			}
			if (const auto result = side_copy.device.waitForFences(1, &side_copy.fence, VK_TRUE, UINT64_MAX);
			    result != vk::Result::eSuccess) {
				if (result == vk::Result::eErrorDeviceLost) DiagReportDeviceFault(graphics);
				EXIT("side copy wait failed: %s\n", vk::to_string(result).c_str());
			}
			EXIT_IF(side_copy.device.resetFences(1, &side_copy.fence) != vk::Result::eSuccess);
			download.buffer->Invalidate(download.offset, total_size);
			for (const auto& copy: copies) {
				Libs::LibKernel::Memory::WriteBacking(buffer_address + copy.srcOffset,
				                                      download.mapped + (copy.dstOffset - download.offset), copy.size);
			}
			auto& d = g_diag_downloads;
			d.side++;
			d.side_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_start).count();
			return true;
		}
	}

	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto              native = command.Handle();
	vk::BufferMemoryBarrier before {};
	before.srcAccessMask       = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask       = vk::AccessFlagBits::eTransferRead;
	before.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	before.buffer              = buffer.Handle();
	before.offset              = 0;
	before.size                = buffer.Size();
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, {}, 0, nullptr, 1, &before, 0,
	                       nullptr);
	native.copyBuffer(buffer.Handle(), download.buffer->Handle(),
	                  static_cast<uint32_t>(copies.size()), copies.data());

	auto after          = before;
	after.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	after.buffer        = download.buffer->Handle();
	after.offset        = download.offset;
	after.size          = total_size;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands |
	                           vk::PipelineStageFlagBits::eHost,
	                       {}, 0, nullptr, 1, &after, 0, nullptr);
	auto publish = [total_size, buffer_address, copies = std::move(copies),
	                download = std::move(download)] {
		download.buffer->Invalidate(download.offset, total_size);
		if constexpr (!async) {
			// [diag] How many downloaded bytes the GPU actually changed (not from a thread that handed the
			// renderer over: the counters are not its own then).
			// Opt-in (file C:/Dev/kyty_diag_downloads): it reads and compares every downloaded byte, which was
			// ~2% of the execution thread in Wolverine gameplay.
			std::vector<uint8_t> old;
			for (const auto& copy: copies) {
				if (RendererPaused() || !DiagDownloadDiffOn()) break;
				old.resize(copy.size);
				if (!Libs::LibKernel::Memory::TryReadBacking(buffer_address + copy.srcOffset, old.data(), copy.size)) continue;
				const auto* fresh = download.mapped + (copy.dstOffset - download.offset);
				uint64_t    diff  = 0;
				for (uint64_t i = 0; i < copy.size; ++i) diff += old[i] != fresh[i] ? 1u : 0u;
				for (uint64_t at = 0; at < copy.size; at += 4096u) {
					const auto page   = (buffer_address + copy.srcOffset + at) >> 12u;
					const auto found  = g_diag_page_marker.find(page);
					const auto marker = found != g_diag_page_marker.end() ? found->second : DiagMarker {};
					auto&      entry  = g_diag_downloads.programs[marker.program];
					entry.pages++;
					for (uint64_t i = at; i < std::min<uint64_t>(at + 4096u, copy.size); ++i)
						entry.changed += old[i] != fresh[i] ? 1u : 0u;
					if (entry.last_vaddr != marker.vaddr) entry.bindings++, entry.last_vaddr = marker.vaddr;
					entry.binding = marker.size;
				}
				g_diag_downloads.copied += copy.size;
				g_diag_downloads.changed += diff;
			}
		}
		for (const auto& copy: copies) {
			Libs::LibKernel::Memory::WriteBacking(
			    buffer_address + copy.srcOffset,
			    download.mapped + (copy.dstOffset - download.offset), copy.size);
		}
	};
	if constexpr (async) {
		m_scheduler.DeferPriorityOperation(std::move(publish));
	} else {
		if (defer_publish != nullptr) {
			// Walker window batch: the copy is recorded; the caller waits once for all of them, then publishes.
			defer_publish->emplace_back(std::move(publish));
			return true;
		}
		const auto tick = m_scheduler.CurrentTick();
		struct DiagWaitKindScope { // [diag] sync trace: this download's waits by cause
			explicit DiagWaitKindScope(const char* kind) { DiagSetWaitKind(kind); }
			~DiagWaitKindScope() { DiagSetWaitKind(nullptr); }
		} diag_wait_kind {g_diag_download_site};
		uint64_t   newest = 0;
		bool       known  = false;
		uint64_t   newest_page = 0;
		for (uint64_t page = vaddr >> 12u; page <= (vaddr + size - 1u) >> 12u; ++page) {
			if (const auto found = g_diag_page_tick.find(page); found != g_diag_page_tick.end()) {
				if (!known || found->second >= newest) newest_page = page;
				newest = std::max(newest, found->second);
				known  = true;
			}
		}
		const auto wait_start = std::chrono::steady_clock::now();
		bool       handed     = false;
		if (auto& gpu = m_scheduler.Context().GetGpu(); t_nest_allowed && t_fault_command && !t_no_handover &&
		    !g_nested_download.active && gpu.CanExecuteWhileWaiting() && FaultNestOn()) {
			// The copy goes to the GPU, and this thread's command buffer holds nothing. An operation at its tick
			// says when it is done (asking the driver before every operation cost what the wait had cost).
			const auto copy_done = std::make_shared<std::atomic<bool>>(false);
			m_scheduler.DeferPriorityOperation([copy_done] { copy_done->store(true, std::memory_order_release); });
			m_scheduler.Flush();
			const std::function<void()> complete = [&] {
				m_scheduler.Wait(tick);
				m_scheduler.WaitPriorityOperations(tick);
				publish();
				g_nested_download.published = true;
				g_nested_settle             = {vaddr, vaddr + size};
			};
			g_nested_download = {true, false, vaddr, vaddr + size, &complete};
			// What runs now is not this fault's.
			const bool  saved_walker = t_walker_download, saved_write = g_diag_download_write;
			const char* saved_site   = g_diag_download_site;
			auto* const saved_stack  = g_diag_download_stack;
			t_fault_command   = false;
			t_walker_download = false;
			t_nest_allowed    = false;
			DiagSetWaitKind(nullptr);
			auto& master = m_scheduler.GetMasterSemaphore();
			gpu.ExecuteWhile(
			    [&] { return !g_nested_download.published && !copy_done->load(std::memory_order_acquire); },
			    [&] {
				    // Before a later command runs: one sent after this copy was done may publish newer bytes of
				    // the window (a readback), and the copy's must not land on top of them.
				    if (g_nested_download.published) return;
				    if (!copy_done->load(std::memory_order_acquire)) {
					    master.Refresh();
					    if (!master.IsFree(tick)) return;
				    }
				    complete();
			    });
			t_fault_command       = true;
			t_walker_download     = saved_walker;
			t_nest_allowed        = true;
			g_diag_download_write = saved_write;
			g_diag_download_site  = saved_site;
			g_diag_download_stack = saved_stack;
			DiagSetWaitKind(g_diag_download_site);
			if (!g_nested_download.published) complete();
			g_nested_download.active = false;
			handed                   = true;
			t_download_handed        = true;
			g_diag_nest_downloads.fetch_add(1, std::memory_order_relaxed);
			g_diag_nest_ns.fetch_add(
			    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wait_start).count()),
			    std::memory_order_relaxed);
		}
		if (handed) {
		} else if ((t_fault_command || (t_walker_download && WalkPauseOn())) && !t_no_handover && DownloadPauseOn() &&
		    m_scheduler.SubmitForHandOver(tick)) {
			// The copy is submitted and this thread's command buffer holds nothing: the other guest queue
			// thread may have the renderer while the GPU copies. It keeps off the window until the bytes
			// are published, which needs no renderer.
			auto& window = g_download_windows[g_gpu_thread_role];
			window.begin.store(vaddr, std::memory_order_release);
			window.end.store(vaddr + size, std::memory_order_release);
			// In the middle of a draw or dispatch (the walker's download) the context mutex is held.
			const auto context_depth = ReleaseContextLocks(m_scheduler.Context());
			if (RendererPauseRelease()) {
				const auto thread = g_gpu_thread_role;
				SplitMark(thread, 2u);
				m_scheduler.GetMasterSemaphore().Wait(tick);
				SplitMark(thread, 3u);
				m_scheduler.WaitPriorityOperationsRaw(tick);
				SplitMark(thread, 4u);
				publish();
				auto& settle = g_download_settle[g_gpu_thread_role];
				settle.begin.store(vaddr, std::memory_order_release);
				settle.end.store(vaddr + size, std::memory_order_release);
				window.end.store(0u, std::memory_order_release);
				RendererPauseAcquire();
				RestoreContextLocks(m_scheduler.Context(), context_depth);
				(t_walker_download ? g_diag_dl_walker : g_diag_dl_fault).fetch_add(1, std::memory_order_relaxed);
				handed            = true;
				t_download_handed = true;
				g_diag_dl_handed.fetch_add(1, std::memory_order_relaxed);
				g_diag_dl_handed_ns.fetch_add(
				    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wait_start).count()),
				    std::memory_order_relaxed);
			} else {
				window.end.store(0u, std::memory_order_release);
				RestoreContextLocks(m_scheduler.Context(), context_depth);
			}
		}
		if (!handed) {
			m_scheduler.Wait(tick);
			m_scheduler.WaitPriorityOperations(tick);
			publish();
		}
		const auto now = std::chrono::steady_clock::now();
		const auto ms  = std::chrono::duration<double, std::milli>(now - wait_start).count();
		auto&      d   = g_diag_downloads;
		auto&      region = d.regions[vaddr >> 20u];
		region.first++;
		region.second += size;
		(g_diag_download_write ? d.writes : d.reads)++;
		if (!known) d.unknown++, d.unknown_ms += ms;
		else if (newest < tick) d.older++, d.older_ms += ms;
		else d.current++, d.current_ms += ms;
		{
			const auto marker = known ? g_diag_page_marker.find(newest_page) : g_diag_page_marker.end();
			const auto key    = fmt::format("{}|{}|0x{:016x}", g_diag_download_site,
			                                !known ? "unknown" : newest < tick ? "submitted" : "current",
			                                marker != g_diag_page_marker.end() ? marker->second.program : 0ull);
			auto&      flush  = g_diag_flush[key];
			flush.count++;
			flush.bytes += total_size;
			flush.ms += ms;
			if (g_diag_download_stack != nullptr) {
				uint64_t hash = 1469598103934665603ull;
				for (uint16_t i = 0; i < g_diag_download_stack->count; ++i)
					hash = (hash ^ reinterpret_cast<uint64_t>(g_diag_download_stack->frames[i])) * 1099511628211ull;
				auto& stack = g_diag_flush_stacks[hash];
				if (stack.count == 0) stack.frames = g_diag_download_stack->frames, stack.count = g_diag_download_stack->count;
				stack.flush.count++;
				stack.flush.bytes += total_size;
				stack.flush.ms += ms;
				g_diag_download_stack = nullptr;
			}
		}
		if (now - d.last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] sync downloads 2s: side copies %llu (%.0f ms), flushed: writer submitted %llu (%.0f ms), writer in current %llu (%.0f ms), unknown %llu (%.0f ms)\n",
			             (unsigned long long)d.side, d.side_ms, (unsigned long long)d.older, d.older_ms,
			             (unsigned long long)d.current, d.current_ms, (unsigned long long)d.unknown, d.unknown_ms);
		std::fprintf(stderr, "[diag] download copies 2s: %llu copy commands, %llu regions (most in one: %llu), %.2f MB; regions by size: "
		             "%llu under 64 B, %llu under 4 KB, %llu under 64 KB, %llu under 1 MB, %llu larger\n",
		             (unsigned long long)d.copy_calls, (unsigned long long)d.copy_regions, (unsigned long long)d.copy_most,
		             static_cast<double>(d.copy_bytes) / (1024.0 * 1024.0), (unsigned long long)d.copy_region_sizes[0],
		             (unsigned long long)d.copy_region_sizes[1], (unsigned long long)d.copy_region_sizes[2],
		             (unsigned long long)d.copy_region_sizes[3], (unsigned long long)d.copy_region_sizes[4]);
		d.copy_calls = d.copy_regions = d.copy_bytes = d.copy_most = 0;
		d.copy_region_sizes = {};
			if (const auto nested = g_diag_nest_downloads.exchange(0); nested != 0u)
				std::fprintf(stderr, "[diag] fault downloads 2s: %llu had the execution thread go on with its operations "
				             "(%.1f ms until they were published; %llu published early because an operation asked about the window; "
				             "%llu downloaded again because an operation wrote the faulting page; %llu waited as before, their "
				             "page being one of those)\n",
				             (unsigned long long)nested, static_cast<double>(g_diag_nest_ns.exchange(0)) / 1e6,
				             (unsigned long long)g_diag_nest_early.exchange(0), (unsigned long long)g_diag_nest_again.exchange(0),
				             (unsigned long long)g_diag_nest_kept.exchange(0));
			if (BatchPauseOn())
				std::fprintf(stderr, "[diag] batch hand-over 2s: %llu walker batches waited with the renderer handed over (%.0f ms); "
				             "the other lane kept off a window %llu times (%.1f ms) and settled %llu published windows itself\n",
				             (unsigned long long)g_diag_batch_handed.exchange(0),
				             static_cast<double>(g_diag_batch_handed_ns.exchange(0)) / 1e6,
				             (unsigned long long)g_diag_dl_window_waits.exchange(0),
				             static_cast<double>(g_diag_dl_window_wait_ns.exchange(0)) / 1e6,
				             (unsigned long long)g_diag_batch_settled_by_other.exchange(0));
			if (DownloadPauseOn())
				std::fprintf(stderr, "[diag] download hand-over 2s: %llu downloads waited with the renderer handed over (%.0f ms); the "
				             "other thread kept off a window %llu times (%.1f ms); %llu write faults handled again because the "
				             "other thread wrote the pages on the GPU meanwhile; by kind: %llu for game faults, %llu for a walk\n",
				             (unsigned long long)g_diag_dl_handed.exchange(0), static_cast<double>(g_diag_dl_handed_ns.exchange(0)) / 1e6,
				             (unsigned long long)g_diag_dl_window_waits.exchange(0),
				             static_cast<double>(g_diag_dl_window_wait_ns.exchange(0)) / 1e6,
				             (unsigned long long)g_diag_dl_again.exchange(0), (unsigned long long)g_diag_dl_fault.exchange(0),
				             (unsigned long long)g_diag_dl_walker.exchange(0));
			{
				std::vector<std::pair<double, std::string>> causes;
				for (const auto& [key, flush]: g_diag_flush) causes.emplace_back(flush.ms, key);
				std::ranges::sort(causes, std::greater {});
				std::string text;
				for (size_t i = 0; i < std::min<size_t>(causes.size(), 10u); ++i) {
					const auto& flush = g_diag_flush[causes[i].second];
					text += fmt::format(" [{} {}x {:.0f}ms {}KB]", causes[i].second, flush.count, flush.ms, flush.bytes / 1024u);
				}
				std::fprintf(stderr, "[diag] flush causes 2s:%s\n", text.c_str());
				g_diag_flush.clear();
				std::vector<std::pair<double, uint64_t>> stacks;
				for (const auto& [hash, stack]: g_diag_flush_stacks) stacks.emplace_back(stack.flush.ms, hash);
				std::ranges::sort(stacks, std::greater {});
				for (size_t i = 0; i < std::min<size_t>(stacks.size(), 4u); ++i) {
					const auto& stack = g_diag_flush_stacks[stacks[i].second];
					std::string names;
					for (uint16_t f = 0; f < stack.count; ++f) names += " < " + DiagSymbol(stack.frames[f]);
					std::fprintf(stderr, "[diag] flush stack 2s: %llux %.0fms:%s\n", (unsigned long long)stack.flush.count,
					             stack.flush.ms, names.c_str());
				}
				g_diag_flush_stacks.clear();
			}
			std::vector<std::pair<uint64_t, uint64_t>> top; // count, region
			for (const auto& [r, v]: d.regions) top.emplace_back(v.first, r);
			std::ranges::sort(top, std::greater {});
			std::string text;
			for (size_t i = 0; i < std::min<size_t>(top.size(), 6u); ++i)
				text += fmt::format(" 0x{:x}00000:{}x/{}KB", top[i].second, top[i].first,
				                    d.regions[top[i].second].second / 1024u / std::max<uint64_t>(top[i].first, 1u));
			std::fprintf(stderr, "[diag] sync downloads by 1 MB region (%zu regions, %llu read faults, %llu write faults, %.1f MB copied, %.2f MB changed):%s\n",
			             d.regions.size(), (unsigned long long)d.reads, (unsigned long long)d.writes,
			             d.copied / 1048576.0, d.changed / 1048576.0, text.c_str());
			std::vector<std::pair<uint64_t, uint64_t>> by_program; // pages, program
			for (const auto& [program, v]: d.programs) by_program.emplace_back(v.pages, program);
			std::ranges::sort(by_program, std::greater {});
			std::string programs;
			for (size_t i = 0; i < std::min<size_t>(by_program.size(), 6u); ++i) {
				const auto& v = d.programs[by_program[i].second];
				programs += fmt::format(" 0x{:016x}:{}pages/{:.1f}%changed/binding {}KB/{}switches", by_program[i].second,
				                        v.pages, 100.0 * v.changed / std::max<uint64_t>(v.pages * 4096u, 1u),
				                        v.binding / 1024u, v.bindings);
			}
			std::fprintf(stderr, "[diag] sync downloads by marking program:%s\n", programs.c_str());
			auto& w = g_diag_write_track;
			std::fprintf(stderr, "[diag] write track 2s: windows %llu (not settled %llu, all clean %llu), pages skipped %llu, kept %llu%s; "
			             "writer wait %.0f ms (%llu already done); fault handling %llu faults %.0f ms, %llu wide; untracked kept %llu\n",
			             (unsigned long long)w.windows, (unsigned long long)w.not_settled,
			             (unsigned long long)w.skipped_windows, (unsigned long long)w.filtered_pages,
			             (unsigned long long)w.kept_pages, WriteTrackOff() ? " (OFF)" : "", w.wait_ms,
			             (unsigned long long)w.waits_done, (unsigned long long)w.faults, w.fault_ms,
			             (unsigned long long)w.wide, (unsigned long long)w.untracked_kept);
			w = {};
			auto& r = g_diag_readback;
			std::fprintf(stderr, "[diag] readback 2s: %llu batches, %.1f MB copied, %.1f MB published, %llu ranges newer, "
			             "%llu pages released\n",
			             (unsigned long long)r.batches, r.recorded_bytes / 1048576.0, r.published_bytes / 1048576.0,
			             (unsigned long long)r.skipped_newer, (unsigned long long)r.released_pages);
			std::fprintf(stderr, "[diag] lazy readback 2s: %s; %.1f MB left out; downloads left %.1f MB in %llu windows; chunks: "
			             "%llu known, %llu new, %llu met again after their time\n", LazyReadbackOn() ? "ON" : "off",
			             r.lazy_skipped_bytes / 1048576.0, r.lazy_window_left_bytes / 1048576.0,
			             (unsigned long long)r.lazy_windows_left,
			             (unsigned long long)m_readback_wanted.size(), (unsigned long long)r.lazy_learned,
			             (unsigned long long)r.lazy_again);
			r = {};
			auto& c = g_diag_collect;
			std::fprintf(stderr, "[diag] tracked collect 2s: hot %llu pages (+%llu marked, %llu expired, %llu over limit); "
			             "%llu collects of %llu hot entries, %llu pages published, %llu skipped dirty, %llu without slot; "
			             "sync downloads %llu (%llu pages, %.0f ms), %llu without pending writes (%.0f ms); %llu hot pages left clean by bindings%s\n",
			             (unsigned long long)m_hot_pages.size(), (unsigned long long)c.marked,
			             (unsigned long long)c.expired, (unsigned long long)c.hot_full,
			             (unsigned long long)c.collects, (unsigned long long)c.entries, (unsigned long long)c.pages,
			             (unsigned long long)c.skipped, (unsigned long long)c.no_slot,
			             (unsigned long long)c.sync_downloads, (unsigned long long)c.sync_pages, c.sync_ms,
			             (unsigned long long)c.sync_skipped, c.sync_skipped_ms, (unsigned long long)c.hot_skipped_binds,
			             TrackedReadbackEnabled() ? "" : " (OFF)");
			ShaderRecompiler::IR::SrtWalkerDiagReport();
			{
				uint64_t calls = 0, bytes = 0;
				double   ms    = 0;
				PageProtectDiagTake(calls, bytes, ms);
				std::fprintf(stderr, "[diag] page protection 2s: %llu protection changes, %.0f MB, %.0f ms\n",
				             (unsigned long long)calls, bytes / 1048576.0, ms);
			}
			{
				std::string text;
				const char* names[] = {"<64K", "<1M", "<16M", "<256M", "<1G", ">=1G"};
				for (int w = 0; w < 2; ++w) {
					text += w == 0 ? " read:" : "; written:";
					for (size_t b = 0; b < 6; ++b) {
						if (g_diag_sync.calls[w][b] == 0) continue;
						text += fmt::format(" {} {}x/{:.0f}ms", names[b], g_diag_sync.calls[w][b], g_diag_sync.ms[w][b]);
					}
				}
				g_diag_sync = {};
				const auto walk               = m_memory_tracker.diag_upload_walk;
				m_memory_tracker.diag_upload_walk = {};
				std::fprintf(stderr, "[diag] buffer sync 2s:%s; region walks %llu over %llu regions, %llu flagged, %llu dirty\n",
				             text.c_str(), (unsigned long long)walk.calls, (unsigned long long)walk.regions,
				             (unsigned long long)walk.flagged, (unsigned long long)walk.dirty);
				const auto memo  = g_diag_bind_memo;
				g_diag_bind_memo = {.last_window = memo.last_window};
				std::fprintf(stderr, "[diag] binding repeats 2s: %llu read bindings (%llu formatted) in %llu draw windows; "
				             "repeated in the window %llu (%llu still uploading), repeated at all %llu (%llu still uploading); "
				             "%llu more answered from the memo\n",
				             (unsigned long long)memo.reads, (unsigned long long)memo.texel, (unsigned long long)memo.windows,
				             (unsigned long long)memo.window_hits, (unsigned long long)memo.window_hits_uploading,
				             (unsigned long long)memo.any_hits, (unsigned long long)memo.any_hits_uploading,
				             (unsigned long long)memo.memo_hits);
			}
			std::fprintf(stderr, "[diag] lazy protection 2s: %llu scans (%llu synchronous), %llu bitmap words, %llu "
			             "written pages protected, %llu ranges joined%s\n",
			             (unsigned long long)g_diag_lazy.scans, (unsigned long long)g_diag_lazy.sync_scans,
			             (unsigned long long)g_diag_lazy.words, (unsigned long long)g_diag_lazy.written_pages,
			             (unsigned long long)g_diag_lazy.unprotected_binds, LazyProtectEnabled() ? "" : " (OFF)");
			g_diag_lazy = {};
			std::fprintf(stderr, "[diag] fault latency 2s: %llu faults from other threads, %.0f ms waiting for the GPU "
			             "thread (%llu queued while it waited on the GPU: %.0f ms), %.0f ms handling; %llu served "
			             "inside GPU waits, %llu needed the full path\n",
			             (unsigned long long)g_diag_fault_latency.remote, g_diag_fault_latency.queue_ms,
			             (unsigned long long)g_diag_fault_latency.during_gpu_wait, g_diag_fault_latency.during_gpu_wait_ms,
			             g_diag_fault_latency.work_ms, (unsigned long long)g_diag_fault_latency.fast_done,
			             (unsigned long long)g_diag_fault_latency.fast_rejected);
			{
				const auto& f = g_diag_fault_latency;
				std::fprintf(stderr,
				             "[diag] fault kinds 2s: READ faults: %llu nothing left to do (%.0f ms), %llu settled without a copy "
				             "(%.0f ms), %llu downloaded (%.0f ms); WRITE faults: %llu / %llu / %llu (%.0f / %.0f / %.0f ms); the fast "
				             "path said no: %llu blocked, %llu no plain buffer, %llu a guarded window, %llu no finished tracked "
				             "writer, %llu needs a copy\n",
				             (unsigned long long)f.kind_count[0][0], f.kind_ms[0][0], (unsigned long long)f.kind_count[0][1],
				             f.kind_ms[0][1], (unsigned long long)f.kind_count[0][2], f.kind_ms[0][2],
				             (unsigned long long)f.kind_count[1][0], (unsigned long long)f.kind_count[1][1],
				             (unsigned long long)f.kind_count[1][2], f.kind_ms[1][0], f.kind_ms[1][1], f.kind_ms[1][2],
				             (unsigned long long)f.fast_no[0], (unsigned long long)f.fast_no[1], (unsigned long long)f.fast_no[2],
				             (unsigned long long)f.fast_no[3], (unsigned long long)f.fast_no[4]);
			}
			if (const auto joined = g_diag_fault_joined.exchange(0); joined != 0u || FaultJoinOn())
				std::fprintf(stderr, "[diag] fault join 2s: %llu write faults waited for another thread's fault in their window "
				             "(%.0f ms), %llu of them then needed nothing from the renderer\n",
				             (unsigned long long)joined, static_cast<double>(g_diag_fault_join_ns.exchange(0)) / 1e6,
				             (unsigned long long)g_diag_fault_join_saved.exchange(0));
			g_diag_fault_latency = {};
			std::fprintf(stderr, "[diag] sparse heap 2s: %llu shared granules (%.0f MB); +%llu in %llu migrations (%.0f ms), "
			             "%llu queued; %llu game read faults on the heap; %llu copies skipped, %llu writer waits (%.0f ms)\n",
			             (unsigned long long)m_shared_granules, m_shared_granules / 16.0,
			             (unsigned long long)g_diag_sparse.migrated, (unsigned long long)g_diag_sparse.migrations,
			             g_diag_sparse.migration_ms, (unsigned long long)g_diag_sparse.queued,
			             (unsigned long long)g_diag_sparse.heap_faults, (unsigned long long)g_diag_sparse.skipped_copies,
			             (unsigned long long)g_diag_sparse.waits, g_diag_sparse.wait_ms);
			g_diag_sparse = {};
			std::fprintf(stderr, "[diag] shared memory 2s: %llu downloads as waits (%llu waited, %.0f ms), %llu uploads "
			             "skipped (%.1f MB)\n",
			             (unsigned long long)g_diag_shared.downloads, (unsigned long long)g_diag_shared.waits,
			             g_diag_shared.wait_ms, (unsigned long long)g_diag_shared.skipped_uploads,
			             g_diag_shared.skipped_upload_bytes / 1048576.0);
			g_diag_shared = {};
			std::fprintf(stderr, "[diag] srt gpu copy 2s: %llu bindings, %llu dwords copied on the GPU instead of waiting\n",
			             (unsigned long long)c.gpu_fill_binds, (unsigned long long)c.gpu_fill_dwords);
			c = {};
			{
				auto&    rs        = g_diag_read_set;
				uint64_t also_prev = 0;
				for (const auto page: rs.cur) also_prev += rs.prev.contains(page) ? 1u : 0u;
				std::fprintf(stderr, "[diag] read set 2s: %llu tracked faults (%llu writes), %llu pages %.1f MB in %llu windows; "
				             "%llu also in previous 2s; ever %llu pages %.1f MB (+%llu); untracked faults %llu\n",
				             (unsigned long long)rs.faults, (unsigned long long)rs.writes,
				             (unsigned long long)rs.cur.size(), rs.cur.size() / 256.0,
				             (unsigned long long)rs.cur_windows.size(), (unsigned long long)also_prev,
				             (unsigned long long)rs.ever.size(), rs.ever.size() / 256.0,
				             (unsigned long long)(rs.ever.size() - rs.ever_at_last), (unsigned long long)rs.untracked_faults);
				rs.prev = std::move(rs.cur);
				rs.cur.clear();
				rs.cur_windows.clear();
				rs.ever_at_last = rs.ever.size();
				rs.faults = rs.writes = rs.untracked_faults = 0;
			}
			std::string faults;
			for (const auto& [program, v]: d.fault_programs)
				if (v.first + v.second >= 20u) faults += fmt::format(" 0x{:016x}:{}exact/{}page-only", program, v.first, v.second);
			std::fprintf(stderr, "[diag] read faults: byte GPU-written %llu, only page GPU-written %llu; by page marker:%s\n",
			             (unsigned long long)d.fault_exact, (unsigned long long)d.fault_page_only, faults.c_str());
			d = {};
			d.last = now;
		}
	}
	return true;
}

BufferCache::BufferCache(GraphicContext& graphics, CommandScheduler& scheduler,
                         PageManager& page_manager, TextureCache& texture_cache)
    : m_graphics(graphics), m_scheduler(scheduler), m_fault_manager(graphics, scheduler, *this),
      m_gds_buffer(graphics, scheduler, MemoryUsage::Stream, 0, AllFlags, GdsBufferSize),
      m_bda_pagetable_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 0, AllFlags,
                             BDA_PAGETABLE_SIZE),
      m_memory_tracker(page_manager),
      m_staging_buffer(graphics, scheduler, MemoryUsage::Upload, 512 * MiB),
      m_stream_buffer(graphics, scheduler, MemoryUsage::Stream, 64 * MiB),
      // GPU-thread write-backs of full-resolution images wrapped a 64 MiB ring every few downloads
      // and waited for the GPU; KYTY_DOWNLOAD_RING_MB sets it (default 256).
      m_download_buffer(graphics, scheduler, MemoryUsage::Download, [] {
	      const char* value = std::getenv("KYTY_DOWNLOAD_RING_MB");
	      const auto  mb    = value != nullptr ? std::strtoull(value, nullptr, 10) : 256ull;
	      return std::clamp<uint64_t>(mb, 16u, 2048u) * MiB;
      }()),
      m_device_buffer(graphics, scheduler, MemoryUsage::DeviceLocal, 128 * MiB),
      m_texture_cache(texture_cache) {
	g_known_dword_cache = this;
	std::memset(m_gds_buffer.Mapped().data(), 0, static_cast<size_t>(m_gds_buffer.Size()));
	if (ShaderRecompiler::WriteTrackingEnabled()) {
		m_write_track = std::make_unique<Buffer>(
		    graphics, scheduler, MemoryUsage::Stream, 0, AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress,
		    ShaderRecompiler::WriteTrackCoverage >> 15u);
		std::memset(m_write_track->Mapped().data(), 0, static_cast<size_t>(m_write_track->Size()));
		VkMemoryPropertyFlags flags = 0;
		vmaGetAllocationMemoryProperties(graphics.allocator, m_write_track->Allocation(), &flags);
		std::fprintf(stderr, "[diag] write track bitmap: %llu MB, memory flags 0x%x (device local %d, host cached %d)\n",
		             (unsigned long long)(m_write_track->Size() >> 20u), flags,
		             (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0, (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0);
		m_write_track->Flush(0, m_write_track->Size());
	}
	m_gds_buffer.Flush(0, m_gds_buffer.Size());
	ShaderRecompiler::IR::SrtWalkerSetDirtyTable(m_memory_tracker.RegionTable(), m_memory_tracker.GpuDirtyWordsOffset());
	SetVulkanObjectNameF(m_graphics.device, m_bda_pagetable_buffer.Handle(),
	                     "BDA Page Table Buffer");
	m_scheduler.BeginCommand();
	for (auto* buffer: {&m_bda_pagetable_buffer, m_fault_manager.GetFaultBuffer()}) {
		buffer->Fill(0, buffer->Size(), 0);
	}
	const auto null_id =
	    m_slot_buffers.insert(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, 0, AllFlags, 16);
	EXIT_IF(null_id != NULL_BUFFER_ID);
	SetVulkanObjectNameF(m_graphics.device, GetBuffer(null_id).Handle(), "Kyty.NullBuffer");
	if (!m_graphics.CanReportMemoryUsage()) {
		return;
	}
	constexpr int64_t GiB              = 1024ll * 1024 * 1024;
	constexpr int64_t target_threshold = 8 * GiB;
	const auto        budget =
	    static_cast<int64_t>(std::min<uint64_t>(m_graphics.GetTotalMemoryBudget(), INT64_MAX));
	const auto threshold = std::min(budget, target_threshold);
	const auto expected  = std::min(budget - 6 * threshold / 10, budget - GiB);
	const auto critical  = std::min(budget - 2 * threshold / 10, budget - GiB / 2);
	m_trigger_gc_memory  = static_cast<uint64_t>(std::max<int64_t>(expected, GiB));
	m_critical_gc_memory = static_cast<uint64_t>(std::max<int64_t>(critical, 2 * GiB));
}

BufferCache::~BufferCache() {
	if (!m_gpu_modified_ranges.Empty()) {
		EXIT("BufferCache: destroyed with pending GPU-modified ranges\n");
	}
	for (const auto& [vaddr, id]: m_buffers) {
		(void)vaddr;
		const auto& buffer = m_slot_buffers[id];
		if (m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size())) {
			EXIT("BufferCache: destroyed with GPU-modified buffer\n");
		}
	}
}

BufferCache::DiagReadSite::DiagReadSite(const char* site): previous(g_diag_read_site) { g_diag_read_site = site; }
BufferCache::DiagReadSite::~DiagReadSite() { g_diag_read_site = previous; }

void BufferCache::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	// A game write to a readable tracked page: guest memory first takes what the GPU wrote there.
	if (m_memory_tracker.IsHot(vaddr, size) && !CommandScheduler::InDeferredOperation()) {
		m_scheduler.Context().GetGpu().SendCommandSync([this, vaddr, size] { DownloadTrackedNow(vaddr, size); });
	}
	m_memory_tracker.InvalidateRegion(vaddr, size, [this, vaddr, size] { FlushWriteFault(vaddr, size); });
	QueueBdaSync(vaddr, size);
}

// Write faults of the game's threads in flight, by 512 KB download window. Serving one settles its whole window (a
// download, or nothing but the tracker when the write-tracking bits say "all clean"), and the game's threads write
// neighbouring pages at the same time: two thirds of the write faults found nothing left to do when the renderer got
// to them. So a thread that faults in a window another thread's fault is being served for waits for that one and
// asks the tracker again - which decides and marks the page CPU-written under its lock, as for any write to memory
// the GPU did not write. Run-time switch: the file C:/Dev/kyty_faultjoin_on.
namespace {
struct FaultInFlight {
	std::mutex              mutex;
	std::condition_variable served;
	bool                    done = false;
};
std::mutex                                                   g_faults_mutex;
std::unordered_map<uint64_t, std::shared_ptr<FaultInFlight>> g_faults_in_flight;
} // namespace

void BufferCache::FlushWriteFault(uint64_t vaddr, uint64_t size) {
	if (GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || !FaultJoinOn()) {
		ReadMemory(vaddr, size, true);
		return;
	}
	const auto                     window = vaddr / DownloadWindowSize;
	std::shared_ptr<FaultInFlight> mine;
	for (;;) {
		std::shared_ptr<FaultInFlight> other;
		{
			std::scoped_lock lock(g_faults_mutex);
			auto [entry, inserted] = g_faults_in_flight.try_emplace(window);
			if (inserted) {
				entry->second = mine = std::make_shared<FaultInFlight>();
			} else {
				other = entry->second;
			}
		}
		if (!other) break; // this thread serves the window
		const auto begin = std::chrono::steady_clock::now();
		{
			std::unique_lock lock(other->mutex);
			other->served.wait(lock, [&] { return other->done; });
		}
		g_diag_fault_joined.fetch_add(1, std::memory_order_relaxed);
		g_diag_fault_join_ns.fetch_add(
		    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count()),
		    std::memory_order_relaxed);
		// The window was served. Is this page still GPU-written (a part the other fault left, or written again)?
		bool again = false;
		m_memory_tracker.InvalidateRegion(vaddr, size, [&again] { again = true; });
		if (!again) {
			g_diag_fault_join_saved.fetch_add(1, std::memory_order_relaxed);
			return; // (the tracker marked it CPU-written; InvalidateMemory queues the BDA sync)
		}
	}
	ReadMemory(vaddr, size, true);
	{
		std::scoped_lock lock(g_faults_mutex);
		g_faults_in_flight.erase(window);
	}
	{
		std::scoped_lock lock(mine->mutex);
		mine->done = true;
	}
	mine->served.notify_all();
}

namespace {
// [diag] Game write faults (file C:/Dev/kyty_diag_writefaults): a game write to memory the GPU wrote
// first downloads what the GPU wrote in the window around it. Is that data then overwritten anyway?
// The GPU-written bytes of each such download are kept and compared with guest memory ~150 ms later,
// or just before the next download into the same window (which would change them too).
struct DiagWriteFault {
	uint64_t                                   start = 0, end = 0;
	std::vector<std::pair<uint64_t, uint64_t>> ranges; // the GPU-written parts
	std::vector<uint8_t>                       bytes;  // their contents after the download, concatenated
	std::vector<uint8_t>                       before; // the window before the download, then: 1 where the download changed a byte
	std::chrono::steady_clock::time_point      time;
	uint64_t                                   brought = 0; // bytes the download changed in guest memory
};
struct DiagWriteFaults {
	std::deque<DiagWriteFault> open;
	uint64_t downloads = 0, bytes = 0, changed = 0, all_changed = 0, most_changed = 0, some_changed = 0, none_changed = 0,
	         unreadable = 0, cut_short = 0, window_bytes = 0, windows = 0, brought_nothing = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_diag_write_faults;

bool DiagWriteFaultsOn() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_diag_writefaults");
	}
	return on;
}

void DiagWriteFaultFinish(const DiagWriteFault& fault, bool cut_short) {
	auto&                d = g_diag_write_faults;
	std::vector<uint8_t> now(fault.bytes.size());
	uint64_t             at = 0, changed = 0;
	for (const auto& [b, e]: fault.ranges) {
		if (!Libs::LibKernel::Memory::TryReadBacking(b, now.data() + at, e - b)) {
			d.unreadable++;
			return;
		}
		at += e - b;
	}
	// Of the bytes the download brought in: how many the game has changed since.
	for (size_t i = 0; i < now.size(); ++i) changed += fault.before[i] != 0u && now[i] != fault.bytes[i] ? 1u : 0u;
	d.downloads++;
	d.bytes += fault.brought;
	d.changed += changed;
	d.window_bytes += fault.end - fault.start;
	if (cut_short) d.cut_short++;
	const auto share = fault.brought == 0u ? 0.0 : static_cast<double>(changed) / static_cast<double>(fault.brought);
	(share >= 0.99 ? d.all_changed : share >= 0.5 ? d.most_changed : share >= 0.01 ? d.some_changed : d.none_changed)++;
}

// Before a download into [start, end): the kept downloads it overlaps are compared now.
void DiagWriteFaultsBeforeDownload(uint64_t start, uint64_t end) {
	auto& d = g_diag_write_faults;
	for (auto it = d.open.begin(); it != d.open.end();) {
		if (it->start < end && start < it->end) {
			DiagWriteFaultFinish(*it, true);
			it = d.open.erase(it);
		} else {
			++it;
		}
	}
}

void DiagWriteFaultsTick() {
	auto&      d   = g_diag_write_faults;
	const auto now = std::chrono::steady_clock::now();
	while (!d.open.empty() && now - d.open.front().time > std::chrono::milliseconds(150)) {
		DiagWriteFaultFinish(d.open.front(), false);
		d.open.pop_front();
	}
	if (now - d.last < std::chrono::seconds(2)) return;
	if (d.windows != 0u) {
		std::fprintf(stderr,
		             "[diag] game write faults 2s: %llu windows, %llu of them brought nothing new into guest memory; %llu compared "
		             "(%llu before 150 ms were up), their windows %.0f KB, bytes the download changed %.0f KB, of them changed "
		             "again by the game %.0f KB (%.0f%%); downloads by share changed again: >=99%% %llu, 50-99%% %llu, 1-50%% "
		             "%llu, <1%% %llu; unreadable %llu\n",
		             static_cast<unsigned long long>(d.windows), static_cast<unsigned long long>(d.brought_nothing),
		             static_cast<unsigned long long>(d.downloads), static_cast<unsigned long long>(d.cut_short),
		             static_cast<double>(d.window_bytes) / 1024.0, static_cast<double>(d.bytes) / 1024.0,
		             static_cast<double>(d.changed) / 1024.0,
		             d.bytes != 0u ? 100.0 * static_cast<double>(d.changed) / static_cast<double>(d.bytes) : 0.0,
		             static_cast<unsigned long long>(d.all_changed), static_cast<unsigned long long>(d.most_changed),
		             static_cast<unsigned long long>(d.some_changed), static_cast<unsigned long long>(d.none_changed),
		             static_cast<unsigned long long>(d.unreadable));
	}
	d.downloads = d.bytes = d.changed = d.all_changed = d.most_changed = d.some_changed = d.none_changed = d.unreadable =
	    d.cut_short = d.window_bytes = d.windows = d.brought_nothing = 0;
	d.last = now;
}
} // namespace

bool BufferCache::BeginWalkerBatch(uint64_t start, uint64_t end) {
	auto& batch = g_walker_batch;
	if (batch.active || !WalkerBatchOn() || (DownloadPauseOn() && !BatchPauseOn())) return false;
	batch.active     = true;
	batch.main_begin = start;
	batch.main_end   = end;
	++m_fast_fault_blocked; // windows are clean in the books before their bytes are in guest memory
	t_defer_publish = &batch.publishes;
	return true;
}

void BufferCache::FinishWalkerBatch(uint64_t start, uint64_t end) {
	auto& batch     = g_walker_batch;
	auto& diag      = g_diag_walker_batch;
	t_defer_publish = nullptr;
	// (The walk's own download had nothing to copy: no round trip to share.)
	if (!batch.publishes.empty()) {
		constexpr uint64_t word_bytes = uint64_t {32} << 12u; // guest bytes of one word of the write-track bitmap
		constexpr size_t   MaxWindows = 128;
		const auto         now        = Common::CoarseNowNs();
		if (g_walker_windows.size() >= 1024u) g_walker_windows.clear();
		g_walker_windows[start].walked = now;
		std::vector<uint64_t> candidates;
		for (auto it = g_walker_windows.begin(); it != g_walker_windows.end();) {
			// Forgotten when no walk downloaded it for a minute or two (a window that joins batches is clean when
			// its walk arrives, so this also asks, one window at a time, whether walks still read it).
			const auto lifetime = (60 + static_cast<int64_t>((it->first >> 19u) & 63u)) * 1'000'000'000ll;
			if (now - it->second.walked > lifetime) {
				it = g_walker_windows.erase(it);
				diag.forgotten++;
				continue;
			}
			if (it->first != start) candidates.push_back(it->first);
			++it;
		}
		std::ranges::sort(candidates);
		// Windows of one batch share no word of the bitmap: each reads its words from the device and has the GPU
		// write them back, which the next would not see yet.
		std::vector<std::pair<uint64_t, uint64_t>> taken {
		    {Common::AlignDown(start, word_bytes), Common::AlignUp(end, word_bytes)}};
		const bool lazy       = LazyReadbackOn() && LazyWindowsOn();
		const auto lazy_outer = t_lazy_download;
		const auto current    = m_scheduler.CurrentTick();
		for (const auto anchor: candidates) {
			if (batch.windows.size() >= MaxWindows) break;
			const auto* owner = m_page_table.Find(anchor >> PageTable::kPageBits);
			if (owner == nullptr || !*owner) continue;
			auto& buffer = m_slot_buffers[*owner];
			if (buffer.shared) continue;
			const auto begin = std::max(Common::AlignDown(anchor, DownloadWindowSize), buffer.CpuAddress());
			const auto stop  = std::min(begin + DownloadWindowSize, buffer.CpuAddress() + buffer.Size());
			if (anchor < begin || anchor >= stop) continue;
			if (!m_memory_tracker.IsRegionGpuModified(begin, stop - begin) || !m_gpu_modified_ranges.Intersects(begin, stop - begin))
				continue;
			const auto word_begin = Common::AlignDown(begin, word_bytes);
			const auto word_end   = Common::AlignUp(stop, word_bytes);
			if (std::ranges::any_of(taken, [&](const auto& range) { return range.first < word_end && word_begin < range.second; }))
				continue;
			// A window with a large written range recorded in the current command buffer has no settled bits: all
			// of it would be copied. It is left for its own download.
			if (NewestLargeMark(word_begin, word_end) >= current) {
				diag.not_submitted++;
				continue;
			}
			const auto before = batch.publishes.size();
			t_lazy_download   = {lazy, false, 0, 0}; // (no access of its own: only what was asked for lately)
			t_defer_publish   = &batch.publishes;
			const bool downloaded = DownloadBufferMemory<false>(buffer, begin, stop - begin);
			t_defer_publish       = nullptr;
			if (batch.publishes.size() != before) diag.with_bytes++;
			if (downloaded) {
				batch.windows.emplace_back(begin, stop);
				taken.emplace_back(word_begin, word_end);
				diag.added++;
			}
		}
		t_lazy_download = lazy_outer;
		// Every copy is in a command buffer up to the current one.
		const auto tick       = m_scheduler.CurrentTick();
		const auto wait_start = std::chrono::steady_clock::now();
		DiagSetWaitKind(g_diag_download_site);
		bool handed = false;
		if (BatchPauseOn() && !t_no_handover && batch.windows.size() + 1u <= DownloadWindowSet::Max &&
		    m_scheduler.SubmitForHandOver(tick)) {
			// Two execution lanes: every copy is submitted and this lane's command buffer holds nothing, so the other
			// lane may have the renderer while the GPU copies. It keeps off the batch's windows (they are clean in the
			// books, their bytes are not in guest memory yet) until the publish, which needs no renderer.
			const auto role = g_gpu_thread_role;
			auto&      set  = g_batch_windows[role];
			uint32_t   n    = 0;
			set.begin[n].store(start, std::memory_order_relaxed);
			set.end[n++].store(end, std::memory_order_relaxed);
			for (const auto& [begin, stop]: batch.windows) {
				set.begin[n].store(begin, std::memory_order_relaxed);
				set.end[n++].store(stop, std::memory_order_relaxed);
			}
			set.count.store(n, std::memory_order_release);
			// (In the middle of a draw or dispatch the context mutex is held.)
			const auto context_depth = ReleaseContextLocks(m_scheduler.Context());
			if (RendererPauseRelease()) {
				m_scheduler.GetMasterSemaphore().Wait(tick);
				m_scheduler.WaitPriorityOperationsRaw(tick);
				for (const auto& publish: batch.publishes) publish();
				// Published, the tracker not settled: whoever meets a window first settles it. (This list first, then
				// the end of the keep-off: a lane that leaves the keep-off finds the window here.)
				auto& settle = g_batch_settle[role];
				for (uint32_t i = 0; i < n; ++i) {
					settle.begin[i].store(set.begin[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
					settle.end[i].store(set.end[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
				}
				settle.count.store(n, std::memory_order_release);
				set.count.store(0u, std::memory_order_release);
				RendererPauseAcquire();
				RestoreContextLocks(m_scheduler.Context(), context_depth);
				handed = true;
				g_diag_batch_handed.fetch_add(1, std::memory_order_relaxed);
				g_diag_batch_handed_ns.fetch_add(
				    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wait_start).count()),
				    std::memory_order_relaxed);
			} else {
				set.count.store(0u, std::memory_order_release);
				RestoreContextLocks(m_scheduler.Context(), context_depth);
			}
		}
		if (!handed) {
			m_scheduler.Wait(tick);
			m_scheduler.WaitPriorityOperations(tick);
			for (const auto& publish: batch.publishes) publish();
		}
		DiagSetWaitKind(nullptr);
		diag.batches++;
		diag.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wait_start).count();
		// (The walk's own window is settled by ReadMemory.)
		// (With the renderer again. The other lane may have recorded GPU writes into a window meanwhile, or settled
		// it: SettleDownloaded settles what is left. The walk's own window: ReadMemory, told by t_download_handed.)
		for (const auto& [begin, stop]: batch.windows) SettleDownloaded(begin, stop);
		if (handed) {
			g_batch_settle[g_gpu_thread_role].count.store(0u, std::memory_order_release);
			t_download_handed = true;
		}
	}
	batch.publishes.clear();
	batch.windows.clear();
	batch.main_begin = batch.main_end = 0;
	batch.active                      = false;
	--m_fast_fault_blocked;
	if (const auto now = std::chrono::steady_clock::now(); now - diag.last > std::chrono::seconds(2)) {
		std::fprintf(stderr,
		             "[diag] walker window batch 2s: %llu walk downloads with bytes to copy = %llu GPU round trips (%.0f ms); "
		             "%llu remembered windows joined them (%llu with bytes to copy), %llu left for their own download (written "
		             "in the current command buffer); %zu windows remembered, %llu forgotten\n",
		             static_cast<unsigned long long>(diag.batches), static_cast<unsigned long long>(diag.batches), diag.wait_ms,
		             static_cast<unsigned long long>(diag.added), static_cast<unsigned long long>(diag.with_bytes),
		             static_cast<unsigned long long>(diag.not_submitted), g_walker_windows.size(),
		             static_cast<unsigned long long>(diag.forgotten));
		diag.batches = diag.added = diag.with_bytes = diag.not_submitted = diag.forgotten = 0;
		diag.wait_ms = 0;
		diag.last    = now;
	}
}

void BufferCache::ReadMemory(uint64_t vaddr, uint64_t size, bool is_write) {
	if (!GuestGpu::IsGpuThread() && CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported buffer readback from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	const auto fault_start = std::chrono::steady_clock::now();
	struct FaultTimer {
		std::chrono::steady_clock::time_point start;
		~FaultTimer() {
			g_diag_write_track.faults++;
			g_diag_write_track.fault_ms +=
			    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		}
	} fault_timer {fault_start};
	const char* walker = ShaderRecompiler::IR::SrtWalkerFaultClass();
	const char* site = is_write                   ? "game-write-fault"
	                   : g_diag_read_site != nullptr ? g_diag_read_site
	                   : walker != nullptr           ? walker
	                   : GuestGpu::IsGpuThread()     ? "gpu-thread-untagged"
	                                                 : "game-read-fault";
	DiagStack* captured = nullptr;
#ifdef _WIN32
	if (!is_write && g_diag_read_site == nullptr && GuestGpu::IsGpuThread()) {
		g_diag_pending_stack.count = CaptureStackBackTrace(1, 24, g_diag_pending_stack.frames.data(), nullptr);
		captured                   = &g_diag_pending_stack;
	}
#endif
	const auto queued_at  = std::chrono::steady_clock::now();
	const bool remote     = !GuestGpu::IsGpuThread();
	const bool gpu_waited = remote && MasterSemaphoreWaiting(); // the GPU thread waits on the GPU now
	const bool walker_read = walker != nullptr && !remote && !is_write;
	auto full = [this, vaddr, size, is_write, site, captured, queued_at, remote, gpu_waited, walker_read] {
		const auto started = std::chrono::steady_clock::now();
		struct WorkTimer {
			bool                                  remote;
			std::chrono::steady_clock::time_point started;
			bool                                  write;
			uint64_t                              copies_before;
			uint32_t                              needed = 0; // 0 nothing left to do, 1 GPU-written: settled or downloaded
			~WorkTimer() {
				if (!remote) return;
				const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
				g_diag_fault_latency.work_ms += ms;
				const auto kind = needed == 0u ? 0u : g_diag_downloads.copy_calls != copies_before ? 2u : 1u;
				g_diag_fault_latency.kind_count[write ? 1 : 0][kind]++;
				g_diag_fault_latency.kind_ms[write ? 1 : 0][kind] += ms;
			}
		} work_timer {remote, started, is_write, g_diag_downloads.copy_calls};
		if (remote) {
			const auto waited = std::chrono::duration<double, std::milli>(started - queued_at).count();
			g_diag_fault_latency.remote++;
			g_diag_fault_latency.queue_ms += waited;
			if (gpu_waited) g_diag_fault_latency.during_gpu_wait++, g_diag_fault_latency.during_gpu_wait_ms += waited;
		}
		g_diag_download_site  = site;
		g_diag_download_stack = captured;
		// Thread split: a window whose download the other thread still waits for.
		WaitOtherDownload(vaddr, size);
		SettleOtherDownload(vaddr, size);
		struct FaultCommand {
			bool previous, previous_walker;
			FaultCommand(bool remote, bool walker): previous(t_fault_command), previous_walker(t_walker_download) {
				t_fault_command   = remote;
				t_walker_download = walker;
			}
			~FaultCommand() {
				t_fault_command   = previous;
				t_walker_download = previous_walker;
			}
		} fault_command {remote, walker_read};
		DownloadTrackedNow(vaddr, size); // hot pages only
		if (is_write && !IsRegionRegistered(vaddr, size)) {
			return;
		}
		// Thread split: more than once if a download handed the renderer over and the other thread then
		// recorded GPU writes into the faulting pages (see the end of the loop).
		for (;;) {
		t_download_handed = false;
		auto& buffer = m_slot_buffers[FindBuffer(vaddr, size)];
		if (IsRegionGpuModified(vaddr, size)) {
			work_timer.needed = 1u;
			// A CPU access met GPU-written memory: the label readback takes its chunks from now on.
			NoteReadbackWanted(vaddr, size);
			// Tracked memory whose writers have all finished settles in one wide window: the
			// bitmap says which few pages to download, the rest only needs unprotecting.
			constexpr uint64_t TrackedWindowSize = uint64_t {32} << 20u;
			uint64_t           window            = DownloadWindowSize;
			if (m_write_track != nullptr && !WriteTrackOff() && !WideWindowOff() &&
			    m_tracked_ranges.Intersects(vaddr, size)) {
				const auto wide_start = std::max(Common::AlignDown(vaddr, TrackedWindowSize), buffer.CpuAddress());
				const auto wide_end   = std::min(wide_start + TrackedWindowSize, buffer.CpuAddress() + buffer.Size());
				const auto newest     = NewestLargeMark(Common::AlignDown(wide_start, uint64_t {32} << 12u),
				                                        Common::AlignUp(wide_end, uint64_t {32} << 12u));
				if (newest != 0u && newest < m_scheduler.CurrentTick() &&
				    wide_end <= ShaderRecompiler::WriteTrackCoverage) {
					window = TrackedWindowSize;
					g_diag_write_track.wide++;
				}
			}
			const auto start =
			    std::max(Common::AlignDown(vaddr, window), buffer.CpuAddress());
			const auto end = std::min(std::max(start + window, vaddr + size),
			                          buffer.CpuAddress() + buffer.Size());
			g_diag_download_write = is_write;
			const bool tracked_fault = m_tracked_ranges.Intersects(vaddr, size);
			g_diag_read_set.Note(vaddr, start, tracked_fault, is_write);
			if (!is_write && buffer.sparse && std::strcmp(site, "game-read-fault") == 0) NoteHeapReadFault(buffer, vaddr);
			if (!is_write) {
				const bool exact  = m_gpu_modified_ranges.Intersects(vaddr, size);
				const auto found  = g_diag_page_marker.find(vaddr >> 12u);
				auto&      entry  = g_diag_downloads.fault_programs[found != g_diag_page_marker.end() ? found->second.program : 0];
				(exact ? entry.first : entry.second)++;
				(exact ? g_diag_downloads.fault_exact : g_diag_downloads.fault_page_only)++;
			}
			// [diag] What the GPU wrote in the window, kept for the comparison after a game write fault.
			const bool     diag_faults = DiagWriteFaultsOn();
			DiagWriteFault diag_fault;
			if (diag_faults) {
				DiagWriteFaultsBeforeDownload(start, end);
				if (is_write) {
					diag_fault.start = start;
					diag_fault.end   = end;
					// The whole window as guest memory holds it before the download.
					diag_fault.ranges.emplace_back(start, end);
					diag_fault.before.resize(end - start);
					if (!Libs::LibKernel::Memory::TryReadBacking(start, diag_fault.before.data(), end - start)) {
						diag_fault.ranges.clear();
					}
				}
			}
			// Lazy readback: the window's other untracked GPU-written ranges are only brought where a CPU access
			// asked for their chunk; the pages of this access always are.
			const auto lazy_outer = t_lazy_download; // (of a download this one runs inside of)
			t_lazy_download       = {LazyReadbackOn() && LazyWindowsOn(), false, Common::AlignDown(vaddr, uint64_t {4096}),
			                         Common::AlignUp(vaddr + size, uint64_t {4096})};
			t_nest_allowed = remote && !t_no_handover;
			if (t_nest_allowed && is_write && NestRedoKnown(vaddr)) {
				t_nest_allowed = false;
				g_diag_nest_kept.fetch_add(1, std::memory_order_relaxed);
			}
			// Walker window batch: a walk's download leaves its publish in the batch, the other windows walks
			// downloaded lately join it, and one wait serves them all.
			const bool batching   = walker_read && window == DownloadWindowSize && BeginWalkerBatch(start, end);
			const bool downloaded = DownloadBufferMemory<false>(buffer, start, end - start);
			const bool lazy_left  = t_lazy_download.left;
			t_lazy_download       = lazy_outer;
			t_nest_allowed        = false;
			if (batching) FinishWalkerBatch(start, end);
			// (Operations executed inside the download are over: nothing meets its window as a pending one now.)
			if (!g_nested_download.active) g_nested_settle = {};
			if (downloaded) {
				if (t_download_handed) {
					// The other thread had the renderer during the download (or this thread went on with its
					// operations) and may have recorded GPU writes into the window since, or settled it already.
					SettleDownloaded(start, end);
					g_download_settle[g_gpu_thread_role].end.store(0u, std::memory_order_release);
				} else if (lazy_left) {
					// Ranges were left GPU-written in the window: only the pages between them are settled.
					SettleDownloaded(start, end);
				} else {
					DiagNoteUnmark(start, end - start, 6u, m_scheduler.CurrentTick());
					m_memory_tracker.UnmarkRegionAsGpuModified(start, end - start);
					RestoreLazy(start, end);
				}
				if (diag_faults && is_write && !diag_fault.ranges.empty()) {
					uint64_t total = 0;
					for (const auto& [b, e]: diag_fault.ranges) total += e - b;
					diag_fault.bytes.resize(total);
					uint64_t at       = 0;
					bool     readable = true;
					for (const auto& [b, e]: diag_fault.ranges) {
						readable = readable && Libs::LibKernel::Memory::TryReadBacking(b, diag_fault.bytes.data() + at, e - b);
						at += e - b;
					}
					diag_fault.time = std::chrono::steady_clock::now();
					if (readable && diag_fault.before.size() == total) {
						// What the download really brought: the bytes that differ from guest memory before it.
						uint64_t brought = 0;
						for (uint64_t i = 0; i < total; ++i) {
							const bool differs   = diag_fault.before[i] != diag_fault.bytes[i];
							diag_fault.before[i] = differs ? 1u : 0u;
							brought += differs ? 1u : 0u;
						}
						g_diag_write_faults.windows++;
						if (brought == 0u) {
							g_diag_write_faults.brought_nothing++;
						} else {
							diag_fault.brought = brought;
							g_diag_write_faults.open.push_back(std::move(diag_fault));
						}
					}
				}
			}
			if (diag_faults) DiagWriteFaultsTick();
			g_diag_download_write = false;
			if (!is_write && tracked_fault && TrackedReadbackEnabled()) MarkHot(vaddr, size);
		}
		if (is_write && t_download_handed && IsRegionGpuModified(vaddr, size)) {
			// The game's write comes after that GPU write, as if this fault had arrived after it: the
			// pages are downloaded again, this time keeping the renderer, and only then count as written
			// by the game.
			t_no_handover = true;
			g_diag_dl_again.fetch_add(1, std::memory_order_relaxed);
			if (remote && !DownloadPauseOn()) {
				NestRedoNote(vaddr);
				g_diag_nest_again.fetch_add(1, std::memory_order_relaxed);
			}
			continue;
		}
		break;
		}
		t_no_handover = false;
		if (is_write) {
			m_memory_tracker.MarkRegionAsCpuModified(vaddr, size);
			QueueBdaSync(vaddr, size);
		}
	};
	auto& gpu = m_scheduler.Context().GetGpu();
	if (remote && !is_write) {
		gpu.SendCommandSyncFast([this, vaddr, size] { return TryFastReadFault(vaddr, size); }, std::move(full));
	} else {
		gpu.SendCommandSync(std::move(full));
	}
}

BufferId BufferCache::FindBuffer(uint64_t vaddr, uint64_t size) {
	if (vaddr == 0) {
		return NULL_BUFFER_ID;
	}
	if (!GuestRange {vaddr, size}.Valid()) {
		{
			// [diag] Who asked: native stack as offsets from the executable's base.
			void*      frames[16] {};
			const auto count = CaptureStackBackTrace(0, 16, frames, nullptr);
			const auto base  = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
			std::string text;
			for (USHORT i = 0; i < count; ++i) text += fmt::format(" +0x{:x}", reinterpret_cast<uint64_t>(frames[i]) - base);
			std::fprintf(stderr, "[diag] invalid buffer discovery 0x%016llx size 0x%llx; stack:%s\n",
			             static_cast<unsigned long long>(vaddr), static_cast<unsigned long long>(size), text.c_str());
			std::fflush(stderr);
		}
		EXIT("BufferCache: invalid buffer discovery request\n");
	}
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner) {
		auto& buffer = m_slot_buffers[*owner];
		if (buffer.IsInBounds(vaddr, size)) {
			return *owner;
		}
	}
	return CreateBuffer(vaddr, size);
}

BufferCache::OverlapResult BufferCache::ResolveOverlaps(uint64_t vaddr, uint64_t size) {
	static constexpr int      StreamLeapThreshold = 16;
	static constexpr uint64_t StreamLeapSize      = CACHING_PAGESIZE * 128;

	auto       begin      = vaddr;
	auto       end        = vaddr + size;
	const auto find_first = [&](uint64_t address) {
		auto first = m_buffers.lower_bound(address);
		if (first != m_buffers.begin()) {
			const auto  previous = std::prev(first);
			const auto& buffer   = m_slot_buffers[previous->second];
			if (buffer.CpuAddress() + buffer.Size() > address) {
				first = previous;
			}
		}
		return first;
	};
	auto first           = find_first(begin);
	auto last            = first;
	int  stream_score    = 0;
	bool has_stream_leap = false;
	for (; last != m_buffers.end() && last->first < end; ++last) {
		const auto& buffer        = m_slot_buffers[last->second];
		const auto  buffer_begin  = buffer.CpuAddress();
		const auto  buffer_end    = buffer_begin + buffer.Size();
		const bool  expands_left  = buffer_begin < begin;
		const bool  expands_right = buffer_end > end;
		begin                     = std::min(begin, buffer_begin);
		end                       = std::max(end, buffer_end);
		if (!has_stream_leap && (stream_score += buffer.StreamScore()) > StreamLeapThreshold) {
			has_stream_leap = true;
			// Reserve space in the incoming stream's direction of growth.
			// The old buffer extending left of the request predicts growth to the right, and vice versa.
			if (expands_left) {
				end += std::min(StreamLeapSize, (vaddr < LOWER_ADDRESS_SIZE ? LOWER_ADDRESS_SIZE
				                                       : LibKernel::Memory::kExtendedMemoryBase +
				                                             LibKernel::Memory::kExtendedMemorySize) - end);
			}
			if (expands_right) {
				const auto minimum = vaddr < LOWER_ADDRESS_SIZE
				                         ? CACHING_PAGESIZE * 2
				                         : LibKernel::Memory::kExtendedMemoryBase;
				if (begin > minimum) {
					begin -= std::min(StreamLeapSize, begin - minimum);
				}
				first = find_first(begin);
				begin = std::min(begin, first->first);
			}
		}
	}
	return {first, last, begin, end, has_stream_leap};
}

void BufferCache::JoinOverlap(BufferId new_id, BufferId overlap_id, bool accumulate_stream_score) {
	const DiagGpuScope gpu_scope(m_scheduler, "buffer merges");
	auto& new_buffer = m_slot_buffers[new_id];
	auto& overlap    = m_slot_buffers[overlap_id];
	if (accumulate_stream_score) {
		new_buffer.IncreaseStreamScore(overlap.StreamScore() + 1);
	}
	// The merged buffer gets the old one's contents by a copy in this command buffer.
	NoteCacheModification(overlap.CpuAddress(), overlap.Size(), m_scheduler.CurrentTick());
	OverlapNoteCopy(overlap.CpuAddress(), overlap.Size(), false);
	OverlapNoteCopy(overlap.CpuAddress(), overlap.Size(), true);
	new_buffer.CopyFrom(m_scheduler.Current(), overlap, 0,
	                    overlap.CpuAddress() - new_buffer.CpuAddress(), overlap.Size());
	DeleteBuffer(overlap_id);
}

BufferId BufferCache::CreateBuffer(uint64_t vaddr, uint64_t size) {
	m_buffer_generation++;
	const auto end = Common::AlignUp(vaddr + size, CACHING_PAGESIZE);
	vaddr = Common::AlignDown(vaddr, CACHING_PAGESIZE);
	size               = end - vaddr;
	const auto overlap = ResolveOverlaps(vaddr, size);

	constexpr uint64_t SharedMinimumSize = uint64_t {1} << 30u;
	const auto         flags             = AllFlags | vk::BufferUsageFlagBits::eShaderDeviceAddress;
	const auto         length            = overlap.end - overlap.begin;
	BufferId           id {};
	bool               created = false;
	if (length >= SharedMinimumSize && !SharedHeapEnabled(m_graphics) && SparseHeapEnabled(m_graphics)) {
		if (auto* backing = Libs::LibKernel::Memory::FindContiguousBacking(overlap.begin, length); backing != nullptr) {
			id = m_slot_buffers.insert(m_graphics, m_scheduler, overlap.begin, flags, length, backing, Buffer::SparseTag {});
			if (m_slot_buffers[id].Handle() != nullptr) {
				m_slot_buffers[id].sparse = true;
				created                   = true;
			} else {
				m_slot_buffers.erase(id);
			}
		}
	}
	if (!created && length >= SharedMinimumSize && SharedHeapEnabled(m_graphics)) {
		if (auto* backing = Libs::LibKernel::Memory::FindContiguousBacking(overlap.begin, length); backing != nullptr) {
			id = m_slot_buffers.insert(m_graphics, m_scheduler, overlap.begin, flags, length, backing);
			if (m_slot_buffers[id].Handle() != nullptr) {
				m_slot_buffers[id].shared = true;
				created                   = true;
			} else {
				m_slot_buffers.erase(id);
			}
		} else {
			std::fprintf(stderr, "[diag] shared buffer 0x%llx size 0x%llx: guest bytes not one backing run\n",
			             static_cast<unsigned long long>(overlap.begin), static_cast<unsigned long long>(length));
		}
	}
	if (!created)
		id = m_slot_buffers.insert(m_graphics, m_scheduler, MemoryUsage::DeviceLocal, overlap.begin, flags, length);
	const auto& buffer = m_slot_buffers[id];
	SetVulkanObjectNameF(m_graphics.device, buffer.Handle(),
	                     "Kyty.GameBuffer[guest=0x{:016x} size=0x{:x}]", overlap.begin,
	                     overlap.end - overlap.begin);
	for (auto it = overlap.first; it != overlap.last;) {
		const auto old_id = (it++)->second;
		JoinOverlap(id, old_id, !overlap.has_stream_leap);
	}
	Register(id);
	return id;
}

bool BufferCache::SynchronizeBuffer(Buffer& buffer, uint64_t vaddr, uint64_t size, bool is_written,
                                    bool is_texel_buffer, bool skip_hot) {
	// [diag] One call in 32 is timed and counts 32 times: this runs ~600,000 times a second, and
	// the two clock reads were a third of what the function cost.
	static uint32_t diag_sample = 0;
	const bool      diag_timed  = (++diag_sample & 31u) == 0u;
	struct DiagSyncScope {
		std::chrono::steady_clock::time_point start;
		uint64_t                              size;
		bool                                  written;
		bool                                  timed;
		~DiagSyncScope() {
			static constexpr std::array<uint64_t, 5> Edges {64ull << 10u, 1ull << 20u, 16ull << 20u, 256ull << 20u,
			                                                1ull << 30u};
			size_t b = 0;
			while (b < Edges.size() && size >= Edges[b]) ++b;
			g_diag_sync.calls[written ? 1 : 0][b]++;
			if (timed)
				g_diag_sync.ms[written ? 1 : 0][b] +=
				    32.0 * std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		}
	} diag_scope {diag_timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {}, size,
	              is_written, diag_timed};
	std::vector<vk::BufferCopy> copies;
	uint64_t                    total_size = 0;
	const bool shared = buffer.shared; // the GPU reads the guest's bytes themselves
	m_memory_tracker.ForEachUploadRange(
	    vaddr, size, is_written,
	    [&](uint64_t address, uint64_t bytes) noexcept {
		    g_diag_sync_uploaded = true;
		    if (shared) {
			    g_diag_shared.skipped_uploads++;
			    g_diag_shared.skipped_upload_bytes += bytes;
			    return;
		    }
		    if (buffer.sparse && buffer.AnyGranuleShared(buffer.Offset(address), bytes)) {
			    // Copy only the parts on VRAM granules; shared ones are the guest's bytes already.
			    const auto granule = buffer.GranuleSize();
			    for (uint64_t at = address; at < address + bytes;) {
				    const auto next = std::min(address + bytes, Common::AlignDown(at - buffer.CpuAddress(), granule) +
				                                                    granule + buffer.CpuAddress());
				    if (buffer.IsGranuleShared(buffer.Offset(at))) {
					    g_diag_sparse.skipped_copies++;
				    } else {
					    copies.emplace_back(total_size, buffer.Offset(at), next - at);
					    total_size += next - at;
				    }
				    at = next;
			    }
			    return;
		    }
		    copies.emplace_back(total_size, buffer.Offset(address), bytes);
		    total_size += bytes;
	    },
	    [&]() noexcept {
		    const BufferUpload upload {&buffer, copies.size()};
		    UploadCopies({&upload, 1}, copies, total_size);
	    },
	    skip_hot);
	if (is_texel_buffer && !is_written) {
		return SynchronizeBufferFromImage(buffer, vaddr, size);
	}
	return false;
}

void BufferCache::UploadCopies(std::span<const BufferUpload> uploads,
                               std::span<vk::BufferCopy> copies, uint64_t total_size) {
	if (copies.empty()) {
		return;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferUploadBytes, total_size);

	const auto source = UploadMemory(
	    m_graphics, m_scheduler, m_staging_buffer, total_size, 4,
	    vk::BufferUsageFlagBits::eTransferSrc, [&](uint8_t* mapped, uint64_t base_offset) {
		    size_t first = 0;
		    for (const auto& upload: uploads) {
			    for (auto& copy: copies.subspan(first, upload.end - first)) {
				    const auto address = upload.buffer->CpuAddress() + copy.dstOffset;
				    if (!LibKernel::Memory::CopySparseMemory(address, mapped + copy.srcOffset,
					                                         copy.size)) {
					    EXIT("BufferCache: failed to read sparse guest buffer memory\n");
				    }
				    copy.srcOffset += base_offset;
			    }
			    first = upload.end;
		    }
	    });
	{
		const auto tick  = m_scheduler.CurrentTick();
		size_t     first = 0;
		for (const auto& upload: uploads) {
			for (const auto& copy: copies.subspan(first, upload.end - first)) {
				NoteCacheModification(upload.buffer->CpuAddress() + copy.dstOffset, copy.size, tick);
				OverlapNoteCopy(upload.buffer->CpuAddress() + copy.dstOffset, copy.size, true);
			}
			first = upload.end;
		}
	}
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const CommandBufferPlainScope plain_scope; // an upload leaves a command buffer of plain compute work plain
	const DiagGpuScope            gpu_scope(m_scheduler, "uploads");
	const auto              native = command.Handle();
	const vk::MemoryBarrier before {
	    .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite |
		                 vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
	    .dstAccessMask = vk::AccessFlagBits::eTransferWrite};
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
	                       vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion,
	                       1, &before, 0, nullptr, 0, nullptr);
	size_t first = 0;
	for (const auto& upload: uploads) {
		native.copyBuffer(source.first->Handle(), upload.buffer->Handle(),
		                  static_cast<uint32_t>(upload.end - first), copies.data() + first);
		first = upload.end;
	}
	const vk::MemoryBarrier after {.srcAccessMask = vk::AccessFlagBits::eTransferWrite,
	                               .dstAccessMask = vk::AccessFlagBits::eMemoryRead |
	                                                vk::AccessFlagBits::eMemoryWrite};
	native.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                       vk::PipelineStageFlagBits::eAllCommands,
	                       vk::DependencyFlagBits::eByRegion, 1, &after, 0, nullptr, 0, nullptr);
}

std::pair<Buffer*, uint64_t> BufferCache::ObtainBuffer(uint64_t vaddr, uint64_t size,
                                                       bool is_written, bool is_texel_buffer,
                                                       BufferId id, bool tracked) {
	EXIT_IF(!(GuestRange {vaddr, size}.Valid()));
	ServeFastRequests(); // guest read faults that only need unprotecting
	if (is_written) ForgetKnownDwords(vaddr, size);
	if (is_written) NoteCacheModification(vaddr, size, m_scheduler.CurrentTick());
	OverlapNoteBuffer(vaddr, size, is_written);

	if (!is_written && size <= CACHING_PAGESIZE &&
	    !m_memory_tracker.IsRegionGpuModified(vaddr, size) &&
	    m_memory_tracker.IsRegionCpuModified(vaddr, size)) {
		// Within one draw window the guest has no signal to rewrite the range. A copy made in this
		// tick at most an eighth of a lap ago is nearly a lap ahead of the ring's writes, like a
		// fresh copy, even if the draw's preparation submits the tick.
		auto& copy = m_stream_copies[(vaddr * 0x9e3779b97f4a7c15ull) >> (64u - STREAM_COPY_BITS)];
		const auto tick = m_scheduler.CurrentTick();
		if (copy.vaddr == vaddr && copy.size == size && copy.window == m_draw_window &&
		    copy.tick == tick &&
		    m_stream_buffer.Position() - copy.position <= m_stream_buffer.Size() / 8) {
			return {&m_stream_buffer, copy.offset};
		}
		const auto alignment = std::max<uint64_t>(
		    m_graphics.physical_device_properties.limits.minUniformBufferOffsetAlignment, 1);
		auto [mapped, offset] = m_stream_buffer.Map(size, alignment, false);
		if (mapped != nullptr) {
			if (!LibKernel::Memory::CopySparseMemory(vaddr, mapped, size)) {
				EXIT("BufferCache: failed to read sparse guest buffer memory\n");
			}
			m_stream_buffer.Commit();
			copy = {vaddr, size, m_draw_window, tick, offset, m_stream_buffer.Position()};
			return {&m_stream_buffer, offset};
		}
	}

	// A read binding repeated within the draw window (three in four are: the passes of a split
	// dispatch and the stages of a draw bind the same buffers): the first one uploaded what the
	// CPU wrote, and within the window the guest has no signal to rewrite the range, as for the
	// stream copies above. Not remembered: bindings over an image (its content can change
	// between two bindings); forgotten when a buffer or an image comes or goes.
	const uint64_t memo_size       = size | (is_texel_buffer ? uint64_t {1} << 63u : 0u);
	const uint64_t memo_generation = m_buffer_generation + m_texture_cache.m_register_generation;
	auto& memo = m_bind_memo[((vaddr ^ (memo_size << 20u)) * 0x9e3779b97f4a7c15ull) >> (64u - BIND_MEMO_BITS)];
	const bool use_memo = !is_written && BindMemoEnabled();
	if (use_memo && memo.vaddr == vaddr && memo.size == memo_size && memo.window == m_draw_window &&
	    memo.generation == memo_generation) {
		g_diag_bind_memo.memo_hits++;
		return {memo.buffer, memo.buffer->Offset(vaddr)};
	}
	m_sync_found_image = false;
	bool diag_window_hit = false, diag_any_hit = false;
	if (!is_written) {
		struct Shadow {
			uint64_t vaddr, size, window, generation;
		};
		static std::array<Shadow, 1u << 14u> shadow {};
		auto& slot = shadow[((vaddr ^ (size << 20u)) * 0x9e3779b97f4a7c15ull) >> 50u];
		diag_any_hit    = slot.vaddr == vaddr && slot.size == size && slot.generation == m_buffer_generation;
		diag_window_hit = diag_any_hit && slot.window == m_draw_window;
		slot            = {vaddr, size, m_draw_window, m_buffer_generation};
		auto& d = g_diag_bind_memo;
		d.reads++;
		d.texel += is_texel_buffer ? 1 : 0;
		d.window_hits += diag_window_hit ? 1 : 0;
		d.any_hits += diag_any_hit ? 1 : 0;
		if (d.last_window != m_draw_window) {
			d.last_window = m_draw_window;
			d.windows++;
		}
		g_diag_sync_uploaded = false;
	}
	if (IsBufferInvalid(id) || !m_slot_buffers[id].IsInBounds(vaddr, size)) {
		id = FindBuffer(vaddr, size);
	}
	auto& buffer = m_slot_buffers[id];
	TouchBuffer(buffer);
	// Phase 3b: a tracked binding leaves hot pages readable (write-protected only); their GPU writes
	// reach guest memory through the collector at the next label.
	const bool collect = is_written && tracked && TrackedReadbackEnabled();
	if (is_written && tracked && LazyProtectEnabled()) {
		// New pages join lazy protection (clean ones lose read protection now, GPU-dirty ones after
		// their download); the bitmap of the binding is scanned at the next completion signal.
		std::vector<std::pair<uint64_t, uint64_t>> fresh;
		uint64_t                                   at = vaddr;
		m_lazy_ranges.ForEachInRange(vaddr, size, [&](uint64_t first, uint64_t last) {
			if (at < first) fresh.emplace_back(at, first);
			at = std::max(at, last);
		});
		if (at < vaddr + size) fresh.emplace_back(at, vaddr + size);
		for (const auto& [b, e]: fresh) {
			m_lazy_ranges.Add(b, e - b);
			SetUnprotectedClean(b, e);
			g_diag_lazy.unprotected_binds++;
		}
		m_lazy_pending.Add(vaddr, size);
	}
	(void)SynchronizeBuffer(buffer, vaddr, size, is_written, is_texel_buffer, collect);
	if (use_memo && !m_sync_found_image &&
	    memo_generation == m_buffer_generation + m_texture_cache.m_register_generation) {
		memo = {vaddr, memo_size, m_draw_window, memo_generation, &buffer};
	}
	if (!is_written && g_diag_sync_uploaded) {
		g_diag_bind_memo.window_hits_uploading += diag_window_hit ? 1 : 0;
		g_diag_bind_memo.any_hits_uploading += diag_any_hit ? 1 : 0;
	}
	if (is_written && (buffer.shared || buffer.sparse)) m_scheduler.RequestHostReadBarrier();
	if (is_written) {
		if (tracked) {
			// Bytes an untracked writer modified since their last download keep needing it: the
			// bitmap has no bits for those writes. Only the rest of the binding becomes tracked.
			std::vector<std::pair<uint64_t, uint64_t>> untracked;
			m_gpu_modified_ranges.ForEachInRange(vaddr, size, [&](uint64_t start, uint64_t end) {
				uint64_t at = start;
				m_tracked_ranges.ForEachInRange(start, end - start, [&](uint64_t first, uint64_t last) {
					if (at < first) untracked.emplace_back(at, first);
					at = std::max(at, last);
				});
				if (at < end) untracked.emplace_back(at, end);
			});
			// The binding becomes tracked except those pieces. Adding the rest piece by piece leaves
			// the set untouched when it already is so (the usual case: the same binding again),
			// where adding all and cutting the pieces out split and merged map nodes every time.
			if (TrackedAddGapsEnabled()) {
				uint64_t at = vaddr;
				for (const auto& [start, end]: untracked) {
					if (at < start) m_tracked_ranges.Add(at, start - at);
					at = std::max(at, end);
				}
				if (at < vaddr + size) m_tracked_ranges.Add(at, vaddr + size - at);
			} else {
				m_tracked_ranges.Add(vaddr, size);
				for (const auto& [start, end]: untracked) m_tracked_ranges.Subtract(start, end - start);
			}
			m_scheduler.RequestHostReadBarrier();
			if (collect) m_collect_ranges.Add(vaddr, size);
			g_diag_write_track.untracked_kept += untracked.size();
		} else {
			m_tracked_ranges.Subtract(vaddr, size);
			if (HonestLabelsEnabled() && size <= (uint64_t {4} << 20u)) m_unstamped_readback.emplace_back(vaddr, size);
		}
		if (collect && !m_hot_pages.empty()) {
			AddGpuModifiedExceptHot(vaddr, size); // like the tracker, which left them clean
		} else {
			m_gpu_modified_ranges.Add(vaddr, size);
		}
		ForgetColorMetadataChecks(vaddr, size);
		DiagNoteGpuWrite(vaddr, size, m_scheduler.CurrentTick());
		DiagEventNote('W', vaddr, vaddr + size, m_scheduler.CurrentTick(), tracked ? 1u : 0u);
	}
	return {&buffer, buffer.Offset(vaddr)};
}

std::pair<Buffer*, uint64_t> BufferCache::ObtainBufferForImage(uint64_t vaddr, uint64_t size) {
	const auto* owner = m_page_table.Find(vaddr >> PageTable::kPageBits);
	if (owner != nullptr && *owner) {
		auto& buffer = m_slot_buffers[*owner];
		if (buffer.IsInBounds(vaddr, size)) {
			TouchBuffer(buffer);
			(void)SynchronizeBuffer(buffer, vaddr, size, false, false);
			return {&buffer, buffer.Offset(vaddr)};
		}
	}
	if (IsRegionGpuModified(vaddr, size)) {
		return ObtainBuffer(vaddr, size, false, false);
	}

	return UploadMemory(m_graphics, m_scheduler, m_staging_buffer, size, 16,
	    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eStorageBuffer,
	    [&](uint8_t* mapped, uint64_t) {
		if (!Libs::LibKernel::Memory::TryReadSparseBacking(vaddr, mapped, size)) {
			EXIT("BufferCache: failed to read mapped guest image backing\n");
		}
	});
}

// The buffer cache whose known fill values the walker asks for (KnownGpuDword below).
BufferCache* g_known_dword_cache = nullptr;
// [diag] Known fill values kept and dropped, per 2 s (reported with the GPU-timeline copies).
struct DiagKnownDwords {
	uint64_t added = 0, dropped = 0;
} g_diag_known_dwords;

// [diag] The last GPU-timeline copies and fills that ran on the GPU (DMA_DATA): destination, and whether
// the CPU could have known the result (source without GPU-written bytes, destination without pending
// ones). Kinds: 1 copy the CPU could mirror, 2 other copy, 3 fill with nothing pending, 4 other fill.
namespace {
struct DiagGpuCopy {
	uint64_t dst = 0, size = 0;
	int      kind = 0;
};
std::array<DiagGpuCopy, 8192> g_diag_gpu_copies {};
size_t                        g_diag_gpu_copy_next = 0;
struct DiagGpuCopyCounts {
	uint64_t cpu_copies = 0, cpu_fills = 0;
	std::array<uint64_t, 5> gpu {}, bytes {};
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_diag_gpu_copy_counts;
void DiagNoteGpuCopy(uint64_t dst, uint64_t size, int kind) {
	g_diag_gpu_copies[g_diag_gpu_copy_next++ % g_diag_gpu_copies.size()] = {dst, size, kind};
	auto& d = g_diag_gpu_copy_counts;
	d.gpu[kind]++;
	d.bytes[kind] += size;
}
void DiagGpuCopyReport() {
	auto& d = g_diag_gpu_copy_counts;
	if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] gpu-timeline copies 2s: on the CPU %llu copies, %llu fills; on the GPU: %llu copies the CPU "
		             "could mirror (%llu B), %llu other copies (%llu B), %llu fills with nothing pending (%llu B), %llu other "
		             "fills (%llu B)\n",
		             (unsigned long long)d.cpu_copies, (unsigned long long)d.cpu_fills, (unsigned long long)d.gpu[1],
		             (unsigned long long)d.bytes[1], (unsigned long long)d.gpu[2], (unsigned long long)d.bytes[2],
		             (unsigned long long)d.gpu[3], (unsigned long long)d.bytes[3], (unsigned long long)d.gpu[4],
		             (unsigned long long)d.bytes[4]);
		std::fprintf(stderr, "[diag] known fill values 2s: %llu DWORDs noted, %llu dropped (overwritten or downloaded)\n",
		             (unsigned long long)g_diag_known_dwords.added, (unsigned long long)g_diag_known_dwords.dropped);
		g_diag_known_dwords = {};
		d      = {};
		d.last = now;
	}
}
} // namespace
int DiagGpuCopyCovers(uint64_t address) {
	const auto count = std::min(g_diag_gpu_copy_next, g_diag_gpu_copies.size());
	for (size_t i = 0; i < count; ++i) { // newest first
		const auto& copy = g_diag_gpu_copies[(g_diag_gpu_copy_next - 1u - i) % g_diag_gpu_copies.size()];
		if (address >= copy.dst && address < copy.dst + copy.size) return copy.kind;
	}
	return 0;
}

void BufferCache::FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds) {
	const CommandBufferPlainScope overlap_scope; // a fill of a known range
	const DiagGpuScope            gpu_scope(m_scheduler, "dma fills");
	if (is_gds) OverlapNoteShared("GDS");
	else OverlapNoteBuffer(vaddr, size, true);
	if ((vaddr & 3u) != 0 || size == 0 || (size & 3u) != 0 || size > UINT64_MAX - vaddr) {
		EXIT("BufferCache: fill range must be dword aligned\n");
	}
	if (is_gds) {
		if (vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - vaddr) {
			EXIT("BufferCache: GDS fill range is out of bounds\n");
		}
		m_gds_buffer.Fill(vaddr, size, value);
		return;
	}
	if (vaddr == 0) {
		EXIT("BufferCache: invalid fill memory address\n");
	}
	(void)m_texture_cache.ClearMeta(vaddr);
	if (!IsRegionGpuModified(vaddr, size)) {
		(void)m_scheduler.Context().InvalidateMemory(vaddr, size);
		auto* destination = reinterpret_cast<uint32_t*>(vaddr);
		std::fill(destination, destination + size / sizeof(uint32_t), value);
		g_diag_gpu_copy_counts.cpu_fills++;
		DiagGpuCopyReport();
		return;
	}
	DiagNoteGpuCopy(vaddr, size, m_gpu_modified_ranges.Intersects(vaddr, size) ? 4 : 3);
	DiagGpuCopyReport();

	m_texture_cache.InvalidateMemoryFromGPU(vaddr, size);
	auto [dst, dst_offset] = ObtainBuffer(vaddr, size, true, true);
	dst->Fill(dst_offset, size, value);
	StampWrites();
	// The fill is now the newest write of these bytes, and its value is known here.
	constexpr uint64_t KnownFillMaxBytes = 64;
	if (size <= KnownFillMaxBytes && m_gpu_modified_ranges.Contains(vaddr, size)) {
		for (uint64_t at = vaddr; at < vaddr + size; at += sizeof(uint32_t)) m_known_dwords[at] = value;
		g_diag_known_dwords.added += size / sizeof(uint32_t);
	}
}

void BufferCache::ForgetKnownDwords(uint64_t vaddr, uint64_t size) {
	if (m_known_dwords.empty()) return;
	const auto begin = m_known_dwords.lower_bound(vaddr & ~uint64_t {3});
	auto       end   = begin;
	while (end != m_known_dwords.end() && end->first < vaddr + size) ++end;
	if (begin == end) return;
	g_diag_known_dwords.dropped += static_cast<uint64_t>(std::distance(begin, end));
	m_known_dwords.erase(begin, end);
}

bool BufferCache::KnownGpuDword(uint64_t vaddr, uint32_t& value) {
	if ((vaddr & 3u) != 0u || m_known_dwords.empty()) return false;
	const auto found = m_known_dwords.find(vaddr);
	if (found == m_known_dwords.end() || !m_gpu_modified_ranges.Contains(vaddr, sizeof(uint32_t))) return false;
	value = found->second;
	return true;
}

// For a queue yield: whether reading GPU-written bytes now would wait for the GPU, and if so the
// tick whose completion makes them readable. Everything recorded so far is submitted first (the
// writer may be in the open command buffer), as the synchronizing read would do.
bool QueueYieldFlush(uint64_t& tick) {
	if (g_known_dword_cache == nullptr || !GuestGpu::IsGpuThread()) return false;
	return g_known_dword_cache->YieldFlush(tick);
}

bool BufferCache::YieldFlush(uint64_t& tick) {
	const auto recorded = m_scheduler.CurrentTick();
	// Worth yielding only behind a backlog: when everything submitted earlier is done, the wait is
	// just the open command buffer's own work (measured: yielding for those short waits used up the
	// other queue's ready work and left the long waits with nothing to overlap).
	if (recorded < 2u || m_scheduler.IsFree(recorded - 1u)) return false;
	m_scheduler.Flush();
	const auto target = m_scheduler.CurrentTick() > recorded ? recorded : recorded - 1u;
	if (target == 0u || m_scheduler.IsFree(target)) return false; // already done: no wait to avoid
	tick = target;
	return true;
}

bool KnownGpuDword(uint64_t vaddr, uint32_t& value) {
	return g_known_dword_cache != nullptr && GuestGpu::IsGpuThread() && g_known_dword_cache->KnownGpuDword(vaddr, value);
}

void BufferCache::CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
                             bool src_gds) {
	// Second host queue, overlap: a copy between known ranges (the GDS is shared by the queues).
	const CommandBufferPlainScope overlap_scope;
	const DiagGpuScope            gpu_scope(m_scheduler, "dma copies");
	if (dst_gds || src_gds) OverlapNoteShared("GDS");
	if (!dst_gds) OverlapNoteBuffer(dst_vaddr, size, true);
	if (!src_gds) OverlapNoteBuffer(src_vaddr, size, false);
	const bool dst_memory = !dst_gds;
	const bool src_memory = !src_gds;
	if ((dst_memory && dst_vaddr == 0) || (src_memory && src_vaddr == 0) || size == 0 ||
	    ((dst_gds || src_gds) && ((dst_vaddr | src_vaddr | size) & 3u) != 0) ||
	    size > UINT64_MAX - dst_vaddr || size > UINT64_MAX - src_vaddr || (dst_gds && src_gds) ||
	    (dst_gds && (dst_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - dst_vaddr)) ||
	    (src_gds && (src_vaddr > m_gds_buffer.Size() || size > m_gds_buffer.Size() - src_vaddr))) {
		EXIT("BufferCache: invalid copy range, src=0x%016" PRIx64 " dst=0x%016" PRIx64
		     " size=0x%016" PRIx64 " src_gds=%d dst_gds=%d\n",
		     src_vaddr, dst_vaddr, size, static_cast<int>(src_gds), static_cast<int>(dst_gds));
	}
	// A copy into whole levels of a GPU-written image lands on its GPU contents, not stale guest
	// bytes, while no buffer holds the range.
	if (src_memory && dst_memory && !IsRegionRegistered(dst_vaddr, size) &&
	    m_texture_cache.CopyToImage(dst_vaddr, src_vaddr, size)) {
		return;
	}
	if (src_memory && dst_memory && !IsRegionGpuModified(dst_vaddr, size) &&
	    !IsRegionGpuModified(src_vaddr, size) && !m_texture_cache.FindImageFromRange(src_vaddr, size)) {
		std::memcpy(reinterpret_cast<void*>(dst_vaddr), reinterpret_cast<const void*>(src_vaddr),
		            size);
		g_diag_gpu_copy_counts.cpu_copies++;
		DiagGpuCopyReport();
		return;
	}
	if (dst_memory) {
		const bool mirror = src_memory && !m_gpu_modified_ranges.Intersects(src_vaddr, size) && !IsHot(src_vaddr, size) &&
		                    !m_gpu_modified_ranges.Intersects(dst_vaddr, size) &&
		                    !m_texture_cache.FindImageFromRange(src_vaddr, size);
		DiagNoteGpuCopy(dst_vaddr, size, mirror ? 1 : 2);
		DiagGpuCopyReport();
	}

	auto& command = m_scheduler.Current();
	if (dst_memory) {
		m_texture_cache.InvalidateMemoryFromGPU(dst_vaddr, size);
	}
	const auto src_id      = src_memory ? FindBuffer(src_vaddr, size) : BufferId {};
	const auto dst_id      = dst_memory ? FindBuffer(dst_vaddr, size) : BufferId {};
	auto [src, src_offset] = src_memory ? ObtainBuffer(src_vaddr, size, false, true, src_id)
	                                    : std::pair {&m_gds_buffer, src_vaddr};
	auto [dst, dst_offset] = dst_memory ? ObtainBuffer(dst_vaddr, size, true, true, dst_id)
	                                    : std::pair {&m_gds_buffer, dst_vaddr};
	dst->CopyFrom(command, *src, src_offset, dst_offset, size);
	StampWrites();
}

bool BufferCache::IsRegionRegistered(uint64_t vaddr, uint64_t size) {
	if (!GuestRange {vaddr, size}.Valid()) {
		EXIT("BufferCache: invalid registered-region query\n");
	}
	// Cached buffers are ordered and non-overlapping. The last buffer beginning before the query
	// end is therefore the only possible intersection.
	const auto candidate = m_buffers.lower_bound(vaddr + size);
	if (candidate == m_buffers.begin()) {
		return false;
	}
	const auto& [address, id] = *std::prev(candidate);
	return address + m_slot_buffers[id].Size() > vaddr;
}

void BufferCache::MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0) {
			m_checked_color_metadata[slot].Add(vaddr, size);
		}
	}
}

bool BufferCache::IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const {
	for (uint32_t slot = 0; slot < m_checked_color_metadata.size(); slot++) {
		if ((keys & (1u << slot)) != 0 && !m_checked_color_metadata[slot].Contains(vaddr, size)) {
			return false;
		}
	}
	return true;
}

void BufferCache::ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size) {
	for (auto& checked: m_checked_color_metadata) {
		checked.Subtract(vaddr, size);
	}
}

bool BufferCache::IsRegionGpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionGpuModified(vaddr, size);
}

bool BufferCache::HasGpuDirtyBytes(uint64_t vaddr, uint64_t size) {
	WaitOtherDownload(vaddr, size); // "no": only once the bytes of a waiting download are in guest memory
	return m_gpu_modified_ranges.Intersects(vaddr, size);
}

bool BufferCache::HasOnlyGpuDirtyBytes(uint64_t vaddr, uint64_t size) {
	WaitOtherDownload(vaddr, size);
	return m_gpu_modified_ranges.Contains(vaddr, size);
}

bool BufferCache::IsRegionCpuModified(uint64_t vaddr, uint64_t size) {
	return m_memory_tracker.IsRegionCpuModified(vaddr, size);
}

void BufferCache::RunGarbageCollector() {
	struct Block {
		uint32_t& count;
		explicit Block(uint32_t& c): count(c) { ++count; }
		~Block() { --count; }
	} block {m_fast_fault_blocked}; // its asynchronous downloads publish after a wait
	const auto tick = m_gc_tick++;
	if (m_graphics.CanReportMemoryUsage()) {
		m_total_used_memory = m_graphics.GetDeviceMemoryUsage();
	}
	if (m_total_used_memory < m_trigger_gc_memory) {
		return;
	}

	const bool     aggressive = m_total_used_memory >= m_critical_gc_memory;
	const uint64_t age        = std::min<uint64_t>(aggressive ? 80 : 160, tick);
	const size_t   limit      = aggressive ? 64 : 32;

	std::vector<BufferId> dirty_buffers;
	size_t                retire_count = 0;
	m_lru_cache.ForEachItemBelow(tick - age, [&](BufferId id) {
		auto& buffer = m_slot_buffers[id];
		m_memory_tracker.ValidateGpuDirtyOwnership(m_gpu_modified_ranges, buffer.CpuAddress(),
		                                           buffer.Size(), "garbage collection");
		const bool dirty = m_memory_tracker.IsRegionGpuModified(buffer.CpuAddress(), buffer.Size());
		if (dirty && !aggressive) {
			return false;
		}
		if (dirty) {
			EXIT_NOT_IMPLEMENTED(!DownloadBufferMemory<true>(buffer, buffer.CpuAddress(), buffer.Size()));
			dirty_buffers.push_back(id);
		} else {
			m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
			DeleteBuffer(id);
			Common::DebugCounters::Add(Common::DebugCounters::Counter::BufferEvictions);
		}
		return ++retire_count == limit;
	});
	if (dirty_buffers.empty()) {
		return;
	}

	// Publish all queued downloads before releasing their tracked pages and owners.
	const auto completion_tick = m_scheduler.CurrentTick();
	m_scheduler.Wait(completion_tick);
	m_scheduler.WaitPriorityOperations(completion_tick);
	for (const auto id: dirty_buffers) {
		auto& buffer = m_slot_buffers[id];
		DiagNoteUnmark(buffer.CpuAddress(), buffer.Size(), 7u, m_scheduler.CurrentTick());
		m_memory_tracker.UnmarkRegionAsGpuModified(buffer.CpuAddress(), buffer.Size());
		m_memory_tracker.MarkRegionAsCpuModified(buffer.CpuAddress(), buffer.Size());
		Unregister(id);
		m_slot_buffers.erase(id);
	}
}

void BufferCache::ProcessFaultBuffer() {
	m_fault_manager.ProcessFaultBuffer();
}

void BufferCache::QueueBdaSync(uint64_t vaddr, uint64_t size) {
	const auto begin = Common::AlignDown(vaddr, TRACKER_PAGE_SIZE);
	const auto end   = Common::AlignUp(vaddr + size, TRACKER_PAGE_SIZE);
	std::lock_guard lock(m_bda_sync_mutex);
	m_bda_sync.Add(begin, end - begin);
}

void BufferCache::SynchronizeBda(const RangeSet& mapped) {
	const auto queued = [this] {
		std::lock_guard lock(m_bda_sync_mutex);
		return std::exchange(m_bda_sync, {});
	}();
	std::vector<vk::BufferCopy> copies;
	std::vector<BufferUpload>   uploads;
	uint64_t                    total_size = 0;
	queued.ForEach([&](uint64_t begin, uint64_t end) {
		mapped.ForEachInRange(begin, end - begin, [&](uint64_t start, uint64_t finish) {
			auto it = m_buffers.upper_bound(start);
			if (it != m_buffers.begin()) {
				--it;
			}
			for (; it != m_buffers.end() && it->first < finish; ++it) {
				auto&      buffer = m_slot_buffers[it->second];
				const auto first  = std::max(buffer.CpuAddress(), start);
				const auto last   = std::min(buffer.CpuAddress() + buffer.Size(), finish);
				if (first < last) {
					// Reads follow every range's protection; a write in between re-queues its page.
					m_memory_tracker.ForEachUploadRange(
					    first, last - first, false,
					    [&](uint64_t address, uint64_t bytes) noexcept {
						    if (uploads.empty() || uploads.back().buffer != &buffer) {
							    uploads.push_back({&buffer, 0});
						    }
						    copies.emplace_back(total_size, buffer.Offset(address), bytes);
						    uploads.back().end = copies.size();
						    total_size += bytes;
					    },
					    []() noexcept {});
				}
			}
		});
	});
	UploadCopies(uploads, copies, total_size);
}

} // namespace Libs::Graphics
