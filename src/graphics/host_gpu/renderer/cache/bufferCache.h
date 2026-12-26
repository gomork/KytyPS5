#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/lruCache.h"
#include "common/slotVector.h"
#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/renderer/cache/faultManager.h"
#include "graphics/host_gpu/renderer/cache/multiLevelPageTable.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"

#include <memory>
#include <array>
#include <chrono>
#include <set>
#include <unordered_set>
#include <atomic>
#include <map>
#include <mutex>
#include <span>
#include <utility>
#include <deque>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics {

// [diag] After a device loss: the flags of stores by address that fell outside their bound (the mapped bits, as
// they are; see BufferCache::TakeWindowDrops).
void DiagWindowDropsAtLoss();
inline uint64_t g_diag_marking_program = 0; // [diag] program whose bindings are being obtained

struct GraphicContext;
class CommandScheduler;
class TextureCache;

using BufferId = Common::SlotId;
inline constexpr BufferId NULL_BUFFER_ID {0};

class BufferCache {
public:
	static constexpr uint32_t CACHING_PAGEBITS  = 14;
	static constexpr uint64_t CACHING_PAGESIZE  = uint64_t {1} << CACHING_PAGEBITS;
	static constexpr uint64_t CACHING_NUMPAGES  = (LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemorySize) >> CACHING_PAGEBITS;
	static constexpr uint64_t BDA_PAGETABLE_SIZE =
	    CACHING_NUMPAGES * sizeof(vk::DeviceAddress);

	static constexpr uint64_t PageIndex(uint64_t address) {
		return (address < LOWER_ADDRESS_SIZE
		            ? address
		            : address - LibKernel::Memory::kExtendedMemoryBase + LOWER_ADDRESS_SIZE) >>
		       CACHING_PAGEBITS;
	}
	static constexpr uint64_t GuestAddress(uint64_t offset) {
		return offset < LOWER_ADDRESS_SIZE
		           ? offset
		           : offset - LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemoryBase;
	}

	BufferCache(GraphicContext& graphics, CommandScheduler& scheduler, PageManager& page_manager,
	            TextureCache& texture_cache);
	~BufferCache();
	KYTY_CLASS_NO_COPY(BufferCache);

	void                   InvalidateMemory(uint64_t vaddr, uint64_t size);
	// A game write met GPU-written memory (called by the memory tracker on the faulting thread).
	void                   FlushWriteFault(uint64_t vaddr, uint64_t size);
	void                   ReadMemory(uint64_t vaddr, uint64_t size, bool is_write = false);
	// [diag] Names the caller of the next ReadMemory calls on this thread (flush causes).
	struct DiagReadSite {
		explicit DiagReadSite(const char* site);
		~DiagReadSite();
		const char* previous;
	};
	// Ends the draw window, whose draws share the stream copies of CPU-written ranges.
	void                   EndDrawWindow() noexcept { m_draw_window++; }
	[[nodiscard]] uint64_t DrawWindow() const noexcept { return m_draw_window; }
	[[nodiscard]] Buffer&  GetBuffer(BufferId id) { return m_slot_buffers[id]; }
	[[nodiscard]] BufferId FindBuffer(uint64_t vaddr, uint64_t size);
	// tracked: the binding's shader records the pages it writes (WriteTrackActive).
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainBuffer(uint64_t vaddr, uint64_t size,
	                                                        bool     is_written,
	                                                        bool     is_texel_buffer = false,
	                                                        BufferId id              = {},
	                                                        bool     tracked         = false);
	// Write tracking (ShaderRecompiler::WriteTrackCoverage): a written binding over this range can
	// have its shader record the pages it writes; 0 = no bitmap.
	[[nodiscard]] bool     WriteTrackActive(uint64_t vaddr, uint64_t size);
	// Write marks are taken when a binding is obtained, but the work that writes is recorded later,
	// possibly after a submission in between. Called right after recording a dispatch, draw, fill or
	// copy: re-marks the writes obtained since the last call with the tick that really holds them.
	// The side-copy and write-tracking checks trust a mark only once its tick is submitted.
	void                   StampWrites();

