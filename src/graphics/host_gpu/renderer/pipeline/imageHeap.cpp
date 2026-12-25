#include "graphics/host_gpu/renderer/pipeline/imageHeap.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"

#include "common/diagSwitch.h"
#include "common/alignment.h"
#include "common/assert.h"
#include "common/profiler.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "kernel/memory.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <iterator>
#include <xxhash.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <intrin.h>

namespace Libs::Graphics {
namespace {

namespace IR = ShaderRecompiler::IR;

// [diag] image heap counters, printed every 2 s.
struct HeapDiag {
	uint64_t acquires = 0, new_views = 0, new_view_probes = 0, change_probes = 0, resizes = 0,
	         moves = 0, refreshes = 0, gpu_dirty = 0, refresh_words = 0, changed_words = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
thread_local HeapDiag g_heap_diag;
thread_local bool     g_heap_diag_new_view = false;

// Smaller tables leave after one idle frame, larger ones after LargeTableIdleFrames.
constexpr uint64_t MinTableBytes        = 64ull * 1024ull;
constexpr uint32_t LargeTableIdleFrames = 32;
constexpr uint32_t ElementMask          = IR::ImageHeapLazyBit - 1u;

// Lazy elements: on unless the file C:/Dev/kyty_heaplazy_off exists (read every 2 s, A/B at run time)
// or KYTY_HEAP_LAZY=0.
bool HeapLazyEnabled() {
	static const bool env = [] {
		const char* value = std::getenv("KYTY_HEAP_LAZY");
		return value == nullptr || value[0] != '0';
	}();
	static bool    enabled = true;
	static int64_t checked = 0;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		enabled = !std::filesystem::exists("C:/Dev/kyty_heaplazy_off");
	}
	return env && enabled;
}

// [diag] lazy element counters, printed every 2 s.
struct LazyDiag {
	uint64_t made_lazy = 0, woken = 0, eager = 0, slots_cleared = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
LazyDiag g_lazy_diag;

template <typename Pred, typename Fn>
void ForEachRun(size_t begin, size_t end, Pred&& pred, Fn&& fn) {
	while (begin < end) {
		if (!pred(begin)) {
			++begin;
			continue;
		}
		auto run = begin + 1u;
		while (run < end && pred(run)) ++run;
		fn(begin, run);
		begin = run;
	}
}

// Grows [begin, end) to cover [first, last).
void Widen(size_t& begin, size_t& end, size_t first, size_t last) {
	const bool empty = begin == end;
	begin            = empty ? first : std::min(begin, first);
	end              = empty ? last : std::max(end, last);
}

// Probes at first + k * step whose first dword lies within a table of size bytes.
uint64_t Probes(uint64_t size, uint64_t first, uint64_t step) {
	return size >= first + 4u ? (size - first - 4u) / step + 1u : 0u;
}

uint64_t Hash(const IR::DescriptorValue& value) {
	return XXH3_64bits(value.dwords.data(), sizeof(value.dwords));
}

// Tables grow a little on most frames, so their slot words get room to double.
std::unique_ptr<Buffer> SlotBuffer(RenderContext& context, uint64_t size) {
	return std::make_unique<Buffer>(
	    context.GetGraphics(), context.GetCommandScheduler(), MemoryUsage::DeviceLocal, 0,
	    vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eStorageBuffer |
	        vk::BufferUsageFlagBits::eShaderDeviceAddress,
	    std::bit_ceil(size + 4u));
}

// Guest bytes of a table that its tracker pages [begin, end) cover.
std::pair<uint64_t, uint64_t> PageRange(uint64_t base, uint64_t size, size_t begin, size_t end) {
	const auto origin = Common::AlignDown(base, TRACKER_PAGE_SIZE);
	return {std::max(base, origin + begin * TRACKER_PAGE_SIZE),
	        std::min(base + size, origin + end * TRACKER_PAGE_SIZE)};
}

} // namespace

size_t ImageHeap::KeyHash::operator()(const Key& key) const noexcept {
	const auto binding = (static_cast<uint32_t>(key.dimension) << 2u) | (uint32_t(key.r128) << 1u) | uint32_t(key.depth_view);
	return XXH3_64bits_withSeed(key.value.dwords.data(), sizeof(key.value.dwords), binding);
}

ImageHeap::ImageHeap(RenderContext& context, PageManager& page_manager)
    : m_context(context), m_page_manager(page_manager) {
	auto& graphics = context.GetGraphics();
	vk::PhysicalDeviceVulkan12Properties limits {};
	vk::PhysicalDeviceProperties2        properties {};
	properties.pNext = &limits;
	graphics.physical_device.getProperties2(&properties);
	EXIT_NOT_IMPLEMENTED(std::min({limits.maxDescriptorSetUpdateAfterBindSampledImages,
	                               limits.maxPerStageDescriptorUpdateAfterBindSampledImages,
	                               limits.maxPerStageUpdateAfterBindResources}) <
	                     IR::ImageHeapCapacity);

	// The sampler heap is a second binding of the set, where the device allows that many
	// update-after-bind samplers beside the images.
	m_sampler_heap = std::min(limits.maxDescriptorSetUpdateAfterBindSamplers,
	                          limits.maxPerStageDescriptorUpdateAfterBindSamplers) >= IR::SamplerHeapCapacity &&
	                 limits.maxPerStageUpdateAfterBindResources >= IR::ImageHeapCapacity + IR::SamplerHeapCapacity;
	const uint32_t binding_count = m_sampler_heap ? 2u : 1u;
	const std::array<vk::DescriptorBindingFlags, 2> binding_flags {
	    vk::DescriptorBindingFlagBits::ePartiallyBound | vk::DescriptorBindingFlagBits::eUpdateAfterBind |
	        vk::DescriptorBindingFlagBits::eUpdateUnusedWhilePending,
	    vk::DescriptorBindingFlagBits::ePartiallyBound | vk::DescriptorBindingFlagBits::eUpdateAfterBind |
	        vk::DescriptorBindingFlagBits::eUpdateUnusedWhilePending};
	vk::DescriptorSetLayoutBindingFlagsCreateInfo flags_info {};
	flags_info.bindingCount  = binding_count;
	flags_info.pBindingFlags = binding_flags.data();
	const std::array<vk::DescriptorSetLayoutBinding, 2> bindings {
	    vk::DescriptorSetLayoutBinding {0, vk::DescriptorType::eSampledImage, IR::ImageHeapCapacity,
	                                    vk::ShaderStageFlagBits::eAll, nullptr},
	    vk::DescriptorSetLayoutBinding {IR::SamplerHeapBinding, vk::DescriptorType::eSampler,
	                                    IR::SamplerHeapCapacity, vk::ShaderStageFlagBits::eAll, nullptr}};
	vk::DescriptorSetLayoutCreateInfo layout_info {};
	layout_info.pNext        = &flags_info;
	layout_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::eUpdateAfterBindPool;
	layout_info.bindingCount = binding_count;
	layout_info.pBindings    = bindings.data();
	EXIT_IF(graphics.device.createDescriptorSetLayout(&layout_info, nullptr, &m_layout) !=
	        vk::Result::eSuccess);
	const std::array<vk::DescriptorPoolSize, 2> pool_sizes {
	    vk::DescriptorPoolSize {vk::DescriptorType::eSampledImage, IR::ImageHeapCapacity},
	    vk::DescriptorPoolSize {vk::DescriptorType::eSampler, IR::SamplerHeapCapacity}};
	vk::DescriptorPoolCreateInfo pool_info {};
	pool_info.flags         = vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind;
	pool_info.maxSets       = 1;
	pool_info.poolSizeCount = binding_count;
	pool_info.pPoolSizes    = pool_sizes.data();
	EXIT_IF(graphics.device.createDescriptorPool(&pool_info, nullptr, &m_pool) !=
	        vk::Result::eSuccess);
	vk::DescriptorSetAllocateInfo allocate {};
	allocate.descriptorPool     = m_pool;
	allocate.descriptorSetCount = 1;
	allocate.pSetLayouts        = &m_layout;
	EXIT_IF(graphics.device.allocateDescriptorSets(&allocate, &m_set) != vk::Result::eSuccess);
	graphics.image_heap_layout = m_layout;
	m_feedback = std::make_unique<Buffer>(graphics, context.GetCommandScheduler(), MemoryUsage::Download, 0,
	                                      vk::BufferUsageFlagBits::eStorageBuffer |
	                                          vk::BufferUsageFlagBits::eShaderDeviceAddress |
	                                          vk::BufferUsageFlagBits::eTransferDst,
	                                      IR::ImageHeapCapacity / 8u);
	if (m_feedback->Mapped().size() >= IR::ImageHeapCapacity / 8u) {
		std::memset(m_feedback->Mapped().data(), 0, IR::ImageHeapCapacity / 8u);
		m_feedback->Flush(0, IR::ImageHeapCapacity / 8u);
	} else {
		m_feedback.reset();
	}
	// Slot word 0 selects element 0, which stays a null image.
	m_elements.emplace_back();
	m_writes.push_back({0u, {nullptr, nullptr, vk::ImageLayout::eShaderReadOnlyOptimal}});
	WriteDescriptors();
	if (m_sampler_heap) {
		// Group 0 is the null sampler descriptor.
		uint32_t null_group = 0;
		SamplerGroup({.dword_count = 4u}, null_group);
		EXIT_IF(null_group != 0u);
	}
	std::fprintf(stderr, "[diag] sampler heap: %s (%u groups of %u variants)\n", m_sampler_heap ? "on" : "not supported",
	             IR::SamplerHeapGroups, IR::SamplerHeapVariants);
}

size_t ImageHeap::SamplerWordsHash::operator()(const SamplerWords& key) const noexcept {
	return XXH3_64bits(key.words.data(), sizeof(key.words));
}

bool ImageHeap::SamplerGroup(const DescriptorValue& value, uint32_t& group) {
	if (!m_sampler_heap) return false;
	SamplerWords key;
	std::copy_n(value.dwords.begin(), key.words.size(), key.words.begin());
	if (const auto found = m_sampler_groups.find(key); found != m_sampler_groups.end()) {
		group = found->second;
		return true;
	}
	if (m_sampler_groups.size() >= IR::SamplerHeapGroups) return false;
	group = static_cast<uint32_t>(m_sampler_groups.size());
	m_sampler_groups.emplace(key, group);
	// The variants a compiled sampler may read (IR::SamplerHeapVariant), adjusted as
	// RenderExecutor::PrepareBindings adjusts a stage's own samplers.
	std::array<vk::DescriptorImageInfo, IR::SamplerHeapVariants> infos {};
	for (uint32_t variant = 0; variant < IR::SamplerHeapVariants; ++variant) {
		ShaderSamplerResource descriptor;
		std::copy_n(key.words.begin(), key.words.size(), descriptor.fields);
		if ((variant & 4u) == 0u) descriptor.fields[0] &= ~(0x7u << 12u); // no depth compare
		if ((variant & 2u) != 0u) descriptor.SetPointFiltering();
		infos[variant].sampler = m_context.GetSamplerCache().GetSampler(descriptor, (variant & 1u) != 0u);
	}
	vk::WriteDescriptorSet write {};
	write.dstSet          = m_set;
	write.dstBinding      = IR::SamplerHeapBinding;
	write.dstArrayElement = group * IR::SamplerHeapVariants;
	write.descriptorCount = IR::SamplerHeapVariants;
	write.descriptorType  = vk::DescriptorType::eSampler;
	write.pImageInfo      = infos.data();
	m_context.GetGraphics().device.updateDescriptorSets(1, &write, 0, nullptr);
	return true;
}

ImageHeap::~ImageHeap() {
	for (const auto& memory: m_memories) Unwatch(*memory);
	auto& graphics             = m_context.GetGraphics();
	graphics.image_heap_layout = nullptr;
	graphics.device.destroyDescriptorPool(m_pool, nullptr);
	graphics.device.destroyDescriptorSetLayout(m_layout, nullptr);
}

bool ImageHeap::Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& result) {
	KYTY_PROFILER_FUNCTION();
	const auto size = request.size & ~uint64_t {3};
	if (request.count == 0u || request.step == 0u ||
	    ((request.base | request.first | request.step) & 3u) != 0u) {
		return false;
	}
	{
		auto& d = g_heap_diag;
		++d.acquires;
		const auto now = std::chrono::steady_clock::now();
		if (now - d.last > std::chrono::seconds(2)) {
			size_t views = 0, bytes = 0;
			for (const auto& m: m_memories) {
				views += m->views.size();
				bytes += m->size;
			}
			std::fprintf(stderr,
			             "[diag] image heap 2s: acquires=%llu new views=%llu (probes %llu) change probes=%llu "
			             "resizes=%llu moves=%llu refreshes=%llu gpu_dirty=%llu reread words=%llu changed words=%llu | "
			             "tables=%zu views=%zu table bytes=%zu elements=%zu\n",
			             (unsigned long long)d.acquires, (unsigned long long)d.new_views,
			             (unsigned long long)d.new_view_probes, (unsigned long long)d.change_probes,
			             (unsigned long long)d.resizes, (unsigned long long)d.moves, (unsigned long long)d.refreshes,
			             (unsigned long long)d.gpu_dirty, (unsigned long long)d.refresh_words,
			             (unsigned long long)d.changed_words, m_memories.size(), views, bytes, m_elements.size());
			d      = {};
			d.last = now;
		}
	}
	auto memory = std::ranges::find_if(
	    m_memories, [&](const auto& candidate) { return candidate->base == request.base; });
	// A table follows its descriptor's size, as the first program of a draw acquires it.
	if (memory == m_memories.end() || ((*memory)->size != size && (*memory)->draw != m_current[g_gpu_resolve_thread ? 2u : g_gpu_recorder])) {
		if (!m_context.IsMapped(request.base, size)) return false;
		if (memory == m_memories.end()) {
			// The guest republishes tables at new bases; a copy that idled a frame moves there,
			// unless it buried words, which a new table resolves.
			memory = std::ranges::find_if(m_memories, [&](const auto& candidate) {
				return candidate->size == size && candidate->idle != 0u &&
				       candidate->draw <= m_suspend_draw && candidate->dead.empty();
			});
			if (memory != m_memories.end()) ++g_heap_diag.moves;
		}
		++g_heap_diag.resizes;
		if (size > (64ull << 20u)) {
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1) < 20u)
				std::fprintf(stderr,
				             "[diag] image heap: large table 0x%llx size %llu MB step %llu first %llu count %llu (root class %d, "
				             "written %d, dimension %d)\n",
				             static_cast<unsigned long long>(request.base), static_cast<unsigned long long>(size >> 20u),
				             static_cast<unsigned long long>(request.step), static_cast<unsigned long long>(request.first),
				             static_cast<unsigned long long>(request.count),
				             static_cast<int>(request.root->resource_class), request.root->written ? 1 : 0,
				             static_cast<int>(request.root->dimension));
		}
		if (memory == m_memories.end()) {
			std::scoped_lock lock {m_mutex};
			memory = m_memories.insert(m_memories.end(), std::make_unique<Memory>());
		}
		Resize(**memory, request.base, size);
	}
	// A draw refreshes a table and a view takes its changes once, so all programs of the draw see
	// one snapshot and one set of kinds.
	if ((*memory)->draw != m_current[g_gpu_resolve_thread ? 2u : g_gpu_recorder]) {
		++g_heap_diag.refreshes;
		if (!Refresh(**memory)) return false;
		(*memory)->draw = m_current[g_gpu_resolve_thread ? 2u : g_gpu_recorder];
	}
	const auto root   = IR::ImageHeapResource(*request.root, 0u);
	auto&      views  = (*memory)->views;
	const auto bytes  = (*memory)->size;
	const auto probes = Probes(size, request.first, request.step);
	const auto limit  = request.count < probes ? request.count : UINT64_MAX;
	// Slots are indexed by table dword, so unbounded requests share the view of their lattice.
	const auto first = limit == UINT64_MAX ? request.first % request.step : request.first;
	auto       view  = std::ranges::find_if(views, [&](const auto& candidate) {
		return candidate->step == request.step && candidate->first == first &&
		       candidate->limit == limit && candidate->root == root;
	});
	if (view == views.end()) {
		const auto count   = std::min(limit, Probes(bytes, first, request.step));
		auto       created = std::make_unique<View>(View {.memory  = **memory,
		                                                  .step    = request.step,
		                                                  .first   = first,
		                                                  .count   = count,
		                                                  .limit   = limit,
		                                                  .root    = root});
		created->slots.resize(bytes / 4u + 1u);
		created->buffer = SlotBuffer(m_context, bytes);
		++g_heap_diag.new_views;
		g_heap_diag_new_view = true;
		UpdateProbes(*created, 0u, bytes);
		g_heap_diag_new_view = false;
		// The first upload also clears the slots no probe selects.
		created->dirty_begin = 0;
		created->dirty_end   = created->slots.size();
		view = views.insert(views.end(), std::move(created));
	} else {
		// Empty after the first acquire in a draw, since the table refreshes once per draw.
		auto& changed = (*view)->changed;
		if (!changed.empty()) {
			std::ranges::sort(changed);
			size_t begin = changed.front().first;
			size_t end   = changed.front().second;
			for (const auto& [first, last]: changed) {
				if (first > end) {
					UpdateProbes(**view, begin, end);
					begin = first;
				}
				end = std::max(end, last);
			}
			UpdateProbes(**view, begin, end);
			changed.clear();
		}
	}
	if (std::ranges::find(Active(), view->get()) == Active().end()) Active().push_back(view->get());
	const auto& selected = **view;
	result = {.slots      = selected.buffer->BufferDeviceAddress(),
	          .slot_count = static_cast<uint32_t>(selected.slots.size() - 1u),
	          .feedback   = m_feedback ? m_feedback->BufferDeviceAddress() : 0u,
	          .kinds      = selected.kinds};
	return true;
}

