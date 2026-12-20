#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"

#include "common/assert.h"
#include "common/diagSwitch.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <bit>
#include <deque>
#include <intrin.h>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>

#include <fmt/format.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <utility>
#include <vector>

namespace Libs::Graphics {

vk::ShaderStageFlagBits NativeShaderStage(ShaderType stage) {
	switch (stage) {
		case ShaderType::Local:
		case ShaderType::Vertex: return vk::ShaderStageFlagBits::eVertex;
		case ShaderType::Mesh: return vk::ShaderStageFlagBits::eMeshEXT;
		case ShaderType::TessellationControl: return vk::ShaderStageFlagBits::eTessellationControl;
		case ShaderType::TessellationEvaluation:
			return vk::ShaderStageFlagBits::eTessellationEvaluation;
		case ShaderType::Pixel: return vk::ShaderStageFlagBits::eFragment;
		case ShaderType::Compute: return vk::ShaderStageFlagBits::eCompute;
		default: EXIT("unknown native shader stage\n");
	}
}

vk::PipelineStageFlags ShaderPipelineStages(vk::ShaderStageFlags stages) {
	vk::PipelineStageFlags result = {};
	if (stages & vk::ShaderStageFlagBits::eVertex) {
		result |= vk::PipelineStageFlagBits::eVertexShader;
	}
	if (stages & vk::ShaderStageFlagBits::eMeshEXT) {
		result |= vk::PipelineStageFlagBits::eMeshShaderEXT;
	}
	if (stages & vk::ShaderStageFlagBits::eTessellationControl) {
		result |= vk::PipelineStageFlagBits::eTessellationControlShader;
	}
	if (stages & vk::ShaderStageFlagBits::eTessellationEvaluation) {
		result |= vk::PipelineStageFlagBits::eTessellationEvaluationShader;
	}
	if (stages & vk::ShaderStageFlagBits::eFragment) {
		result |= vk::PipelineStageFlagBits::eFragmentShader;
	}
	if (stages & vk::ShaderStageFlagBits::eCompute) {
		result |= vk::PipelineStageFlagBits::eComputeShader;
	}
	return result;
}

vk::MemoryBarrier MakeShaderWriteDependency() {
	vk::MemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                        vk::AccessFlagBits::eVertexAttributeRead |
	                        vk::AccessFlagBits::eIndexRead | vk::AccessFlagBits::eUniformRead |
	                        vk::AccessFlagBits::eIndirectCommandRead |
	                        vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite |
	                        vk::AccessFlagBits::eColorAttachmentRead |
	                        vk::AccessFlagBits::eColorAttachmentWrite;
	return barrier;
}

vk::BufferMemoryBarrier MakeGdsDependency(vk::Buffer buffer) {
	vk::BufferMemoryBarrier barrier {};
	barrier.srcAccessMask = vk::AccessFlagBits::eHostWrite | vk::AccessFlagBits::eTransferWrite |
	                        vk::AccessFlagBits::eShaderWrite;
	barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.buffer              = buffer;
	barrier.offset              = 0;
	barrier.size                = VK_WHOLE_SIZE;
	return barrier;
}

bool HasShaderBufferWrites(const ShaderStageRuntime& runtime) {
	const auto& program   = runtime.module->info;
	const auto& resources = *runtime.resources;
	EXIT_IF(resources.buffers.size() != program.info.buffers.size());
	// Address writes reach memory outside the bound buffer descriptors.
	bool has_writes = program.has_address_writes;
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		if (!program.info.buffers[i].written) {
			continue;
		}
		const auto&          value = resources.buffers[i];
		ShaderBufferResource descriptor;
		std::memcpy(descriptor.fields, value.dwords.data(), sizeof(descriptor.fields));
		// A zero stride means byte addressing. For either addressing mode a nonzero record
		// count is exactly the condition for a nonempty descriptor range.
		has_writes |= descriptor.Base48() != 0 && descriptor.NumRecords() != 0;
	}
	return has_writes;
}

void ShaderAccessBarrier(vk::CommandBuffer vk_buffer, vk::PipelineStageFlags source_stages) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
	    .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite};
	vk_buffer.pipelineBarrier(source_stages, vk::PipelineStageFlagBits::eAllCommands,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

void ShaderWriteHazardBarrier(vk::CommandBuffer      vk_buffer,
                              vk::PipelineStageFlags destination_stages) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
	    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite};
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, destination_stages,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