	// Background readback (docs/readback-redesign.md), GPU thread only. At a label: copies the
	// untracked GPU-written ranges marked since the previous label into staging memory in the current
	// command buffer; returns the batch (0 = nothing to copy). After that submission completed:
	// publishes the ranges no later write marked to guest memory and drops their GPU-modified state.
	[[nodiscard]] static bool HonestLabelsEnabled(); // KYTY_HONEST_LABELS (on unless 0)
	[[nodiscard]] uint64_t    RecordReadback();
	void                      PublishReadback(uint64_t batch);
	// Lazy readback (off: file C:/Dev/kyty_lazyreadback_off, polled, or KYTY_LAZY_READBACK=0). The label readback
	// copies every untracked GPU-written range back at every label (Wolverine gameplay 2026-12-24: 1.6-2.9 GB per
	// 2 s, its publish ~7% of the execution thread plus the page protection it flips), read by the CPU or not.
	// With this on, only the parts in 64 KB chunks of guest memory that a CPU access (a game read or write fault,
	// an emulator read) met GPU-written are copied; the rest stays GPU-written and protected, and an access to it
	// faults and downloads as it did before the readback existed - which makes its chunk wanted. A chunk stays
	// wanted for 30 s after such an access, twice as long each time it is met again after it lapsed (up to 16 min).
	// The download of a window follows the same rule (ReadMemory / DownloadBufferMemory): untracked GPU-written
	// ranges in chunks nothing asked for, off the pages of the access, stay as they are.
	// Exact either way: leaving a range out only moves its copy to the access. Measured in one gameplay boot
	// (2026-12-24): readback 2.0 GB -> 0.17 GB per 2 s, game faults unchanged, thread CPU per operation -16%, fps +7%.
	void                      NoteReadbackWanted(uint64_t vaddr, uint64_t size);
	// Phase 3b: a read fault on tracked GPU-written memory makes the faulting pages "hot": tracked
	// bindings leave hot pages readable (write-protected only), and at each label a compute pass
	// copies the hot pages their shaders wrote (bitmap) to staging, published at completion. Hot
	// marks expire every HotLifetime (pages protected again; still-read ones fault and come back).
	// Opt-in: KYTY_TRACKED_READBACK=1 or C:/Dev/kyty_trackedreadback_on. Needs honest labels.
	[[nodiscard]] static bool TrackedReadbackEnabled();
	// Lazy protection (on; KYTY_LAZY_PROTECT=0 or C:/Dev/kyty_lazyprotect_off at boot): tracked written bindings no longer
	// read-protect their pages; at each completion signal the write bitmap of what they bound is
	// copied (RecordLazyScan) and the pages it marks are protected before the signal reaches the
	// guest (PublishLazyScan). LazyScanNow does both synchronously.
	[[nodiscard]] bool        LazyProtectEnabled() const;
	[[nodiscard]] uint64_t    RecordLazyScan();
	void                      PublishLazyScan(uint64_t id);
	void                      LazyScanNow();
	[[nodiscard]] uint64_t    RecordTrackedCollect();
	void                      PublishTrackedCollect(uint64_t id);
	// Any thread: whether the region has hot pages (whose guest copy may lag GPU writes until the
	// next label; ReadMemory brings them up to date).
	[[nodiscard]] bool        IsHot(uint64_t vaddr, uint64_t size) { return m_memory_tracker.IsHot(vaddr, size); }
	// Copies GPU-written guest DWORDs, in order with the GPU work, from the buffers holding them into
	// dst at dst_offset + 4 * index (fills: index, guest address).
	// An entry with index UINT32_MAX is not copied into dst: its DWORD is read back for the CPU without
	// waiting (TakeDwordReadbacks returns it once the GPU got there).
	void CopyGpuDwords(std::span<const std::pair<uint32_t, uint64_t>> fills, vk::Buffer dst, uint64_t dst_offset);
	// GPU thread: (guest address, value) of the read-back DWORDs whose GPU work is done, oldest first.
	void TakeDwordReadbacks(std::vector<std::pair<uint64_t, uint32_t>>& out);
	// GPU thread: the flags shaders set for stores by address outside their bound (the last 1024 bits of the
	// write-tracking bitmap, which no guest page reaches: bit of page 2^28 - 1 - (shader hash & 1023)); cleared.
	void TakeWindowDrops(std::vector<uint32_t>& slots);
	// [diag] Describes the tracking state of a range and reads what the GPU buffer holds there
	// (copy + wait), for comparing with what a CPU read returned.
	void                   DiagDescribe(uint64_t vaddr, uint64_t size);
	void                   DiagStalePage(uint64_t vaddr); // [diag]
	bool                   DiagReadGpuBuffer(uint64_t vaddr, uint64_t size, void* out);
	[[nodiscard]] uint64_t WriteTrackAddress() const;
	[[nodiscard]] StreamBuffer&                GetUtilityBuffer(MemoryUsage usage) noexcept {
		switch (usage) {
			case MemoryUsage::Upload: return m_staging_buffer;
			case MemoryUsage::Stream: return m_stream_buffer;
			case MemoryUsage::Download: return m_download_buffer;
			case MemoryUsage::DeviceLocal: return m_device_buffer;
		}
		EXIT("BufferCache: invalid utility-buffer usage\n");
	}
	[[nodiscard]] const Buffer* GetGdsBuffer() const noexcept { return &m_gds_buffer; }
	[[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept { return &m_bda_pagetable_buffer; }
	[[nodiscard]] Buffer* GetFaultBuffer() noexcept { return m_fault_manager.GetFaultBuffer(); }
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainBufferForImage(uint64_t vaddr, uint64_t size);
	void FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds);
	void CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
	                bool src_gds);
	// Cache-index and exact dirty-range queries require GPU-thread serialization.
	[[nodiscard]] bool IsRegionRegistered(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool HasGpuDirtyBytes(uint64_t vaddr, uint64_t size);
	// The value a small immediate fill left at vaddr, while that fill is still the bytes' newest write.
	[[nodiscard]] bool KnownGpuDword(uint64_t vaddr, uint32_t& value);
	// Submits what is recorded; false when the GPU has already finished it (see QueueYieldFlush).
	[[nodiscard]] bool YieldFlush(uint64_t& tick);
	[[nodiscard]] bool HasOnlyGpuDirtyBytes(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionCpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionGpuModified(uint64_t vaddr, uint64_t size);
	// Color metadata the GPU found free of the clear keys in `keys` (bits of code >> 5) stays so
	// until a GPU write or download.
	void               MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys);
	[[nodiscard]] bool IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const;
	void               ProcessFaultBuffer();
	// Uploads the CPU-dirty bytes of the queued ranges `mapped` covers behind one barrier pair.
	void SynchronizeBda(const RangeSet& mapped);
	// Queue after the range's state change becomes visible, or a drain could consume it first.
	void               QueueBdaSync(uint64_t vaddr, uint64_t size);
	void               RunGarbageCollector();

private:
	friend struct BufferCacheTestAccess;

	bool IsBufferInvalid(BufferId id) const { return !id || m_slot_buffers[id].is_deleted; }

	using BufferMap = std::map<uint64_t, BufferId>;
	struct OverlapResult {
		BufferMap::iterator first;
		BufferMap::iterator last;
		uint64_t            begin;
		uint64_t            end;
		bool                has_stream_leap;
	};

	// Copies [previous upload's end, end) go to `buffer`.
	struct BufferUpload {
		Buffer* buffer;
		size_t  end;
	};

	// The stream copy of a CPU-written range, in a slot picked by its address.
	struct StreamCopy {
		uint64_t vaddr    = 0;
		uint64_t size     = 0;
		uint64_t window   = 0;
		uint64_t tick     = 0;
		uint64_t offset   = 0;
		uint64_t position = 0;
	};
	static constexpr uint32_t STREAM_COPY_BITS = 10;
	// A read binding of a cached buffer made earlier in this draw window (see ObtainBuffer).
	struct BindMemo {
		uint64_t vaddr      = 0;
		uint64_t size       = 0; // bit 63: formatted read
		uint64_t window     = 0;
		uint64_t generation = 0; // buffers and images
		Buffer*  buffer     = nullptr;
	};
	static constexpr uint32_t BIND_MEMO_BITS = 12;

	using PageTable = MultiLevelPageTable<BufferId, CACHING_PAGEBITS, 44, 20>;
	static_assert(CACHING_PAGESIZE == (uint64_t {1} << PageTable::kPageBits));
	void WriteDataBuffer(Buffer& buffer, uint64_t address, const void* source, uint64_t size);
	void TouchBuffer(const Buffer& buffer);
	[[nodiscard]] OverlapResult ResolveOverlaps(uint64_t vaddr, uint64_t size);
	void JoinOverlap(BufferId new_id, BufferId overlap_id, bool accumulate_stream_score);
	[[nodiscard]] BufferId CreateBuffer(uint64_t vaddr, uint64_t size);
	void                   Register(BufferId id);
	void Unregister(BufferId id);
	template <bool insert>
	void ChangeRegister(BufferId id);
	void DeleteBuffer(BufferId id);
	[[nodiscard]] bool SynchronizeBuffer(Buffer& buffer, uint64_t vaddr, uint64_t size,
	                                     bool is_written, bool is_texel_buffer, bool skip_hot = false);
	void UploadCopies(std::span<const BufferUpload> uploads, std::span<vk::BufferCopy> copies,
	                  uint64_t total_size);
	[[nodiscard]] bool SynchronizeBufferFromImage(Buffer& buffer, uint64_t vaddr, uint64_t size);
	// Synchronous downloads publish before returning; asynchronous callers wait before reuse.
	template <bool async>
	[[nodiscard]] bool DownloadBufferMemory(Buffer& buffer, uint64_t vaddr, uint64_t size);
	void DiagNoteGpuWrite(uint64_t vaddr, uint64_t size, uint64_t tick); // [diag]
	std::vector<std::pair<uint64_t, uint64_t>> m_unstamped_writes;      // marked since the last StampWrites
	void               ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size);