bool ImageHeap::Refresh(Memory& memory) {
	// GPU writes leave no fault; reading the table downloads them.
	const bool gpu_dirty = m_context.GetBufferCache().HasGpuDirtyBytes(memory.base, memory.size);
	const auto pages     = memory.dirty_pages.size();
	m_runs.clear();
	{
		std::scoped_lock lock {m_mutex};
		// Watch before reading, so a write during the read faults the page again.
		ForEachRun(
		    0, pages, [&](size_t page) { return memory.dirty_pages[page] != 0u; },
		    [&](size_t begin, size_t end) {
			    std::fill(memory.dirty_pages.begin() + begin, memory.dirty_pages.begin() + end,
			              uint8_t {0});
			    Watch<true>(memory, begin, end);
			    m_runs.emplace_back(begin, end);
		    });
	}
	if (gpu_dirty) m_runs.assign(1u, {0u, pages});
	g_heap_diag.gpu_dirty += gpu_dirty ? 1u : 0u;
	for (size_t run = 0; run < m_runs.size(); ++run) {
		const auto [address, end] = PageRange(memory.base, memory.size, m_runs[run].first,
		                                      m_runs[run].second);
		m_scratch.resize((end - address) / 4u);
		const BufferCache::DiagReadSite site(gpu_dirty ? "emu-image-heap-gpu-dirty" : "emu-image-heap");
		if (!LibKernel::Memory::TryReadBufferBacking(address, m_scratch.data(), end - address)) {
			std::scoped_lock lock {m_mutex};
			for (; run < m_runs.size(); ++run) {
				MarkDirty(memory, m_runs[run].first, m_runs[run].second);
			}
			return false;
		}
		const auto words = std::span(memory.words).subspan((address - memory.base) / 4u,
		                                                   m_scratch.size());
		g_heap_diag.refresh_words += words.size();
		// Each run of changed words, joined across short gaps, re-probes only its descriptors.
		constexpr size_t MergeGap = 16;      // Words: two descriptors.
		constexpr size_t MaxRanges = 4096;   // Old behavior (file C:/Dev/kyty_heapranges_old): beyond it, one span.
		const auto       offset = address - memory.base;
		// Scattered rewrites of a large table (406 MB in Wolverine's sprint area) passed MaxRanges and the
		// one span then re-probed almost the whole table every draw; ranges now stay separate (joined
		// with the previous one when adjacent: runs and words are scanned in address order).
		static int64_t old_checked = 0;
		static bool    old_ranges  = false;
		if (const auto now = Common::CoarseNowNs(); now - old_checked > 2'000'000'000ll) {
			old_checked = now;
			old_ranges  = std::filesystem::exists("C:/Dev/kyty_heapranges_old");
		}
		for (size_t first = 0; first < words.size();) {
			if (words[first] == m_scratch[first]) {
				++first;
				continue;
			}
			size_t last = first + 1u;
			for (size_t word = last; word < words.size() && word - last < MergeGap; ++word) {
				if (words[word] != m_scratch[word]) last = word + 1u;
			}
			g_heap_diag.changed_words += last - first;
			std::copy(m_scratch.begin() + first, m_scratch.begin() + last, words.begin() + first);
			for (auto& view: memory.views) {
				auto& changed = view->changed;
				if (!old_ranges) {
					const size_t begin = offset + first * 4u;
					const size_t end   = offset + last * 4u;
					if (!changed.empty() && begin >= changed.back().first && begin <= changed.back().second + MergeGap * 4u) {
						changed.back().second = std::max(changed.back().second, end);
					} else {
						changed.emplace_back(begin, end);
					}
				} else if (changed.size() >= MaxRanges) {
					size_t begin = offset + first * 4u;
					size_t end   = offset + last * 4u;
					for (const auto& [b, e]: changed) Widen(begin, end, b, e);
					changed.assign(1u, {begin, end});
				} else {
					changed.emplace_back(offset + first * 4u, offset + last * 4u);
				}
			}
			first = last;
		}
	}
	return true;
}