bool g_compute_batch_close_due = false;
bool g_cb_plain_watch          = false;
uint32_t    g_diag_cb_opcode   = 0;
const char* g_diag_cb_op       = "";

int         DiagCurrentGuestQueue();        // graphicsRun.cpp
std::string DiagSymbolName(void* address); // [diag] bufferCache.cpp
static std::map<std::pair<uint32_t, void*>, uint64_t> g_diag_recorders;
static std::unordered_map<std::string, uint64_t>      g_diag_empty_kinds;

namespace {
// What the command buffer being recorded holds (second host queue, stage 2 bookkeeping).
struct CommandBufferContent {
	bool                       plain          = true; // only batched dispatches and uploads so far
	uint32_t                   first_opcode   = 0;    // [diag] what first recorded other work
	const char*                first_op       = "";
	uint32_t                   reasons        = 0;    // [diag] every kind of other work (see ReasonBit)
	std::array<uint64_t, 4>    packets {};            // [diag] guest packet opcodes processed while it was open
	uint32_t                   plain_scopes   = 0;    // [diag] uploads and closing barriers recorded
	bool                       reads_anything = false;
	uint32_t                   dispatches     = 0;
	std::vector<ComputeAccess> accesses;
} g_cb;
// GPU-side modifications of the buffer cache by command buffers, oldest first.
struct CacheModification {
	uint64_t begin = 0, end = 0, tick = 0;
	bool     compute = false; // recorded for a guest compute queue
};
std::deque<CacheModification> g_cache_mods;
uint64_t                      g_cache_mods_overflow_tick = 0; // modifications up to here were dropped
} // namespace

namespace {
// [diag] With the file C:/Dev/kyty_queue2_reasons the hook keeps running after the first other work
// and collects every kind of it per command buffer (costs a call per recorded command).
bool ReasonsWanted() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_queue2_reasons");
	}
	return on;
}
const char* const ReasonNames[] = {"label write", "after a batched dispatch", "counts converted on the GPU",
                                   "dispatch not batchable", "dispatch preparation", "guest wait", "dma copy or fill",
                                   "write data", "other"};
uint32_t ReasonBit() {
	const std::string_view op = g_diag_cb_op;
	switch (g_diag_cb_opcode) {
		case 0x49: return 1u << 0u;
		case 0x15:
		case 0x16:
			if (op.find("batched") != std::string_view::npos && op.find("not") == std::string_view::npos) return 1u << 1u;
			if (op.find("GPU") != std::string_view::npos) return 1u << 2u;
			if (op.find("not batchable") != std::string_view::npos) return 1u << 3u;
			return 1u << 4u;
		case 0x3c:
		case 0x93: return 1u << 5u;
		case 0x50: return 1u << 6u;
		case 0x37: return 1u << 7u;
		default: return 1u << 8u;
	}
}
} // namespace

void CommandBufferHook(vk::CommandBuffer buffer) {
	if (g_compute_batch_close_due) ComputeBatchClose(buffer);
	if (g_cb_plain_watch) {
		if (g_cb.plain) {
			g_cb.first_opcode = g_diag_cb_opcode;
			g_cb.first_op     = g_diag_cb_op;
		}
		g_cb.plain = false;
		const auto bit = ReasonBit();
		// [diag] Who records it: the caller of the handle, per kind, the first time in a buffer.
		if ((g_cb.reasons & bit) == 0u && ReasonsWanted()) g_diag_recorders[{bit, _ReturnAddress()}]++;
		g_cb.reasons |= bit;
		g_cb_plain_watch = ReasonsWanted();
	}
}

void CommandBufferNotePacket(uint32_t opcode) {
	g_cb.packets[(opcode >> 6u) & 3u] |= uint64_t {1} << (opcode & 63u);
}

uint32_t CommandBufferOtherWork() {
	if (!ReasonsWanted()) return UINT32_MAX;
	// [diag] Buffers with no dispatch and no other recorder: what was processed while they were open.
	if (g_cb.reasons == 0u && g_cb.dispatches == 0u && DiagCurrentGuestQueue() > 0) {
		std::string packets;
		for (uint32_t opcode = 0; opcode < 256u; ++opcode)
			if ((g_cb.packets[opcode >> 6u] >> (opcode & 63u)) & 1u) packets += fmt::format("{:02x} ", opcode);
		g_diag_empty_kinds[fmt::format("{}/ {} uploads or barriers", packets, std::min(g_cb.plain_scopes, 3u))]++;
	}
	// Bit 30: it holds batched dispatches at all.
	return g_cb.reasons | (g_cb.dispatches != 0u ? 1u << 30u : 0u);
}