	GraphicContext&                                   m_graphics;
	CommandScheduler&                                 m_scheduler;
	FaultManager                                      m_fault_manager;
	Buffer                                            m_gds_buffer;
	Buffer                                            m_bda_pagetable_buffer;
	Common::SlotVector<Buffer>                        m_slot_buffers;
	Common::LeastRecentlyUsedCache<BufferId, uint64_t> m_lru_cache;
	BufferMap                                         m_buffers;
	PageTable                                         m_page_table;
	RangeSet                                          m_gpu_modified_ranges;
	// DWORDs whose newest GPU-timeline write is a small fill with an immediate (DMA_DATA with a value
	// in the packet): their value is known without waiting for the GPU. An entry lives only while its
	// bytes stay GPU-written by that fill: any written binding over them and any download drops it.
	std::map<uint64_t, uint32_t>                      m_known_dwords;
	void ForgetKnownDwords(uint64_t vaddr, uint64_t size);
	// GPU-modified bytes whose every writer since their last download recorded its pages in
	// m_write_track: a page without its bit holds no GPU data newer than guest memory.
	RangeSet                                          m_tracked_ranges;
	struct ReadbackCopy {
		uint64_t vaddr, size, offset; // guest range, offset in m_readback_staging
	};
	struct ReadbackBatch {
		uint64_t                  seq = 0;            // write sequence at the copy
		uint64_t                  begin = 0, end = 0; // staging allocation (ring positions)
		std::vector<ReadbackCopy> copies;
	};
	std::vector<std::pair<uint64_t, uint64_t>>        m_unstamped_readback; // untracked writes since StampWrites
	std::vector<std::pair<uint64_t, uint64_t>>        m_readback_pending;   // stamped, since the last label
	std::unordered_map<uint64_t, ReadbackBatch>       m_readback_batches;
	std::unique_ptr<Buffer>                           m_readback_staging;
	struct WantedChunk {
		int64_t until = 0; // Common::CoarseNowNs
		uint8_t level = 0; // 30 s << level
	};
	std::unordered_map<uint64_t, WantedChunk>         m_readback_wanted; // 64 KB chunk of guest memory
	uint64_t                                          m_readback_head = 0, m_readback_tail = 0; // ring positions
	uint64_t                                          m_readback_next = 0;
	uint64_t                                          m_write_seq     = 0;
	uint64_t                                          m_seq_floor     = 0; // batches below it never publish
	struct CollectSlot {
		std::unique_ptr<Buffer> staging; // one page per entry
		std::unique_ptr<Buffer> flags;   // one uint per entry: copied
		std::unique_ptr<Buffer> entries; // device address + page per entry
		std::vector<uint64_t>   pages;   // guest page index per entry
		uint64_t                tick       = 0;
		uint64_t                generation = 0;
		bool                    busy       = false;
	};
	static constexpr uint32_t CollectSlots    = 16;
	static constexpr uint32_t CollectCapacity = 4096; // pages per slot, and the hot-page limit
	std::array<CollectSlot, CollectSlots>             m_collect_slots;
	uint32_t                                          m_collect_next = 0;
	RangeSet                                          m_collect_ranges; // tracked bindings since the last label
	vk::PipelineLayout                                m_collect_layout   = nullptr;
	vk::Pipeline                                      m_collect_pipeline = nullptr;
	std::set<uint64_t>                                m_hot_pages; // 4 KB guest page indices
	// Expired hot pages protected again: their bits may have been cleared by a collection that does
	// not publish them (GPU-dirty), so their next download must not skip them as unwritten.
	std::unordered_set<uint64_t>                      m_force_download;
	void AddGpuModifiedExceptHot(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool HotWritePending(uint64_t begin, uint64_t end) const;
	std::chrono::steady_clock::time_point             m_hot_epoch = std::chrono::steady_clock::now();
	void MarkHot(uint64_t vaddr, uint64_t size);
	// Phase B (docs/shared-memory.md): granules of the sparse heap the game reads after GPU writes
	// move to guest RAM; their pages stop being read-protected.
	std::unordered_map<uint64_t, uint32_t> m_granule_faults; // granule -> game read faults
	std::vector<uint64_t>                  m_pending_share;  // granules to migrate
	uint64_t                               m_shared_granules = 0;
	std::chrono::steady_clock::time_point  m_last_migration  = std::chrono::steady_clock::now();
	void NoteHeapReadFault(Buffer& buffer, uint64_t vaddr);
	// A read fault served while the GPU thread waits on the GPU: true when the window only needed
	// unprotecting (writers finished, no write bits, nothing untracked); records no commands.
	bool     TryFastReadFault(uint64_t vaddr, uint64_t size);
	RangeSet m_lazy_ranges;  // pages under lazy protection
	RangeSet m_lazy_pending; // tracked written bindings since the last scan
	struct LazyScanSlot {
		std::unique_ptr<Buffer>                    staging;
		std::vector<std::pair<uint64_t, uint64_t>> words; // (first bitmap word, count) per scanned range
		uint64_t                                   generation = 0;
		bool                                       busy       = false;
	};
	std::vector<std::unique_ptr<LazyScanSlot>> m_lazy_slots;
	void SetUnprotectedClean(uint64_t begin, uint64_t end); // lazy pages without GPU-dirty state
	void RestoreLazy(uint64_t begin, uint64_t end);         // after a download cleaned them
	void ProtectWrittenFromBits(const uint32_t* words, uint64_t first_word, uint64_t count);
	// Range a sync download works on, per guest queue thread (g_gpu_thread_role): with the thread split
	// one thread's download can wait while the other's runs.
	std::array<uint64_t, 2> m_download_guard_begin {}, m_download_guard_end {};
	// Thread split, download hand-over: the pages of a downloaded window stop counting as GPU-written
	// (except where GPU writes were recorded since); and the same for the window of the other thread's
	// download whose bytes are published but whose thread has not got the renderer back yet.
	void SettleDownloaded(uint64_t start, uint64_t end);
	void SettleOtherDownload(uint64_t vaddr, uint64_t size);
	// Walker window batch (bufferCache.cpp, WalkerBatchOn): a walk's window download shares its GPU round trip
	// with the other windows walks downloaded lately.
	bool BeginWalkerBatch(uint64_t start, uint64_t end);
	void FinishWalkerBatch(uint64_t start, uint64_t end);
	uint32_t m_fast_fault_blocked   = 0;                           // operations that wait mid-change
	void MigrateSharedGranules();
	void ExpireHot(); // drops every hot mark, protecting the pages again
	void DownloadTrackedNow(uint64_t vaddr, uint64_t size);
	void PublishPendingCollects();
	std::unique_ptr<Buffer>                           m_write_track;
	// CopyGpuDwords' read-backs: a ring of DWORDs in a host-visible buffer.
	struct DwordReadback {
		uint64_t address, tick;
		uint32_t slot;
	};
	static constexpr uint32_t                         DwordReadbackSlots = 1u << 15u;
	std::unique_ptr<Buffer>                           m_dword_readback;
	std::deque<DwordReadback>                         m_dword_readbacks;
	std::unordered_map<uint64_t, uint64_t>            m_dword_readback_tick; // address -> tick + 1 of its last read-back
	uint32_t                                          m_dword_readback_next = 0;
	// One per TileManager::ColorClearSlots key slot.
	std::array<RangeSet, 8>                           m_checked_color_metadata;
	MemoryTracker                                     m_memory_tracker;
	std::mutex                                        m_bda_sync_mutex;
	RangeSet                                          m_bda_sync;
	StreamBuffer                                      m_staging_buffer;
	StreamBuffer                                      m_stream_buffer;
	StreamBuffer                                      m_download_buffer;
	StreamBuffer                                      m_device_buffer;
	std::array<StreamCopy, 1u << STREAM_COPY_BITS>    m_stream_copies {};
	uint64_t                                          m_draw_window = 0;
	uint64_t                                          m_buffer_generation = 0; // buffers created or deleted
	std::array<BindMemo, 1u << BIND_MEMO_BITS>        m_bind_memo {};
	bool                                              m_sync_found_image = false;
	TextureCache&                                     m_texture_cache;
	uint64_t                                          m_total_used_memory  = 0;
	uint64_t m_trigger_gc_memory  = 1ull * 1024 * 1024 * 1024;
	uint64_t m_critical_gc_memory = 2ull * 1024 * 1024 * 1024;
	uint64_t m_gc_tick            = 0;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_
