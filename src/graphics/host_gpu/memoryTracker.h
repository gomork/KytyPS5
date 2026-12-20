#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_

#include "common/assert.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/regionManager.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

namespace Libs::Graphics {

class MemoryTracker final {
public:
	explicit MemoryTracker(PageManager& page_manager);
	~MemoryTracker();

	KYTY_CLASS_NO_COPY(MemoryTracker);

	[[nodiscard]] bool IsRegionCpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionGpuModified(uint64_t vaddr, uint64_t size);
	void               MarkRegionAsCpuModified(uint64_t vaddr, uint64_t size);
	void               UnmarkRegionAsGpuModified(uint64_t vaddr, uint64_t size);
	void               MarkRegionAsGpuModified(uint64_t vaddr, uint64_t size);
	// Phase 3b hot pages (pages the CPU reads): a written binding marked with skip_hot leaves them
	// readable. Any thread for IsHot; SetHot on the GPU thread.
	void               SetHot(uint64_t vaddr, uint64_t size, bool hot);
	// Pages whose GPU-dirty state stops read-protecting them (shared memory, phase B).
	void               SetUnprotected(uint64_t vaddr, uint64_t size);
	void               ProtectWritten(uint64_t vaddr, uint64_t size);
	// Within one tracker region: GPU-dirty when neither CPU- nor GPU-dirty, atomically.
	[[nodiscard]] bool MarkGpuModifiedIfClean(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsHot(uint64_t vaddr, uint64_t size);
	// For JIT code testing GPU-dirty pages: the region pointer table (one per TRACKER_REGION_SIZE,
	// null where no region exists) and the offset of a region's GPU-dirty bit words.
	[[nodiscard]] const void* RegionTable() const { return m_regions.get(); }
	[[nodiscard]] size_t      GpuDirtyWordsOffset();
	// Removes protection from a range and flushes GPU-owned data when required.
	template <typename Flush>
	void InvalidateRegion(uint64_t vaddr, uint64_t size, Flush&& on_flush) noexcept {
		static_assert(std::is_invocable_v<Flush&>);
		Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			const bool should_flush = [&] {
				// Perform both the GPU modification check and CPU state change with the lock in
				// case the GPU thread is racing to mark the page modified. If a flush is needed,
				// on_flush performs the CPU state change.
				std::scoped_lock lock(manager->lock);
				if (manager->IsModified<DirtySource::Gpu>(offset, bytes)) {
					return true;
				}
				manager->ChangeState<DirtySource::Cpu, true>(offset, bytes);
				return false;
			}();
			if (should_flush) {
				on_flush();
			}
		});
	}
#if KYTY_BUILD == KYTY_BUILD_DEBUG
	void ValidateGpuDirtyPages(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
	                           const char* operation) const noexcept;
	void ValidateGpuDirtyOwnership(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
	                               const char* operation);
#else
	void ValidateGpuDirtyPages(const RangeSet&, uint64_t, uint64_t, const char*) const noexcept {}
	void ValidateGpuDirtyOwnership(const RangeSet&, uint64_t, uint64_t, const char*) {}
#endif