std::string CommandBufferOtherWorkNames(uint32_t kinds) {
	std::string names = (kinds >> 30u) & 1u ? "batched dispatches" : "no batched dispatch";
	for (uint32_t bit = 0; bit < 9u; ++bit)
		if ((kinds >> bit) & 1u) names += std::string(" + ") + ReasonNames[bit];
	return names;
}

void CommandBufferBegin() {
	g_cb.plain          = true;
	g_cb.reasons        = 0;
	g_cb.packets        = {};
	g_cb.plain_scopes   = 0;
	g_cb.reads_anything = false;
	g_cb.dispatches     = 0;
	g_cb.accesses.clear();
	g_cb_plain_watch = true;
}

CommandBufferPlainScope::CommandBufferPlainScope(): m_plain_watch(g_cb_plain_watch) {
	g_cb_plain_watch = false;
	g_cb.plain_scopes++;
}
CommandBufferPlainScope::~CommandBufferPlainScope() {
	g_cb_plain_watch = m_plain_watch && (g_cb.plain || ReasonsWanted());
}

void NoteCacheModification(uint64_t vaddr, uint64_t size, uint64_t tick) {
	if (size == 0u) return;
	if (!g_cache_mods.empty()) {
		auto& last = g_cache_mods.back();
		if (last.tick == tick && last.begin == vaddr && last.end == vaddr + size) return;
	}
	if (g_cache_mods.size() >= 16384u) {
		g_cache_mods_overflow_tick = std::max(g_cache_mods_overflow_tick, g_cache_mods.front().tick);
		g_cache_mods.pop_front();
	}
	g_cache_mods.push_back({vaddr, vaddr + size, tick, DiagCurrentGuestQueue() > 0});
}

static std::unordered_map<std::string, uint64_t> g_diag_first_other;
static std::unordered_map<uint32_t, uint64_t>    g_diag_reason_sets;