void ImageHeap::MarkDirty(Memory& memory, size_t begin, size_t end) {
	ForEachRun(
	    begin, end, [&](size_t page) { return memory.dirty_pages[page] == 0u; },
	    [&](size_t first, size_t last) {
		    std::fill(memory.dirty_pages.begin() + first, memory.dirty_pages.begin() + last,
		              uint8_t {1});
		    Watch<false>(memory, first, last);
	    });
}

template <bool track>
void ImageHeap::Watch(const Memory& memory, size_t begin, size_t end) {
	const auto [address, limit] = PageRange(memory.base, memory.size, begin, end);
	m_page_manager.UpdatePageWatchers<track>(address, limit - address);
}

void ImageHeap::Unwatch(const Memory& memory) {
	ForEachRun(
	    0, memory.dirty_pages.size(), [&](size_t page) { return memory.dirty_pages[page] == 0u; },
	    [&](size_t begin, size_t end) { Watch<false>(memory, begin, end); });
}

void ImageHeap::InvalidateMemory(uint64_t address, uint64_t size) {
	std::scoped_lock lock {m_mutex};
	for (auto& memory: m_memories) {
		// Watches cover whole pages, so a write next to the table must unwatch its page too.
		const auto origin = Common::AlignDown(memory->base, TRACKER_PAGE_SIZE);
		const auto begin  = std::max(address, origin);
		const auto end    = std::min(address + size,
		                             origin + memory->dirty_pages.size() * TRACKER_PAGE_SIZE);
		if (begin >= end) continue;
		MarkDirty(*memory, (begin - origin) / TRACKER_PAGE_SIZE,
		          (end - 1u - origin) / TRACKER_PAGE_SIZE + 1u);
	}
}