	template <bool clear, typename Func>
	void ForEachDownloadRange(uint64_t vaddr, uint64_t size, Func&& func) {
		static_assert(std::is_nothrow_invocable_v<Func&, uint64_t, uint64_t>);
		Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			std::scoped_lock lock(manager->lock);
			manager->ForEachModifiedRange<DirtySource::Gpu, false>(offset, bytes, func);
			if constexpr (clear) {
				manager->ChangeState<DirtySource::Gpu, false>(offset, bytes);
			}
		});
	}

	// Whether a region the range touches may hold CPU-dirty pages (regions not created yet count as
	// dirty: a new region starts all CPU-dirty). No lock: like the unlocked IsModified check below.
	[[nodiscard]] bool MayHaveCpuDirty(uint64_t vaddr, uint64_t size) const {
		if (size == 0) return false;
		const uint64_t first = vaddr / TRACKER_REGION_SIZE;
		const uint64_t last  = (vaddr + size - 1) / TRACKER_REGION_SIZE;
		for (uint64_t word = first / 64u; word <= last / 64u; ++word) {
			uint64_t bits = m_cpu_summary[word].load(std::memory_order_acquire);
			if (word == first / 64u) bits &= ~0ull << (first % 64u);
			if (word == last / 64u && last % 64u != 63u) bits &= (2ull << (last % 64u)) - 1u;
			if (bits != 0) return true;
		}
		return false;
	}

	template <typename RangeFunc, typename UploadFunc>
	void ForEachUploadRange(uint64_t vaddr, uint64_t size, bool is_written, RangeFunc&& range_func,
	                        UploadFunc&& upload_func, bool skip_hot = false) {
		static_assert(std::is_nothrow_invocable_v<RangeFunc&, uint64_t, uint64_t>);
		static_assert(std::is_nothrow_invocable_v<UploadFunc&>);
		// A read binding over several regions (a heap of 16 MB to several GB, bound by most draws)
		// visits only the regions whose summary bit says they may hold CPU-dirty pages. The rest
		// need no look: a region the binding covers partly keeps its never-bound pages CPU-dirty,
		// so "no region dirty at all" is rare for such heaps, while "these 2 of 40" is the rule.
		if (!is_written && size > 2u * TRACKER_REGION_SIZE && CpuSummaryEnabled()) {
			ValidateRange(vaddr, size);
			const uint64_t first = vaddr / TRACKER_REGION_SIZE;
			const uint64_t last  = (vaddr + size - 1) / TRACKER_REGION_SIZE;
			diag_upload_walk.calls++;
			diag_upload_walk.regions += last - first + 1;
			for (uint64_t word = first / 64u; word <= last / 64u; ++word) {
				uint64_t bits = m_cpu_summary[word].load(std::memory_order_acquire);
				if (word == first / 64u) bits &= ~0ull << (first % 64u);
				if (word == last / 64u && last % 64u != 63u) bits &= (2ull << (last % 64u)) - 1u;
				for (; bits != 0; bits &= bits - 1u) {
					const uint64_t index   = word * 64u + static_cast<uint64_t>(std::countr_zero(bits));
					auto*          manager = m_regions[index].load(std::memory_order_acquire);
					if (manager == nullptr) manager = GetOrCreateRegion(index);
					const uint64_t offset = index == first ? vaddr % TRACKER_REGION_SIZE : 0;
					const uint64_t end = index == last ? (vaddr + size - 1) % TRACKER_REGION_SIZE + 1 : TRACKER_REGION_SIZE;
					diag_upload_walk.flagged++;
					if (!manager->IsModified<DirtySource::Cpu>(offset, end - offset)) continue;
					diag_upload_walk.dirty++;
					manager->lock.lock();
					manager->ForEachModifiedRange<DirtySource::Cpu, true>(offset, end - offset, range_func);
					manager->lock.unlock();
				}
			}
			upload_func();
			return;
		}
		Iterate<true>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			if (!is_written && !manager->IsModified<DirtySource::Cpu>(offset, bytes)) {
				return;
			}
			manager->lock.lock();
			manager->ForEachModifiedRange<DirtySource::Cpu, true>(offset, bytes, range_func);
			if (!is_written) {
				manager->lock.unlock();
			}
		});
		upload_func();
		if (is_written) {
			Iterate<false>(vaddr, size,
			               [skip_hot](RegionManager* manager, uint64_t offset, uint64_t bytes) {
				               if (skip_hot) {
					               manager->MarkGpuDirtyExceptHot(offset, bytes);
				               } else {
					               manager->ChangeState<DirtySource::Gpu, true>(offset, bytes);
				               }
				               manager->lock.unlock();
			               });
		}
	}

	// [diag] Read bindings over several regions: calls, regions spanned, regions whose summary bit
	// was set (visited), and those with CPU-dirty pages inside the binding. GPU thread only.
	struct DiagUploadWalk {
		uint64_t calls = 0, regions = 0, flagged = 0, dirty = 0;
	};
	DiagUploadWalk diag_upload_walk;

private:
	static constexpr size_t REGION_COUNT = TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE;

	template <bool create, typename Func>
	bool Iterate(uint64_t vaddr, uint64_t size, Func&& func) {
		ValidateRange(vaddr, size);
		using Result = std::invoke_result_t<Func, RegionManager*, uint64_t, uint64_t>;
		constexpr bool returns_bool = std::is_same_v<Result, bool>;
		uint64_t       remaining    = size;
		uint64_t       index        = vaddr / TRACKER_REGION_SIZE;
		uint64_t       offset       = vaddr % TRACKER_REGION_SIZE;
		while (remaining != 0) {
			const auto bytes   = std::min(TRACKER_REGION_SIZE - offset, remaining);
			auto*      manager = m_regions[index].load(std::memory_order_acquire);
			if (manager == nullptr && create) {
				manager = GetOrCreateRegion(index);
			}
			if (manager != nullptr) {
				if constexpr (returns_bool) {
					if (func(manager, offset, bytes)) {
						return true;
					}
				} else {
					func(manager, offset, bytes);
				}
			}
			remaining -= bytes;
			offset = 0;
			index++;
		}
		return false;
	}

	static void    ValidateRange(uint64_t vaddr, uint64_t size);
	static bool    CpuSummaryEnabled(); // off with the file C:/Dev/kyty_cpusummary_off (A/B)
	RegionManager* GetOrCreateRegion(uint64_t index);

	std::unique_ptr<std::atomic<RegionManager*>[]> m_regions;
	std::unique_ptr<std::atomic<uint64_t>[]>       m_cpu_summary; // a bit per region: may be CPU-dirty
	std::vector<std::unique_ptr<RegionManager>>    m_region_storage;
	std::mutex                                     m_region_mutex;
	PageManager&                                   m_page_manager;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_