void DiagQueue2Sizing(uint64_t tick, uint64_t done) {
	static uint64_t last_main_tick = 0;
	static uint64_t main = 0, compute = 0, mixed = 0, empty = 0, anything = 0, nothing_pending = 0, independent = 0,
	                overlapping = 0, skippable_ticks = 0, mods_seen = 0;
	static auto last = std::chrono::steady_clock::now();
	while (!g_cache_mods.empty() && g_cache_mods.front().tick <= done) g_cache_mods.pop_front();
	if (DiagCurrentGuestQueue() <= 0) {
		last_main_tick = tick;
		main++;
	} else {
		compute++;
		if (!g_cb.plain) {
			mixed++;
			g_diag_first_other[fmt::format("{:02x} {}", g_cb.first_opcode, g_cb.first_op)]++;
			if (ReasonsWanted()) g_diag_reason_sets[g_cb.reasons]++;
		} else if (g_cb.dispatches == 0u) {
			empty++;
		} else if (g_cb.reads_anything) {
			anything++;
		} else if (last_main_tick <= done) {
			nothing_pending++; // no unfinished graphics-queue buffer before it
		} else {
			// The newest unfinished graphics-queue buffer whose modifications it touches.
			uint64_t depends = g_cache_mods_overflow_tick > done ? g_cache_mods_overflow_tick : 0u;
			for (const auto& mod: g_cache_mods) {
				if (mod.compute || mod.tick <= depends) continue;
				mods_seen++;
				for (const auto& access: g_cb.accesses) {
					if (access.address < mod.end && mod.begin < access.address + access.size) {
						depends = mod.tick;
						break;
					}
				}
			}
			if (depends == 0u) {
				independent++;
				skippable_ticks += last_main_tick - done;
			} else {
				overlapping++;
				skippable_ticks += last_main_tick > depends ? last_main_tick - depends : 0u;
			}
		}
	}
	if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] queue2 sizing 2s: %llu graphics buffers, %llu compute buffers: %llu with other work, %llu "
		             "without dispatches, %llu reading anywhere, %llu with no graphics work pending; %llu plain and "
		             "INDEPENDENT of the pending graphics work, %llu plain but touching what it modified (ticks they could "
		             "skip: %llu; modifications checked: %llu)\n",
		             static_cast<unsigned long long>(main), static_cast<unsigned long long>(compute),
		             static_cast<unsigned long long>(mixed), static_cast<unsigned long long>(empty),
		             static_cast<unsigned long long>(anything), static_cast<unsigned long long>(nothing_pending),
		             static_cast<unsigned long long>(independent), static_cast<unsigned long long>(overlapping),
		             static_cast<unsigned long long>(skippable_ticks), static_cast<unsigned long long>(mods_seen));
		std::vector<std::pair<uint64_t, std::string>> top;
		for (const auto& [text, count]: g_diag_first_other) top.emplace_back(count, text);
		std::ranges::sort(top, std::greater<>());
		std::string text;
		for (size_t i = 0; i < top.size() && i < 10u; ++i) text += fmt::format(" [{}x {}]", top[i].first, top[i].second);
		std::fprintf(stderr, "[diag] queue2 sizing: what first put other work into a compute buffer (packet opcode, note):%s\n",
		             text.c_str());
		g_diag_first_other.clear();
		if (!g_diag_reason_sets.empty()) {
			std::vector<std::pair<uint64_t, uint32_t>> sets;
			for (const auto& [mask, count]: g_diag_reason_sets) sets.emplace_back(count, mask);
			std::ranges::sort(sets, std::greater<>());
			std::string all;
			for (size_t i = 0; i < sets.size() && i < 12u; ++i) {
				std::string names;
				for (uint32_t bit = 0; bit < 9u; ++bit)
					if ((sets[i].second >> bit) & 1u) names += std::string(names.empty() ? "" : " + ") + ReasonNames[bit];
				all += fmt::format(" [{}x {}]", sets[i].first, names);
			}
			std::fprintf(stderr, "[diag] queue2 sizing: all other work per compute buffer:%s\n", all.c_str());
			g_diag_reason_sets.clear();
			std::vector<std::pair<uint64_t, std::pair<uint32_t, void*>>> who;
			for (const auto& [key, count]: g_diag_recorders) who.emplace_back(count, key);
			std::ranges::sort(who, std::greater<>());
			std::string callers;
			for (size_t i = 0; i < who.size() && i < 14u; ++i)
				callers += fmt::format(" [{}x {}: {}]", who[i].first, ReasonNames[std::countr_zero(who[i].second.first)],
				                       DiagSymbolName(who[i].second.second));
			std::fprintf(stderr, "[diag] queue2 sizing: who records the other work:%s\n", callers.c_str());
			g_diag_recorders.clear();
			std::vector<std::pair<uint64_t, std::string>> empties;
			for (const auto& [kind, count]: g_diag_empty_kinds) empties.emplace_back(count, kind);
			std::ranges::sort(empties, std::greater<>());
			std::string listed;
			for (size_t i = 0; i < empties.size() && i < 10u; ++i) listed += fmt::format(" [{}x {}]", empties[i].first, empties[i].second);
			std::fprintf(stderr, "[diag] queue2 sizing: compute buffers with no dispatch and no other recorder (packets seen):%s\n",
			             listed.c_str());
			g_diag_empty_kinds.clear();
		}
		main = compute = mixed = empty = anything = nothing_pending = independent = overlapping = skippable_ticks = mods_seen = 0;
		last = now;
	}
}

namespace {
struct ComputeBatch {
	static constexpr size_t MaxRanges = 96;
	bool pending        = false; // dispatches recorded without their closing barrier
	bool in_scope       = false; // a dispatch of the batch is being recorded
	bool reads_anything = false; // a dispatch of the batch can read memory outside its buffers
	bool has_writes     = false;
	std::vector<std::pair<uint64_t, uint64_t>> written, read; // [begin, end)
	// [diag] per 2 s
	uint64_t dispatches = 0, started = 0, conflicts = 0, overflows = 0, guest_syncs = 0, closes = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_batch;

bool Overlaps(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, uint64_t begin, uint64_t end) {
	for (const auto& [lo, hi]: ranges)
		if (begin < hi && lo < end) return true;
	return false;
}

void ComputeSyncBarrier(vk::CommandBuffer vk_buffer) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                     vk::AccessFlagBits::eIndirectCommandRead,
	    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                     vk::AccessFlagBits::eIndirectCommandRead};
	const auto stages = vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eDrawIndirect;
	vk_buffer.pipelineBarrier(stages, stages, vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

void ClearRanges() {
	g_batch.written.clear();
	g_batch.read.clear();
	g_batch.reads_anything = false;
	g_batch.has_writes     = false;
}
} // namespace

bool ComputeBatchEnabled() {
	static int64_t checked = 0;
	static bool    on      = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = !std::filesystem::exists("C:/Dev/kyty_computebatch_off");
	}
	return on;
}