void ImageHeap::UpdateProbes(View& view, uint64_t begin, uint64_t end) {
	// A probe reads its descriptor from first + probe * step.
	const uint64_t bytes = view.root.r128 ? 16u : 32u;
	auto probe = begin < view.first + bytes ? 0u : (begin - view.first - bytes) / view.step + 1u;
	for (; probe < view.count && view.first + probe * view.step < end; ++probe) {
		UpdateProbe(view, probe);
	}
}

void ImageHeap::UpdateProbe(View& view, uint64_t probe) {
	++(g_heap_diag_new_view ? g_heap_diag.new_view_probes : g_heap_diag.change_probes);
	const auto& words   = view.memory.words;
	const auto  offset  = static_cast<uint32_t>((view.first + probe * view.step) / 4u);
	Key         key {.value = {.dword_count = 8u}, .dimension = view.root.dimension, .r128 = view.root.r128};
	std::copy_n(words.begin() + offset,
	            std::min<size_t>(key.r128 ? 4u : 8u, words.size() - offset),
	            key.value.dwords.begin());
	// A buried word stays null in every view until its descriptor changes.
	auto& dead = view.memory.dead;
	if (const auto found = dead.find(offset); found != dead.end()) {
		if (found->second == Hash(key.value)) {
			Assign(view, offset, 0u);
			return;
		}
		dead.erase(found);
	}
	const auto kind = IR::ImageHeapKind(view.root, key.value);
	if (kind == 0u) {
		Assign(view, offset, 0u);
		return;
	}
	const auto format = DecodeNativeDescriptor<ShaderTextureResource>(key.value).Format();
	key.depth_view = SampledDepthCompareFormat(format, view.root.depth_compare).has_value();
	Assign(view, offset, Intern(view, kind, key));
}

void ImageHeap::Assign(View& view, size_t slot, uint32_t entry) {
	const auto previous = std::exchange(view.slots[slot], entry);
	Release(previous);
	if (previous != entry) Widen(view.dirty_begin, view.dirty_end, slot, slot + 1u);
}

uint32_t ImageHeap::Intern(View& view, uint32_t kind, const Key& key) {
	const auto arm = static_cast<uint32_t>(std::ranges::find(view.kind_keys, kind) -
	                                       view.kind_keys.begin());
	if (arm == view.kind_keys.size()) {
		view.kind_keys.push_back(kind);
		view.kinds.push_back(key.value);
	}
	auto [found, inserted] = m_index.try_emplace(key, 0u);
	if (inserted) {
		const bool lazy = WantsLazy(key);
		found->second = Allocate();
		auto& element = m_elements[found->second];
		element.key   = key;
		element.kind  = kind;
		element.lazy  = lazy;
		m_lazy_elements += lazy ? 1u : 0u;
		++(lazy ? g_lazy_diag.made_lazy : g_lazy_diag.eager);
		m_pending.push_back(found->second);
	}
	auto& element = m_elements[found->second];
	++element.refs;
	return arm << IR::ImageHeapKindShift | found->second | (element.lazy ? IR::ImageHeapLazyBit : 0u);
}

void ImageHeap::Release(uint32_t entry) {
	const auto index = entry & ElementMask;
	if (index == 0u || --m_elements[index].refs != 0u) return;
	auto& element = m_elements[index];
	if (element.lazy) {
		element.lazy = false;
		--m_lazy_elements;
	}
	Mark(index, State::Stale);
	auto& textures = m_context.GetTextureCache();
	if (auto* image = textures.m_slot_images.try_get(element.image);
	    image != nullptr && image->serial == element.serial) {
		image->heap_refs.fetch_sub(1u, std::memory_order_relaxed);
		image->tick_accessed_last = textures.m_gc_tick;
	}
	m_released.push_back(index);
}

// A released element leaves once the tick of the upload that unselects it ends, so no list may
// keep its index.
void ImageHeap::Retire() {
	if (m_released.empty()) return;
	const auto released = [&](uint32_t index) { return m_elements[index].refs == 0u; };
	std::erase_if(m_held, released);
	std::erase_if(m_dcc, released);
	const auto tick = m_context.GetCommandScheduler().CurrentTick();
	for (const auto index: m_released) m_retired.emplace_back(tick, index);
	m_released.clear();
}

// Unlists the element, so its descriptor interns a new one.
void ImageHeap::Mark(uint32_t index, State state) {
	auto& element = m_elements[index];
	element.state = state;
	if (const auto found = m_index.find(element.key);
	    found != m_index.end() && found->second == index) {
		m_index.erase(found);
	}
}

// Calls fn with each selected element of an image in m_changes, sorted by serial; true if any.
template <typename Fn>
bool ImageHeap::ForEachChanged(Fn&& fn) {
	bool found = false;
	for (uint32_t index = 1; !m_changes.empty() && index < m_elements.size(); ++index) {
		const auto& element = m_elements[index];
		if (element.refs != 0u && element.image &&
		    std::ranges::binary_search(m_changes, element.serial, {}, &Image::HeapChange::serial)) {
			fn(index);
			found = true;
		}
	}
	return found;
}

// Moves the slots of every view off marked elements; pending draws keep reading those.
void ImageHeap::Repoint() {
	for (const auto& memory: m_memories) {
		for (const auto& view: memory->views) {
			for (uint64_t probe = 0; probe < view->count; ++probe) {
				const auto  slot    = (view->first + probe * view->step) / 4u;
				const auto& element = m_elements[view->slots[slot] & ElementMask];
				if (element.state == State::Buried) {
					memory->dead[slot] = Hash(element.key.value);
					Assign(*view, slot, 0u);
				} else if (element.state == State::Stale) {
					const auto key = element.key; // Intern may grow m_elements.
					Assign(*view, slot, Intern(*view, element.kind, key));
				}
			}
		}
	}
}

void ImageHeap::TakeChanges() {
	m_changes.clear();
	{
		std::scoped_lock lock {Image::heap_mutex};
		std::swap(m_changes, Image::heap_changes);
	}
	std::ranges::sort(m_changes, {}, &Image::HeapChange::serial);
	const auto [first, last] = std::ranges::unique(m_changes, {}, &Image::HeapChange::serial);
	m_changes.erase(first, last);
}