bool ComputeBatchPending() {
	return g_batch.pending;
}

void ComputeBatchClose(vk::CommandBuffer vk_buffer) {
	g_compute_batch_close_due = false;
	if (!g_batch.pending) return;
	g_batch.pending = false;
	ClearRanges();
	g_batch.closes++;
	// The barrier every dispatch used to end with.
	ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eDrawIndirect);
}

void ComputeBatchSync(vk::CommandBuffer vk_buffer) {
	if (!g_batch.pending || (g_batch.written.empty() && !g_batch.has_writes)) return;
	ComputeSyncBarrier(vk_buffer);
	ClearRanges();
	g_batch.guest_syncs++;
}

void ComputeBatchDispatch(vk::CommandBuffer vk_buffer, std::span<const ComputeAccess> accesses, bool reads_anything) {
	auto& b          = g_batch;
	bool  has_writes = false;
	for (const auto& access: accesses) has_writes |= access.written;
	if (!b.pending) {
		// The first of a batch comes after whatever was recorded before, as every writer used to.
		if (has_writes) ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		b.pending = true;
		b.started++;
	} else {
		bool conflict = (reads_anything && b.has_writes) || (has_writes && b.reads_anything);
		for (size_t i = 0; i < accesses.size() && !conflict; ++i) {
			const auto begin = accesses[i].address;
			const auto end   = begin + accesses[i].size;
			conflict = Overlaps(b.written, begin, end) || (accesses[i].written && Overlaps(b.read, begin, end));
		}
		const bool overflow = b.written.size() + b.read.size() + accesses.size() > ComputeBatch::MaxRanges;
		if (conflict || overflow) {
			ComputeSyncBarrier(vk_buffer);
			ClearRanges();
			(conflict ? b.conflicts : b.overflows)++;
		}
	}
	for (const auto& access: accesses)
		(access.written ? b.written : b.read).emplace_back(access.address, access.address + access.size);
	b.has_writes |= has_writes;
	b.reads_anything |= reads_anything;
	b.dispatches++;
	// Second host queue bookkeeping: what this command buffer's dispatches touch.
	g_cb.dispatches++;
	g_cb.reads_anything |= reads_anything;
	if (g_cb.accesses.size() + accesses.size() <= 8192u) {
		g_cb.accesses.insert(g_cb.accesses.end(), accesses.begin(), accesses.end());
	} else {
		g_cb.plain = false;
	}
	if (const auto now = std::chrono::steady_clock::now(); now - b.last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] compute batches 2s: %llu dispatches in %llu batches; barriers inside: %llu for a range "
		             "conflict, %llu for too many ranges, %llu at guest syncs; %llu closed by other work\n",
		             static_cast<unsigned long long>(b.dispatches), static_cast<unsigned long long>(b.started),
		             static_cast<unsigned long long>(b.conflicts), static_cast<unsigned long long>(b.overflows),
		             static_cast<unsigned long long>(b.guest_syncs), static_cast<unsigned long long>(b.closes));
		b.dispatches = b.started = b.conflicts = b.overflows = b.guest_syncs = b.closes = 0;
		b.last = now;
	}
}

ComputeBatchScope::ComputeBatchScope(): m_plain_watch(g_cb_plain_watch) {
	g_batch.in_scope          = true;
	g_compute_batch_close_due = false;
	g_cb_plain_watch          = false;
}
ComputeBatchScope::~ComputeBatchScope() {
	g_batch.in_scope          = false;
	g_compute_batch_close_due = g_batch.pending;
	g_cb_plain_watch          = m_plain_watch && (g_cb.plain || ReasonsWanted());
}

void ShaderWriteBarrier(vk::CommandBuffer vk_buffer, vk::PipelineStageFlags source_stages) {
	const auto barrier = MakeShaderWriteDependency();
	vk_buffer.pipelineBarrier(source_stages,
	                          vk::PipelineStageFlagBits::eComputeShader |
	                              vk::PipelineStageFlagBits::eAllGraphics |
	                              vk::PipelineStageFlagBits::eTransfer,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

} // namespace Libs::Graphics