// The registered, unassociated image a change came from, if it still is one.
ImageId ImageHeap::CurrentImage(const Image::HeapChange& change) {
	auto&            textures = m_context.GetTextureCache();
	std::scoped_lock lock {textures.m_lock};
	ImageId          current;
	textures.ForEachImageWithAddress(change.data.address, [&](ImageId id, const Image& image) {
		if (image.serial == change.serial && !image.depth_id) current = id;
	});
	return current;
}

uint32_t ImageHeap::Allocate() {
	auto& scheduler = m_context.GetCommandScheduler();
	while (!m_retired.empty() && scheduler.IsFree(m_retired.front().first)) {
		m_free.push_back(m_retired.front().second);
		m_retired.pop_front();
	}
	if (m_free.empty()) {
		if (m_elements.size() == IR::ImageHeapCapacity) {
			EXIT("image heaps exceed %u resident images\n", IR::ImageHeapCapacity);
		}
		m_elements.emplace_back();
		return static_cast<uint32_t>(m_elements.size() - 1u);
	}
	const auto index = m_free.back();
	m_free.pop_back();
	m_elements[index] = {};
	return index;
}

void ImageHeap::Resize(Memory& memory, uint64_t base, uint64_t size) {
	{
		std::scoped_lock lock {m_mutex};
		Unwatch(memory);
		memory.base = base;
		memory.size = size;
		// The next refresh rereads the whole table.
		memory.dirty_pages.assign((Common::AlignUp(base + size, TRACKER_PAGE_SIZE) -
		                           Common::AlignDown(base, TRACKER_PAGE_SIZE)) /
		                              TRACKER_PAGE_SIZE,
		                          uint8_t {1});
	}
	memory.words.resize(size / 4u);
	std::erase_if(memory.dead, [&](const auto& word) { return word.first >= size / 4u; });
	auto& scheduler = m_context.GetCommandScheduler();
	for (auto& view: memory.views) {
		const auto count = std::min(view->limit, Probes(size, view->first, view->step));
		for (auto probe = count; probe < view->count; ++probe) {
			Assign(*view, (view->first + probe * view->step) / 4u, 0u);
		}
		view->count       = count;
		const auto slots  = view->slots.size();
		view->slots.resize(size / 4u + 1u);
		view->dirty_end   = std::min(view->dirty_end, view->slots.size());
		view->dirty_begin = std::min(view->dirty_begin, view->dirty_end);
		if (view->slots.size() * sizeof(uint32_t) > view->buffer->Size()) {
			if (scheduler.Active()) {
				scheduler.DeferOperation([buffer = std::move(view->buffer)] {});
			}
			view->buffer = SlotBuffer(m_context, size);
			Widen(view->dirty_begin, view->dirty_end, 0u, view->slots.size());
		} else if (slots < view->slots.size()) {
			// Device words past the old end may hold stale slots.
			Widen(view->dirty_begin, view->dirty_end, slots, view->slots.size());
		}
	}
}

// A table can name tens of thousands of textures that a shader indexes on the GPU; most are never
// read. An element whose texture is not in the texture cache yet stays lazy: null until a shader
// reads it (marking the feedback bitmap), then created at the next discovery.
bool ImageHeap::WantsLazy(const Key& key) {
	if (!m_feedback || !HeapLazyEnabled()) return false;
	const auto address = DecodeNativeDescriptor<ShaderTextureResource>(key.value).Base40();
	return address != 0u && !m_context.GetTextureCache().IsRegionRegistered(address, 256u);
}

void ImageHeap::TakeFeedback() {
	if (!m_feedback || m_lazy_elements == 0u) return;
	// The bitmap changes only as submissions run: read it once per completed tick.
	auto& scheduler = m_context.GetCommandScheduler();
	const auto tick = scheduler.GetMasterSemaphore().KnownGpuTick();
	if (tick == m_feedback_tick) return;
	m_feedback_tick = tick;
	m_feedback->Invalidate(0, IR::ImageHeapCapacity / 8u);
	auto* words = reinterpret_cast<volatile long*>(m_feedback->Mapped().data());
	bool  woke  = false;
	for (uint32_t word = 0; word < IR::ImageHeapCapacity / 32u; ++word) {
		if (words[word] == 0) continue;
		auto bits = static_cast<uint32_t>(_InterlockedExchange(&words[word], 0));
		while (bits != 0u) {
			const auto index = word * 32u + static_cast<uint32_t>(std::countr_zero(bits));
			bits &= bits - 1u;
			if (index >= m_elements.size()) continue;
			auto& element = m_elements[index];
			if (!element.lazy || element.refs == 0u || element.state != State::Live) continue;
			element.lazy = false;
			--m_lazy_elements;
			++g_lazy_diag.woken;
			m_pending.push_back(index);
			woke = true;
		}
	}
	m_feedback->Flush(0, IR::ImageHeapCapacity / 8u);
	if (!woke) return;
	// Slot words of woken elements lose their lazy bit (uploaded with the view's next commit).
	for (const auto& memory: m_memories) {
		for (const auto& view: memory->views) {
			for (size_t slot = 0; slot < view->slots.size(); ++slot) {
				const auto entry = view->slots[slot];
				if ((entry & IR::ImageHeapLazyBit) == 0u || m_elements[entry & ElementMask].lazy) continue;
				view->slots[slot] = entry & ~IR::ImageHeapLazyBit;
				Widen(view->dirty_begin, view->dirty_end, slot, slot + 1u);
				++g_lazy_diag.slots_cleared;
			}
		}
	}
}

void ImageHeap::Rebind(RenderExecutor& executor) {
	KYTY_PROFILER_FUNCTION();
	auto& textures = m_context.GetTextureCache();
	TakeFeedback();
	if (const auto now = std::chrono::steady_clock::now(); now - g_lazy_diag.last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] image heap lazy 2s: %llu new lazy, %llu new eager, %llu woken by shaders, %llu slot "
		                     "words cleared; %u lazy now of %zu elements%s\n",
		             (unsigned long long)g_lazy_diag.made_lazy, (unsigned long long)g_lazy_diag.eager,
		             (unsigned long long)g_lazy_diag.woken, (unsigned long long)g_lazy_diag.slots_cleared,
		             m_lazy_elements, m_elements.size(), HeapLazyEnabled() ? "" : " (OFF)");
		static const bool null_census = [] {
			const char* value = std::getenv("KYTY_DIAG_HEAP_PARTIAL");
			return value != nullptr && value[0] == '1';
		}();
		if (null_census) {
			// [diag] Table words that read the null image: buried ones (their memory was unmapped; null until the
			// descriptor changes), held ones (another extent pins the address) and other selected elements with no image.
			size_t dead = 0, null_live = 0;
			static std::vector<uint64_t> shown;
			const auto show = [&](const char* what, const uint32_t* w) {
				ShaderTextureResource t {};
				std::copy_n(w, 8, t.fields);
				const auto key = t.Base40() ^ (static_cast<uint64_t>(w[1]) << 40u) ^ (static_cast<uint64_t>(w[3]) << 20u);
				if (shown.size() >= 80u || std::ranges::find(shown, key) != shown.end()) return;
				shown.push_back(key);
				std::fprintf(stderr, "[heapnull] %s: 0x%llx %ux%u format %u levels %u..%u min lod %u tile %u mapped %d registered %d | %08x %08x %08x %08x %08x %08x\n",
				             what, static_cast<unsigned long long>(t.Base40()), t.Width5() + 1u, t.Height5() + 1u,
				             static_cast<unsigned>(t.Format()), t.BaseLevel(), t.LastLevel(), t.MinLod(), static_cast<unsigned>(t.TileMode()),
				             m_context.IsMapped(t.Base40(), 256u) ? 1 : 0, textures.IsRegionRegistered(t.Base40(), 256u) ? 1 : 0,
				             w[0], w[1], w[2], w[3], w[4], w[5]);
			};
			for (const auto& memory: m_memories) {
				dead += memory->dead.size();
				for (const auto& word: memory->dead)
					if (word.first + 8u <= memory->words.size()) show("buried", memory->words.data() + word.first);
			}
			for (const auto index: m_held) show("held", m_elements[index].key.value.dwords.data());
			for (uint32_t index = 1; index < m_elements.size(); ++index) {
				const auto& element = m_elements[index];
				if (element.refs == 0u || element.lazy || element.image || element.state != State::Live) continue;
				++null_live;
				if (std::ranges::find(m_held, index) == m_held.end()) show("no image", element.key.value.dwords.data());
			}
			std::fprintf(stderr, "[heapnull] %zu buried words, %zu held elements, %zu selected elements without an image\n", dead,
			             m_held.size(), null_live);
		}
		g_lazy_diag      = {};
		g_lazy_diag.last = std::chrono::steady_clock::now();
	}
	// A changed image refreshes; one that changed identity needs new elements.
	TakeChanges();
	std::erase_if(m_changes, [&](const Image::HeapChange& change) {
		const auto id = CurrentImage(change);
		if (id) {
			textures.UpdateImage(id);
			const auto& image = textures.m_slot_images[id];
			if (const auto stencil = textures.FindStencilPlane(image, image.info.stencil)) {
				textures.UpdateImage(stencil);
			}
			m_away.emplace_back(change.serial, id);
		}
		return static_cast<bool>(id);
	});
	bool stale = ForEachChanged([&](uint32_t index) { Mark(index, State::Stale); });
	const auto resolve = [&](const Element& element) {
		const auto& key = element.key;
		const auto resource = IR::ImageHeapResource(
		    {.dimension = key.dimension, .depth_compare = key.depth_view, .r128 = key.r128}, element.kind);
		return executor.ResolveTexture(resource, element.key.value);
	};
	// A listed element whose descriptor resolves to another image is stale; true once it leaves
	// the list. A held element whose texture is unmapped stays null.
	const auto retry = [&](uint32_t index) {
		const auto& element = m_elements[index];
		if (element.state != State::Live) return true;
		const auto binding = resolve(element);
		if (binding.image_id == element.image &&
		    (!element.image || textures.m_slot_images[element.image].serial == element.serial)) {
			return !element.image && binding.desc.info.data.Empty();
		}
		Mark(index, State::Stale);
		stale = true;
		return true;
	};
	// Discovery applies the color metadata clears written since the last draw.
	std::erase_if(m_dcc, retry);
	// Held elements retry once an image is created, such as a render target of their extent.
	if (const auto serial = Image::serials.load(std::memory_order_relaxed);
	    m_held_serial != serial) {
		m_held_serial = serial;
		std::erase_if(m_held, retry);
	}
	if (stale) Repoint();
	for (const auto index: m_pending) {
		if (m_elements[index].refs == 0u) continue;
		if (m_elements[index].lazy) {
			// A reused index may still hold an image: lazy elements read the null descriptor.
			m_writes.push_back({index, {nullptr, nullptr, vk::ImageLayout::eShaderReadOnlyOptimal}});
			continue;
		}
		auto binding = resolve(m_elements[index]);
		if (binding.image_id) {
			auto& image   = textures.GetImage(binding.image_id);
			auto& element = m_elements[index];
			// Pinned before the refresh, so a CPU write after it reports a change.
			image.heap_refs.fetch_add(1u, std::memory_order_relaxed);
			element.image      = binding.image_id;
			element.serial     = image.serial;
			binding.layout     = image.ReadLayout();
			binding.image_view = textures.FindTexture(binding.image_id, binding.desc);
			if (binding.desc.info.metadata.kind == ImageMetadataKind::Dcc) m_dcc.push_back(index);
			m_away.emplace_back(image.serial, binding.image_id);
		} else if (!binding.desc.info.data.Empty()) {
			m_held.push_back(index);
		}
		m_writes.push_back({index, {nullptr, binding.image_view, binding.layout}});
	}
	m_pending.clear();
	WriteDescriptors();
}

void ImageHeap::WriteDescriptors() {
	if (m_writes.empty()) return;
	std::vector<vk::WriteDescriptorSet> writes(m_writes.size());
	for (size_t write = 0; write < m_writes.size(); ++write) {
		writes[write].dstSet          = m_set;
		writes[write].dstArrayElement = m_writes[write].first;
		writes[write].descriptorCount = 1;
		writes[write].descriptorType  = vk::DescriptorType::eSampledImage;
		writes[write].pImageInfo      = &m_writes[write].second;
	}
	m_context.GetGraphics().device.updateDescriptorSets(static_cast<uint32_t>(writes.size()),
	                                                    writes.data(), 0, nullptr);
	m_writes.clear();
}

void ImageHeap::Commit(CommandBuffer& buffer, vk::PipelineBindPoint bind_point,
                       vk::PipelineLayout layout) {
	KYTY_PROFILER_FUNCTION();
	const CommandBufferPlainScope overlap_scope; // the heap's own rules (OverlapNoteHeapUse / Update)
	OverlapNoteHeapUse();
	for (auto* view: Active()) {
		if (view->dirty_begin == view->dirty_end) continue;
		OverlapNoteHeapUpdate();
		const auto slots  = std::span(view->slots).subspan(view->dirty_begin,
		                                                   view->dirty_end - view->dirty_begin);
		auto& stream = m_context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
		if (slots.size_bytes() > stream.Size() / 2u) {
			// A view of a large table (one slot per table dword) can exceed the stream buffer on its
			// first upload: stage it in its own buffer, released once this submission completes.
			auto& scheduler = m_context.GetCommandScheduler();
			auto  staging   = std::make_unique<Buffer>(m_context.GetGraphics(), scheduler, MemoryUsage::Upload, 0,
			                                           vk::BufferUsageFlagBits::eTransferSrc, slots.size_bytes());
			EXIT_IF(staging->Mapped().size() < slots.size_bytes());
			std::memcpy(staging->Mapped().data(), slots.data(), slots.size_bytes());
			staging->Flush(0, slots.size_bytes());
			view->buffer->CopyFrom(buffer, *staging, 0, view->dirty_begin * sizeof(uint32_t),
			                       slots.size_bytes());
			scheduler.DeferOperation([staging = std::move(staging)] {});
		} else {
			const auto offset = stream.Copy(slots.data(), slots.size_bytes(), sizeof(uint32_t));
			view->buffer->CopyFrom(buffer, stream, offset, view->dirty_begin * sizeof(uint32_t),
			                       slots.size_bytes());
		}
		view->dirty_begin = view->dirty_end = 0;
	}
	Active().clear();
	Retire();
	// Images that left the read layout since discovery, such as by its own uploads, return to it
	// now, freed ones too; the next discovery still takes their changes.
	{
		std::scoped_lock lock {Image::heap_mutex};
		m_changes.assign(Image::heap_changes.begin(), Image::heap_changes.end());
	}
	std::ranges::sort(m_changes, {}, &Image::HeapChange::serial);
	std::erase_if(m_changes, [&](const Image::HeapChange& change) {
		const auto id = CurrentImage(change);
		if (id) m_away.emplace_back(change.serial, id);
		return static_cast<bool>(id);
	});
	ForEachChanged([&](uint32_t index) {
		m_away.emplace_back(m_elements[index].serial, m_elements[index].image);
	});
	std::ranges::sort(m_away);
	m_away.erase(std::ranges::unique(m_away).begin(), m_away.end());
	// This draw's own bindings own the layouts of its attachments and storage images. An image
	// this draw's discovery freed lives until the tick ends, and its slots still select it.
	auto& textures = m_context.GetTextureCache();
	std::erase_if(m_away, [&](const std::pair<uint64_t, ImageId>& away) {
		auto* image = textures.m_slot_images.try_get(away.second);
		if (image == nullptr || image->serial != away.first ||
		    image->heap_refs.load(std::memory_order_relaxed) == 0u) {
			return true;
		}
		if (image->binding.is_target || image->binding.shader_write ||
		    image->binding.force_general) {
			return false;
		}
		image->Transit(image->ReadLayout(), vk::AccessFlagBits2::eShaderRead, std::nullopt,
		               buffer.Handle());
		return true;
	});
	buffer.Handle().bindDescriptorSets(bind_point, layout, IR::ImageHeapSet, 1, &m_set, 0,
	                                   nullptr);
}

void ImageHeap::UnmapMemory(uint64_t address, uint64_t size) {
	// The range's images are freed. Their words stay null, even once it is mapped again, until
	// their descriptors change; other changes wait for discovery.
	TakeChanges();
	const auto other = [&](const Image::HeapChange& change) {
		return !ImageRangeOverlaps(change.data, {address, size});
	};
	{
		std::scoped_lock lock {Image::heap_mutex};
		std::ranges::copy_if(m_changes, std::back_inserter(Image::heap_changes), other);
	}
	std::erase_if(m_changes, other);
	std::scoped_lock lock {m_mutex};
	std::erase_if(m_memories, [&](const std::unique_ptr<Memory>& memory) {
		if (address >= memory->base + memory->size || memory->base >= address + size) {
			return false;
		}
		Drop(*memory);
		return true;
	});
	if (ForEachChanged([&](uint32_t index) { Mark(index, State::Buried); })) Repoint();
}

void ImageHeap::RunGarbageCollector() {
	std::scoped_lock lock {m_mutex};
	std::erase_if(m_memories, [&](const std::unique_ptr<Memory>& memory) {
		memory->idle = memory->draw > m_suspend_draw ? 0u : memory->idle + 1u;
		if (memory->idle < (memory->size < MinTableBytes ? 1u : LargeTableIdleFrames)) {
			return false;
		}
		Drop(*memory);
		return true;
	});
	m_suspend_draw = m_draw;
}

void ImageHeap::Drop(Memory& memory) {
	auto& scheduler = m_context.GetCommandScheduler();
	Unwatch(memory);
	for (auto& view: memory.views) {
		for (auto& active: m_active_by) std::erase(active, view.get());
		for (uint64_t probe = 0; probe < view->count; ++probe) {
			Release(view->slots[(view->first + probe * view->step) / 4u]);
		}
		if (scheduler.Active()) {
			scheduler.DeferOperation([buffer = std::move(view->buffer)] {});
		}
	}
}

} // namespace Libs::Graphics
