#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"

#include "common/assert.h"
#include "common/diagSwitch.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <bit>
#include <deque>
#include <intrin.h>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>

#include <fmt/format.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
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

void ShaderAccessBarrier(CommandRecorder vk_buffer, vk::PipelineStageFlags source_stages) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
	    .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite};
	vk_buffer.pipelineBarrier(source_stages, vk::PipelineStageFlagBits::eAllCommands,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

void ShaderWriteHazardBarrier(CommandRecorder vk_buffer,
                              vk::PipelineStageFlags destination_stages) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
	    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite};
	vk_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, destination_stages,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

bool g_compute_batch_close_due_by[2] = {};
bool g_cb_plain_watch_by[2]          = {};
uint32_t    g_diag_cb_opcode   = 0;
const char* g_diag_cb_op       = "";

int         DiagCurrentGuestQueue();        // graphicsRun.cpp
std::string DiagSymbolName(void* address); // [diag] bufferCache.cpp
static std::map<std::pair<uint32_t, void*>, uint64_t> g_diag_recorders;
static std::map<void*, uint64_t>                      g_diag_graphics_recorders;
static std::unordered_map<std::string, uint64_t>      g_diag_empty_kinds;

namespace {
// What the command buffer being recorded holds (second host queue, stage 2 bookkeeping).
struct CommandBufferContent {
	bool                       plain          = true; // only batched dispatches and uploads so far
	uint32_t                   first_opcode   = 0;    // [diag] what first recorded other work
	void*                      first_caller   = nullptr;
	const char*                first_op       = "";
	uint32_t                   reasons        = 0;    // [diag] every kind of other work (see ReasonBit)
	std::array<uint64_t, 4>    packets {};            // [diag] guest packet opcodes processed while it was open
	uint32_t                   plain_scopes   = 0;    // [diag] uploads and closing barriers recorded
	bool                       reads_anything = false;
	uint32_t                   dispatches     = 0;
	std::vector<ComputeAccess> accesses;
} g_cb_by[2]; // per recorder
CommandBufferContent& CbNow() { return g_cb_by[g_gpu_recorder]; }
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

// Thread split, the two recorders ordered by conflict (commandScheduler.cpp). While on, the access notes
// below run and are asked at the time of the access: does it depend on work in the OTHER recorder's
// open command buffer? If so that buffer is submitted first (RecorderConflict).
bool     RecorderOverlapOn();
uint64_t RecorderTick();           // the caller's recorder's tick (reserves it)
uint64_t OtherRecorderOpenFirst(); // the oldest tick the other recorder's open buffer holds, 0 = none
void     RecorderConflict(const char* why);
void     RecorderSideBySide(bool other_open); // [diag]

static void* g_diag_close_caller = nullptr; // [diag] who took the handle that closed a batch

void CommandBufferHook(CommandRecorder buffer) {
	if (RecorderBatchCloseDue()) {
		g_diag_close_caller = _ReturnAddress();
		ComputeBatchClose(buffer);
		g_diag_close_caller = nullptr;
	}
	if (RecorderPlainWatch()) {
		if (CbNow().plain) {
			CbNow().first_opcode = g_diag_cb_opcode;
			CbNow().first_op     = g_diag_cb_op;
			CbNow().first_caller = _ReturnAddress();
			// A recorder that tells the tracking nothing: after everything the other buffer holds.
			if (RecorderOverlapOn()) RecorderConflict("an undeclared recorder");
		}
		CbNow().plain = false;
		const auto bit = ReasonBit();
		// [diag] Who records it: the caller of the handle, per kind, the first time in a buffer.
		if ((CbNow().reasons & bit) == 0u && ReasonsWanted()) g_diag_recorders[{bit, _ReturnAddress()}]++;
		CbNow().reasons |= bit;
		RecorderPlainWatch() = ReasonsWanted();
		// [diag] Every undeclared recorder in graphics-queue buffers, by the function that took the handle.
		if (RecorderPlainWatch() && DiagCurrentGuestQueue() == 0) g_diag_graphics_recorders[_ReturnAddress()]++;
	}
}

void CommandBufferNotePacket(uint32_t opcode) {
	CbNow().packets[(opcode >> 6u) & 3u] |= uint64_t {1} << (opcode & 63u);
}

uint32_t CommandBufferOtherWork() {
	if (!ReasonsWanted()) return UINT32_MAX;
	// [diag] Buffers with no dispatch and no other recorder: what was processed while they were open.
	if (CbNow().reasons == 0u && CbNow().dispatches == 0u && DiagCurrentGuestQueue() > 0) {
		std::string packets;
		for (uint32_t opcode = 0; opcode < 256u; ++opcode)
			if ((CbNow().packets[opcode >> 6u] >> (opcode & 63u)) & 1u) packets += fmt::format("{:02x} ", opcode);
		g_diag_empty_kinds[fmt::format("{}/ {} uploads or barriers", packets, std::min(CbNow().plain_scopes, 3u))]++;
	}
	// Bit 30: it holds batched dispatches at all.
	return CbNow().reasons | (CbNow().dispatches != 0u ? 1u << 30u : 0u);
}

std::string CommandBufferOtherWorkNames(uint32_t kinds) {
	std::string names = (kinds >> 30u) & 1u ? "batched dispatches" : "no batched dispatch";
	for (uint32_t bit = 0; bit < 9u; ++bit)
		if ((kinds >> bit) & 1u) names += std::string(" + ") + ReasonNames[bit];
	return names;
}

namespace {
bool    g_overlap_enabled    = false;
int64_t g_overlap_enabled_at = 0;
// The tracking runs for the measurement and for the real thing.
bool OverlapMeasureOn() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked            = now;
		const bool enabled = std::filesystem::exists("C:/Dev/kyty_queue2_overlap");
		if (enabled && !g_overlap_enabled) g_overlap_enabled_at = now;
		g_overlap_enabled = enabled;
		on                = enabled || std::filesystem::exists("C:/Dev/kyty_overlap_measure");
	}
	return on || RecorderOverlapOn();
}
// Per block (or superblock): the newest tick of each kind of access by one lane.
struct OverlapBlock {
	uint64_t shader_write = 0; // a shader bound it for writing
	uint64_t copy_write   = 0; // the emulator wrote it: an upload of guest memory, a merge's new buffer
	uint64_t copy_read    = 0; // the emulator read it: a merge's old buffers, a readback or download copy
	uint64_t shader_read  = 0; // a shader bound it for reading (only the strict rule asks)
	uint64_t program      = 0; // [diag] the shader of the last shader access
};
// [diag] The strict shader rule (run-time file C:/Dev/kyty_overlap_strict): shader accesses of the two queues conflict.
bool OverlapStrictOn() {
	static int64_t checked = 0; // read and written with the renderer
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_overlap_strict");
	}
	return on;
}
uint64_t g_overlap_program = 0; // the shader whose bindings are being prepared (OverlapNoteProgram)
struct StrictDiag {
	std::map<std::string, uint64_t> pairs;
	uint64_t                        hits = 0, exact = 0, block_only = 0, giant = 0, unknown = 0;
	int64_t                         last = 0;
} g_strict_diag;
// [diag] Per lane and 64 KiB block: the exact range of the last shader write and of the last shader read (strict mode).
struct StrictRange {
	uint64_t address = 0, size = 0;
};
std::array<std::array<std::unordered_map<uint64_t, StrictRange>, 2>, 2> g_strict_ranges; // [lane][0 write, 1 read]
thread_local uint64_t t_strict_address = 0, t_strict_size = 0; // the access being noted
thread_local uint64_t t_strict_block   = ~uint64_t {0};        // the block being checked (~0: not a block of a small range)
void StrictHit(const char* what, int lane, uint64_t their_program) {
	auto& d = g_strict_diag;
	d.hits++;
	// Do the two ranges really overlap, or do they only share the block?
	const bool  their_write = std::strstr(what, "written") != nullptr;
	const char* kind        = "unknown ranges";
	std::string ranges;
	if (t_strict_size > (uint64_t {16} << 20u)) {
		d.giant++;
		kind = "a binding over 16 MiB";
	} else if (t_strict_block != ~uint64_t {0}) {
		const auto& table = g_strict_ranges[static_cast<size_t>(1 - lane)][their_write ? 0u : 1u];
		if (const auto found = table.find(t_strict_block); found != table.end()) {
			const auto& theirs = found->second;
			const bool  overlap = theirs.address < t_strict_address + t_strict_size && t_strict_address < theirs.address + theirs.size;
			if (theirs.size > (uint64_t {16} << 20u)) {
				d.giant++;
				kind = "against a binding over 16 MiB";
			} else if (overlap) {
				d.exact++;
				kind   = "EXACT OVERLAP";
				ranges = fmt::format(" 0x{:x}+0x{:x} vs 0x{:x}+0x{:x}", t_strict_address, t_strict_size, theirs.address, theirs.size);
			} else {
				d.block_only++;
				kind = "same block only";
			}
		} else {
			d.unknown++;
		}
	} else {
		d.unknown++;
	}
	if (d.pairs.size() < 4096u)
		d.pairs[fmt::format("{}: queue {} program 0x{:x} {} program 0x{:x}{}", kind, lane, g_overlap_program, what, their_program,
		                    ranges.size() < 60u && d.pairs.size() < 512u ? ranges : std::string {})]++;
	if (const auto now = Common::CoarseNowNs(); now - d.last > 2'000'000'000ll) {
		d.last = now;
		std::vector<std::pair<uint64_t, const std::string*>> order;
		for (const auto& [text, count]: d.pairs) order.emplace_back(count, &text);
		std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
		std::string list;
		for (size_t i = 0; i < order.size() && i < 10u; ++i) list += fmt::format(" [{}x {}]", order[i].first, *order[i].second);
		std::fprintf(stderr, "[diag] strict order 2s: %llu shader accesses met a shader access in the other queue's OPEN buffer "
		             "(the strict rule submitted it first): %llu ranges really overlap, %llu only share a 64 KiB block, %llu with a "
		             "binding over 16 MiB, %llu other; %zu distinct pairs:%s\n",
		             static_cast<unsigned long long>(d.hits), static_cast<unsigned long long>(d.exact),
		             static_cast<unsigned long long>(d.block_only), static_cast<unsigned long long>(d.giant),
		             static_cast<unsigned long long>(d.unknown), d.pairs.size(), list.c_str());
		d.hits = d.exact = d.block_only = d.giant = d.unknown = 0;
		d.pairs.clear();
	}
}
// Guest addresses below 2^37 in 64 KiB blocks; ranges over 16 MiB in 16 MiB superblocks.
constexpr uint64_t OverlapLimit      = uint64_t {1} << 37u;
constexpr uint32_t OverlapBlockBits  = 16, OverlapSuperBits = 24;
constexpr uint64_t OverlapSmallBlocks = 256;
struct OverlapLane {
	std::vector<OverlapBlock> blocks;  // ranges up to 16 MiB: by block
	std::vector<OverlapBlock> supers;  // larger ranges: by superblock
	std::vector<OverlapBlock> summary; // the newest block-tracked access inside each superblock
	// Accesses that cannot be placed: shaders writing by address, copies outside the tracked space,
	// the write-tracking scan (reads what every shader wrote).
	uint64_t writes_anywhere = 0, copies_anywhere = 0, scan = 0;
	uint64_t reads_anywhere = 0, any_shader_read = 0; // (only the strict rule asks)
	uint64_t anywhere_program = 0;                    // [diag] the last shader that read or wrote by address
	uint64_t any_shader_write = 0, any_copy_write = 0, any_copy_read = 0, newest = 0;
	uint64_t heap_use = 0, heap_update = 0, image_transition = 0;
	uint64_t last_tick = 0; // the lane's newest submitted buffer
	void Allocate() {
		if (!blocks.empty()) return;
		blocks.resize(OverlapLimit >> OverlapBlockBits);
		supers.resize(OverlapLimit >> OverlapSuperBits);
		summary.resize(OverlapLimit >> OverlapSuperBits);
	}
};
std::array<OverlapLane, 2> g_ov_lanes;
// An end-of-pipe label that reached the guest at once (the immediate label path), per lane: the
// newest tick of that lane it stands for. Work the other lane records after it may rely on the work in
// front of the label, so it waits for it.
std::array<uint64_t, 2> g_ov_label_floor {};
struct OverlapOpen {
	uint64_t    tick   = 0;
	uint64_t    dep    = 0; // the newest tick of the other lane it conflicts with
	const char* why    = "";
	const char* shared = nullptr;
	uint32_t    notes  = 0;
} g_ov_by[2]; // per recorder
OverlapOpen& OvNow() { return g_ov_by[g_gpu_recorder]; }
// [diag] A caller names its conflicts (the reason shown in "recorder overlap 2s").
thread_local const char* t_overlap_why_as = nullptr;
void OverlapDepend(uint64_t tick, const char* why) {
	if (t_overlap_why_as != nullptr) why = t_overlap_why_as;
	if (tick > OvNow().dep) {
		OvNow().dep = tick;
		OvNow().why = why;
	}
	// Recorders ordered by conflict: the other lane's access is in its open buffer.
	if (tick != 0u && RecorderOverlapOn()) {
		if (const auto first = OtherRecorderOpenFirst(); first != 0u && tick >= first) RecorderConflict(why);
	}
}
// The tick an access is noted with.
uint64_t NoteTick() {
	return RecorderOverlapOn() ? RecorderTick() : OvNow().tick;
}
// With the compute lane on the compute-only queue, a buffer's lane is where its scheduler put it,
// not its guest queue (a compute-queue dispatch with images stays on the main queue).
int g_overlap_host_lane = -1;
int OverlapLaneNow() {
	if (RecorderOverlapOn()) return static_cast<int>(g_gpu_recorder); // a lane per recorder
	if (g_overlap_host_lane >= 0) return g_overlap_host_lane;
	const auto queue = DiagCurrentGuestQueue();
	return queue < 0 ? -1 : queue > 0 ? 1 : 0;
}

enum class OverlapAccess { ShaderRead, ShaderWrite, CopyRead, CopyWrite };

// The model. Two kinds of access:
//  - by the game's shaders, through a bound range or by address. Between the two queues these are
//    the game's business: the console runs the queues side by side, what the game submits to one
//    queue without waiting for the other is independent of it, its waits are honoured because a
//    label reaches it only when the work in front of it is done, and it submits a frame only after
//    the one before has completed. No shader access conflicts with another shader access.
//  - by the emulator: uploads of guest memory into the cache's buffers, merges of cache buffers,
//    readback and download copies, the write-tracking scan. The game knows nothing of these, so
//    they are ordered: a copy that READS a range comes after the other queue's shader writes and
//    copy writes of it; a copy that WRITES a range after its copy reads and copy writes; a shader
//    that reads a range (or anything, by address) after the copy writes of it (an upload it relies
//    on); a shader that writes a range after the copy reads of it (a copy must see the old data).
void OverlapNote(uint64_t vaddr, uint64_t size, OverlapAccess access) {
	if (size == 0u || !OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	auto& own   = g_ov_lanes[static_cast<size_t>(lane)];
	auto& other = g_ov_lanes[static_cast<size_t>(1 - lane)];
	own.Allocate();
	other.Allocate();
	const auto tick = NoteTick();
	{
		// The same access again in this command buffer (draw after draw): already checked and marked.
		struct Recent {
			uint64_t      vaddr = 0, size = 0, tick = 0;
			OverlapAccess access = OverlapAccess::ShaderRead;
		};
		static std::array<Recent, 1024> recent {};
		auto& slot = recent[((vaddr >> 6u) ^ (vaddr >> 20u) ^ size ^ (static_cast<uint64_t>(access) * 0x155u)) & 1023u];
		if (slot.vaddr == vaddr && slot.size == size && slot.tick == tick && slot.access == access) return;
		slot = {vaddr, size, tick, access};
	}
	OvNow().notes++;
	own.newest = tick;
	const bool copy  = access == OverlapAccess::CopyRead || access == OverlapAccess::CopyWrite;
	const bool write = access == OverlapAccess::ShaderWrite || access == OverlapAccess::CopyWrite;
	// [diag] The strict rule: a shader access also follows the other queue's shader accesses of the range.
	const bool strict = !copy && OverlapStrictOn();
	t_strict_address  = vaddr;
	t_strict_size     = size;
	t_strict_block    = ~uint64_t {0};
	const auto strict_depend = [&](uint64_t their_tick, const char* what, uint64_t their_program) {
		if (their_tick == 0u) return;
		if (const auto first = RecorderOverlapOn() ? OtherRecorderOpenFirst() : 0u; first != 0u && their_tick >= first)
			StrictHit(what, lane, their_program);
		OverlapDepend(their_tick, "STRICT: a shader access of a range the other queue's shader accessed");
	};
	// What the other lane did that this access must follow, per block.
	const auto depend = [&](const OverlapBlock& theirs, const char* where) {
		if (strict) {
			if (access == OverlapAccess::ShaderRead) {
				strict_depend(theirs.shader_write, "reads what was written by", theirs.program);
			} else {
				strict_depend(theirs.shader_write, "writes what was written by", theirs.program);
				strict_depend(theirs.shader_read, "writes what was read by", theirs.program);
			}
		}
		switch (access) {
			case OverlapAccess::ShaderRead: OverlapDepend(theirs.copy_write, where); break;
			case OverlapAccess::ShaderWrite: OverlapDepend(theirs.copy_read, where); break;
			case OverlapAccess::CopyRead: OverlapDepend(std::max(theirs.shader_write, theirs.copy_write), where); break;
			case OverlapAccess::CopyWrite: OverlapDepend(std::max(theirs.copy_read, theirs.copy_write), where); break;
		}
	};
	const auto mark = [&](OverlapBlock& mine) {
		switch (access) {
			case OverlapAccess::ShaderRead: // nothing of the other lane has to follow a shader read (but by the strict rule)
				mine.shader_read = tick;
				mine.program     = g_overlap_program;
				break;
			case OverlapAccess::ShaderWrite:
				mine.shader_write = tick;
				mine.program      = g_overlap_program;
				break;
			case OverlapAccess::CopyRead: mine.copy_read = tick; break;
			case OverlapAccess::CopyWrite: mine.copy_write = tick; break;
		}
	};
	// The other lane's accesses that cannot be placed.
	if (access == OverlapAccess::CopyRead) OverlapDepend(other.writes_anywhere, "a copy after a shader writing by address");
	// (A shader write need not follow the other queue's write-tracking scan: the scan only copies the
	// bits, so a write that lands first is seen early, never lost.)
	OverlapDepend(other.copies_anywhere, "a copy outside the tracked space");
	if (strict) {
		// Against the other queue's shaders that address memory directly.
		strict_depend(other.writes_anywhere, write ? "writes, after a writer by address:" : "reads, after a writer by address:",
		              other.anywhere_program);
		if (write) strict_depend(other.reads_anywhere, "writes, after a reader by address:", other.anywhere_program);
	}
	if (access == OverlapAccess::ShaderRead) own.any_shader_read = tick;
	if (access == OverlapAccess::ShaderWrite) own.any_shader_write = tick;
	if (access == OverlapAccess::CopyWrite) own.any_copy_write = tick;
	if (access == OverlapAccess::CopyRead) own.any_copy_read = tick;
	const auto end = vaddr + size;
	if (end > OverlapLimit || end < vaddr) {
		// Outside the tracked space: it conflicts with whatever it could conflict with anywhere.
		switch (access) {
			case OverlapAccess::ShaderRead: OverlapDepend(other.any_copy_write, "a range outside the tracked space"); break;
			case OverlapAccess::ShaderWrite: OverlapDepend(other.any_copy_read, "a range outside the tracked space"); break;
			case OverlapAccess::CopyRead:
				OverlapDepend(std::max(other.any_shader_write, other.any_copy_write), "a range outside the tracked space");
				break;
			case OverlapAccess::CopyWrite:
				OverlapDepend(std::max(other.any_copy_read, other.any_copy_write), "a range outside the tracked space");
				break;
		}
		if (copy) own.copies_anywhere = tick;
		if (access == OverlapAccess::ShaderWrite) own.writes_anywhere = tick;
		return;
	}
	(void)write;
	const auto first_super = vaddr >> OverlapSuperBits, last_super = (end - 1u) >> OverlapSuperBits;
	const auto first = vaddr >> OverlapBlockBits, last = (end - 1u) >> OverlapBlockBits;
	if (last - first < OverlapSmallBlocks) {
		for (uint64_t block = first; block <= last; ++block) {
			t_strict_block = block;
			depend(other.blocks[block], "a range the other queue copies or wrote");
			mark(own.blocks[block]);
			if (strict) g_strict_ranges[static_cast<size_t>(lane)][access == OverlapAccess::ShaderWrite ? 0u : 1u][block] = {vaddr, size};
		}
		t_strict_block = ~uint64_t {0};
		for (uint64_t super = first_super; super <= last_super; ++super) {
			depend(other.supers[super], "a range over 16 MiB the other queue copies or wrote");
			mark(own.summary[super]);
		}
	} else {
		for (uint64_t super = first_super; super <= last_super; ++super) {
			depend(other.supers[super], "a range over 16 MiB against one of the other queue");
			depend(other.summary[super], "a range over 16 MiB against the other queue's ranges");
			mark(own.supers[super]);
		}
	}
}
} // namespace

// [diag] KYTY_DIAG_ORDER=1 (two execution lanes): shader accesses of one guest queue that execute AFTER a newer
// conflicting shader access of the other queue (the newer operation ran ahead). The conflict model above takes it that
// the game itself orders what its two queues share; in free order the emulator relies on that too. Per 4 KiB page and
// queue: the newest operation sequence that read and that wrote it (direct-mapped, a page of another address evicts).
namespace {
struct OrderEntry {
	uint64_t page = ~uint64_t {0}, read = 0, write = 0;
};
constexpr uint64_t OrderSlots = uint64_t {1} << 20u;
std::array<std::vector<OrderEntry>, 2> g_order_pages;
std::array<uint64_t, 2>                g_order_any_read {}, g_order_any_write {};
struct OrderDiag {
	uint64_t checked = 0, large = 0, write_after_read = 0, write_after_write = 0, read_after_write = 0;
	uint64_t write_after_any_read = 0, any_write_after = 0, any_read_after_write = 0, max_distance = 0;
	std::string examples;
	uint32_t    example_count = 0;
	int64_t     last          = 0;
} g_order_diag;
uint64_t g_order_program = 0; // the shader whose bindings are being prepared
bool OrderCheckOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DIAG_ORDER");
		return value != nullptr && value[0] == '1';
	}();
	return on;
}
void OrderReport() {
	auto& d = g_order_diag;
	const auto now = Common::CoarseNowNs();
	if (now - d.last < 2'000'000'000ll) return;
	d.last = now;
	std::fprintf(stderr,
	             "[diag] order check 2s: %llu shader accesses of bound ranges (%llu over 1 MiB, not checked); ran BEHIND a "
	             "newer access of the other queue: %llu writes behind a read, %llu writes behind a write, %llu reads behind a write "
	             "(newest by up to %llu operations); by address: %llu bound writes behind a newer reader by address, %llu writers by "
	             "address behind any newer access, %llu readers by address behind a newer write%s\n",
	             static_cast<unsigned long long>(d.checked), static_cast<unsigned long long>(d.large),
	             static_cast<unsigned long long>(d.write_after_read), static_cast<unsigned long long>(d.write_after_write),
	             static_cast<unsigned long long>(d.read_after_write), static_cast<unsigned long long>(d.max_distance),
	             static_cast<unsigned long long>(d.write_after_any_read), static_cast<unsigned long long>(d.any_write_after),
	             static_cast<unsigned long long>(d.any_read_after_write), d.examples.c_str());
	const auto last = d.last;
	d               = {};
	d.last          = last;
}
// The queue and the sequence of the operation that is executing (false: none, or not a lane's operation).
bool OrderNow(int& lane, uint64_t& sequence) {
	if (!OrderCheckOn()) return false;
	sequence = GpuOperationSequence();
	if (sequence == 0u) return false;
	const auto queue = DiagCurrentGuestQueue();
	if (queue < 0) return false;
	lane = queue > 0 ? 1 : 0;
	return true;
}
void OrderCheck(uint64_t vaddr, uint64_t size, bool write) {
	int      lane     = 0;
	uint64_t sequence = 0;
	if (size == 0u || !OrderNow(lane, sequence)) return;
	auto& own   = g_order_pages[static_cast<size_t>(lane)];
	auto& other = g_order_pages[static_cast<size_t>(1 - lane)];
	if (own.empty()) own.resize(OrderSlots);
	if (other.empty()) other.resize(OrderSlots);
	auto& d = g_order_diag;
	d.checked++;
	const auto first = vaddr >> 12u;
	const auto last  = (vaddr + size - 1u) >> 12u;
	if (last - first >= 256u) {
		// A binding over 1 MiB (the game binds whole heaps and reads parts): its pages say nothing.
		d.large++;
		OrderReport();
		return;
	}
	uint64_t behind_read = 0, behind_write = 0; // the newest sequence of the other queue this access is behind
	for (uint64_t page = first; page <= last; ++page) {
		const auto& theirs = other[page & (OrderSlots - 1u)];
		if (theirs.page == page) {
			if (theirs.write > sequence) behind_write = std::max(behind_write, theirs.write);
			if (write && theirs.read > sequence) behind_read = std::max(behind_read, theirs.read);
		}
		auto& mine = own[page & (OrderSlots - 1u)];
		if (mine.page != page) mine = {page, 0, 0};
		(write ? mine.write : mine.read) = std::max(write ? mine.write : mine.read, sequence);
	}
	if (behind_write != 0u) (write ? d.write_after_write : d.read_after_write)++;
	if (behind_read != 0u) d.write_after_read++;
	if (write && g_order_any_read[static_cast<size_t>(1 - lane)] > sequence) d.write_after_any_read++;
	if (const auto newest = std::max(behind_read, behind_write); newest != 0u) {
		d.max_distance = std::max(d.max_distance, newest - sequence);
		if (d.example_count < 4u) {
			d.example_count++;
			d.examples += fmt::format("; [queue {} op {} {} 0x{:x}+0x{:x} behind the other queue's {} op {}, program 0x{:x}]", lane,
			                          sequence, write ? "writes" : "reads", vaddr, size, behind_write != 0u ? "write" : "read",
			                          newest, g_order_program);
		}
	}
	OrderReport();
}
void OrderCheckAnywhere(bool write) {
	int      lane     = 0;
	uint64_t sequence = 0;
	if (!OrderNow(lane, sequence)) return;
	auto& d = g_order_diag;
	const auto o = static_cast<size_t>(1 - lane);
	if (write) {
		if (g_order_any_read[o] > sequence || g_order_any_write[o] > sequence) d.any_write_after++;
		g_order_any_write[static_cast<size_t>(lane)] = std::max(g_order_any_write[static_cast<size_t>(lane)], sequence);
	} else {
		if (g_order_any_write[o] > sequence) d.any_read_after_write++;
		g_order_any_read[static_cast<size_t>(lane)] = std::max(g_order_any_read[static_cast<size_t>(lane)], sequence);
	}
	OrderReport();
}
} // namespace

void OverlapNoteProgram(uint64_t shader_hash) {
	g_order_program   = shader_hash;
	g_overlap_program = shader_hash;
}

// A range bound to a shader.
void SetOverlapHostLane(int lane) {
	g_overlap_host_lane = lane;
}

void OverlapNoteBuffer(uint64_t vaddr, uint64_t size, bool write) {
	OrderCheck(vaddr, size, write); // [diag]
	OverlapNote(vaddr, size, write ? OverlapAccess::ShaderWrite : OverlapAccess::ShaderRead);
}

// A range the emulator copies from or to (uploads, merges, readback and download copies).
void OverlapNoteCopy(uint64_t vaddr, uint64_t size, bool write) {
	OverlapNote(vaddr, size, write ? OverlapAccess::CopyWrite : OverlapAccess::CopyRead);
}

void OverlapNoteCopyAs(uint64_t vaddr, uint64_t size, bool write, const char* why) {
	t_overlap_why_as = why;
	OverlapNote(vaddr, size, write ? OverlapAccess::CopyWrite : OverlapAccess::CopyRead);
	t_overlap_why_as = nullptr;
}

// A shader that addresses memory directly. Reading: after every upload the other queue recorded (its
// own synchronization found those pages clean and recorded nothing). Writing: before any copy can
// read what it wrote, so it follows the other queue's copy reads and scan, and their later copies
// follow it.
void OverlapNoteAnywhere(bool write) {
	OrderCheckAnywhere(write); // [diag]
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	auto& own   = g_ov_lanes[static_cast<size_t>(lane)];
	auto& other = g_ov_lanes[static_cast<size_t>(1 - lane)];
	OvNow().notes++;
	own.newest = NoteTick();
	if (OverlapStrictOn()) {
		// [diag] The strict rule: after the other queue's shader writes (a writer: after its reads too).
		const auto their = write ? std::max(other.any_shader_write, other.any_shader_read) : other.any_shader_write;
		if (their != 0u) {
			if (const auto first = RecorderOverlapOn() ? OtherRecorderOpenFirst() : 0u; first != 0u && their >= first)
				StrictHit(write ? "writes by address, after a shader access of" : "reads by address, after a shader write of", lane,
				          other.anywhere_program);
			OverlapDepend(their, "STRICT: an access by address after the other queue's shader access");
		}
	}
	own.anywhere_program = g_overlap_program;
	if (write) {
		OverlapDepend(other.any_copy_read, "writes by address after a copy");
		own.writes_anywhere = own.any_shader_write = NoteTick();
	} else {
		OverlapDepend(other.any_copy_write, "reads by address after an upload");
		own.reads_anywhere = own.any_shader_read = NoteTick();
	}
}

// The write-tracking scan reads what every shader wrote before it: after every shader write of the
// other queue, and before its later ones.
void OverlapNoteReadsEverything() {
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	auto& own   = g_ov_lanes[static_cast<size_t>(lane)];
	auto& other = g_ov_lanes[static_cast<size_t>(1 - lane)];
	OverlapDepend(other.any_shader_write, "the write-tracking scan after shader writes");
	own.scan = own.newest = NoteTick();
}

// The immediate label path wrote an end-of-pipe label while this buffer (and the ones before it on
// its lane) may still be unfinished.
static std::array<uint64_t, 2> g_ov_immediate_labels {};
void OverlapNoteImmediateLabel() {
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	g_ov_immediate_labels[static_cast<size_t>(lane)]++;
	g_ov_label_floor[static_cast<size_t>(lane)] = std::max(g_ov_label_floor[static_cast<size_t>(lane)], NoteTick());
}

void OverlapNoteHeapUse() {
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	auto& own   = g_ov_lanes[static_cast<size_t>(lane)];
	auto& other = g_ov_lanes[static_cast<size_t>(1 - lane)];
	OverlapDepend(other.heap_update, "the image heap: a table update of the other queue");
	OverlapDepend(other.image_transition, "the image heap: an image transition of the other queue");
	own.heap_use = own.newest = NoteTick();
}

void OverlapNoteHeapUpdate() {
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	auto& own   = g_ov_lanes[static_cast<size_t>(lane)];
	auto& other = g_ov_lanes[static_cast<size_t>(1 - lane)];
	OverlapDepend(std::max(other.heap_use, other.heap_update), "an image heap table update after the other queue's use");
	own.heap_update = own.newest = NoteTick();
}

void OverlapNoteImageTransition() {
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	auto& own   = g_ov_lanes[static_cast<size_t>(lane)];
	auto& other = g_ov_lanes[static_cast<size_t>(1 - lane)];
	OverlapDepend(other.heap_use, "an image transition after the other queue's image heap use");
	own.image_transition = own.newest = NoteTick();
}

void OverlapNoteImage(std::array<uint64_t, 2>& last_use) {
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	OvNow().notes++;
	OverlapDepend(last_use[static_cast<size_t>(1 - lane)], "an image the other queue used");
	last_use[static_cast<size_t>(lane)] = NoteTick();
	g_ov_lanes[lane].newest             = NoteTick();
}

void OverlapNoteShared(const char* what) {
	if (OvNow().shared == nullptr) OvNow().shared = what;
	// Recorders ordered by conflict: something both use that the notes do not describe.
	if (RecorderOverlapOn()) RecorderConflict(what);
}

// Recorders ordered by conflict: a declared recorder begins (a draw, a dispatch, a copy). If the other
// recorder's open buffer holds work that the notes do not describe, the caller's comes after it.
static void RecorderScopeBegin() {
	if (!RecorderOverlapOn()) return;
	const auto first = OtherRecorderOpenFirst();
	if (first == 0u) {
		RecorderSideBySide(false);
		return;
	}
	const auto other = 1u - g_gpu_recorder;
	if (!g_cb_by[other].plain) {
		RecorderConflict("the other buffer holds an undeclared recorder's work");
	} else if (g_ov_by[other].shared != nullptr) {
		RecorderConflict(g_ov_by[other].shared);
	} else if (g_ov_label_floor[other] >= first) {
		RecorderConflict("the other queue wrote a label at once");
	} else {
		RecorderSideBySide(true);
	}
}

uint64_t OverlapDependency(int lane, uint64_t newest) {
	static std::array<uint64_t, 2> buffers {}, less {}, none {};
	static auto                    last = std::chrono::steady_clock::now();
	uint64_t                       dependency = newest;
	const auto                     l = static_cast<size_t>(lane);
	// The tracking has to have seen everything that is still unfinished: full order for the first
	// seconds after the switch appeared.
	if (OverlapMeasureOn() && g_overlap_enabled && Common::CoarseNowNs() - g_overlap_enabled_at > 4'000'000'000ll) {
		buffers[l]++;
		if (CbNow().plain && OvNow().shared == nullptr) {
			dependency = std::min(newest, std::max(OvNow().dep, g_ov_label_floor[1u - l]));
			if (dependency < newest) less[l]++;
			if (dependency == 0u) none[l]++;
		}
		if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] overlap active 2s: graphics buffers with compute work pending %llu, of them %llu wait "
			             "for less than the newest compute buffer; compute buffers with graphics work pending %llu, of "
			             "them %llu wait for less\n",
			             static_cast<unsigned long long>(buffers[0]), static_cast<unsigned long long>(less[0]),
			             static_cast<unsigned long long>(buffers[1]), static_cast<unsigned long long>(less[1]));
			buffers = less = none = {};
			last = now;
		}
	}
	return dependency;
}

static const char* g_ov_last_category = "not measured";
const char* OverlapLastCategory() {
	return g_ov_last_category;
}

void OverlapSizing(uint64_t tick, uint64_t done) {
	g_ov_last_category = "not measured";
	if (!OverlapMeasureOn()) return;
	const int lane = OverlapLaneNow();
	if (lane < 0) return;
	const auto other = static_cast<size_t>(1 - lane);
	// Per lane of the buffer being submitted: what it would have to wait for on the other lane.
	struct Stats {
		uint64_t buffers = 0, undeclared = 0, shared = 0, nothing_pending = 0, independent = 0, partly = 0, newest = 0,
		         skipped = 0, pending_sum = 0;
		std::unordered_map<std::string, uint64_t> why_default, why_dep;
	};
	static std::array<Stats, 2>                stats;
	static std::array<std::deque<uint64_t>, 2> pending; // per lane: ticks of its buffers not known done
	static auto                                last = std::chrono::steady_clock::now();
	for (auto& ticks: pending)
		while (!ticks.empty() && ticks.front() <= done) ticks.pop_front();
	auto&      st            = stats[static_cast<size_t>(lane)];
	const auto newest_other  = g_ov_lanes[other].last_tick;
	const auto& other_pending = pending[other];
	st.buffers++;
	const bool undeclared = !CbNow().plain;
	if (undeclared) {
		st.undeclared++;
		st.why_default[fmt::format("recorder: {:02x} {}", CbNow().first_opcode, CbNow().first_op)]++;
		{
			// [diag] The first undeclared recorder's function, as a category (interned).
			static std::map<void*, std::string> names;
			auto [entry, inserted] = names.try_emplace(CbNow().first_caller);
			if (inserted) entry->second = "undeclared: " + DiagSymbolName(CbNow().first_caller).substr(0, 70);
			g_ov_last_category = entry->second.c_str();
		}
	} else if (OvNow().shared != nullptr) {
		st.shared++;
		st.why_default[std::string("shared: ") + OvNow().shared]++;
		g_ov_last_category = OvNow().shared;
	} else if (other_pending.empty()) {
		st.nothing_pending++;
		g_ov_last_category = "nothing pending at submit";
	} else {
		OverlapDepend(std::min(g_ov_label_floor[other], newest_other), "a label of the other queue written at once");
		g_ov_last_category = OvNow().dep <= done ? "independent" : OvNow().why;
		st.pending_sum += other_pending.size();
		if (OvNow().dep <= done) {
			st.independent++;
			st.skipped += other_pending.size();
		} else if (OvNow().dep < newest_other) {
			st.partly++;
			for (const auto t: other_pending)
				if (t > OvNow().dep) st.skipped++;
			st.why_dep[OvNow().why]++;
		} else {
			st.newest++;
			st.why_dep[OvNow().why]++;
		}
	}
	pending[static_cast<size_t>(lane)].push_back(tick);
	g_ov_lanes[static_cast<size_t>(lane)].last_tick = tick;
	if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
		const auto top = [](std::unordered_map<std::string, uint64_t>& map) {
			std::vector<std::pair<uint64_t, std::string>> list;
			for (const auto& [text, count]: map) list.emplace_back(count, text);
			std::ranges::sort(list, std::greater<>());
			std::string text;
			for (size_t i = 0; i < list.size() && i < 10u; ++i) text += fmt::format(" [{}x {}]", list[i].first, list[i].second);
			map.clear();
			return text;
		};
		const char* names[] = {"graphics", "compute"};
		for (size_t l = 0; l < 2u; ++l) {
			auto& x = stats[l];
			std::fprintf(stderr, "[diag] overlap 2s %s: %llu buffers: %llu undeclared recorder, %llu shared resource, %llu nothing "
			             "pending on the other queue; of the rest %llu INDEPENDENT, %llu depend on an older buffer only, %llu on "
			             "the newest (pending buffers of the other queue they need not wait for: %llu of %llu)\n",
			             names[l], static_cast<unsigned long long>(x.buffers), static_cast<unsigned long long>(x.undeclared),
			             static_cast<unsigned long long>(x.shared), static_cast<unsigned long long>(x.nothing_pending),
			             static_cast<unsigned long long>(x.independent), static_cast<unsigned long long>(x.partly),
			             static_cast<unsigned long long>(x.newest), static_cast<unsigned long long>(x.skipped),
			             static_cast<unsigned long long>(x.pending_sum));
			std::fprintf(stderr, "[diag] overlap %s: full order because:%s\n", names[l], top(x.why_default).c_str());
			std::fprintf(stderr, "[diag] overlap %s: dependencies because:%s\n", names[l], top(x.why_dep).c_str());
			x.buffers = x.undeclared = x.shared = x.nothing_pending = x.independent = x.partly = x.newest = x.skipped = x.pending_sum = 0;
		}
		std::fprintf(stderr, "[diag] overlap: labels written at once: %llu on the graphics queue, %llu on the compute queue\n",
		             static_cast<unsigned long long>(g_ov_immediate_labels[0]),
		             static_cast<unsigned long long>(g_ov_immediate_labels[1]));
		g_ov_immediate_labels = {};
		if (!g_diag_graphics_recorders.empty()) {
			std::vector<std::pair<uint64_t, void*>> who;
			for (const auto& [address, count]: g_diag_graphics_recorders) who.emplace_back(count, address);
			std::ranges::sort(who, std::greater<>());
			std::string text;
			for (size_t i = 0; i < who.size() && i < 40u; ++i)
				text += fmt::format(" [{}x {}]", who[i].first, DiagSymbolName(who[i].second).substr(0, 80));
			std::fprintf(stderr, "[diag] overlap: undeclared recorders in graphics buffers (%zu functions):%s\n", who.size(),
			             text.c_str());
			g_diag_graphics_recorders.clear();
		}
		last = now;
	}
}

void CommandBufferBegin(uint64_t tick) {
	if (DiagSeqOn()) DiagSeq("B a new command buffer (tick %llu)", static_cast<unsigned long long>(tick));
	OvNow()                = {};
	OvNow().tick           = tick;
	CbNow().plain          = true;
	CbNow().reasons        = 0;
	CbNow().packets        = {};
	CbNow().plain_scopes   = 0;
	CbNow().reads_anything = false;
	CbNow().dispatches     = 0;
	CbNow().accesses.clear();
	RecorderPlainWatch() = true;
}

CommandBufferPlainScope::CommandBufferPlainScope(): m_plain_watch(RecorderPlainWatch()) {
	RecorderScopeBegin();
	RecorderPlainWatch() = false;
	CbNow().plain_scopes++;
}
CommandBufferPlainScope::~CommandBufferPlainScope() {
	RecorderPlainWatch() = m_plain_watch && (CbNow().plain || ReasonsWanted());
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
		if (!CbNow().plain) {
			mixed++;
			g_diag_first_other[fmt::format("{:02x} {}", CbNow().first_opcode, CbNow().first_op)]++;
			if (ReasonsWanted()) g_diag_reason_sets[CbNow().reasons]++;
		} else if (CbNow().dispatches == 0u) {
			empty++;
		} else if (CbNow().reads_anything) {
			anything++;
		} else if (last_main_tick <= done) {
			nothing_pending++; // no unfinished graphics-queue buffer before it
		} else {
			// The newest unfinished graphics-queue buffer whose modifications it touches.
			uint64_t depends = g_cache_mods_overflow_tick > done ? g_cache_mods_overflow_tick : 0u;
			for (const auto& mod: g_cache_mods) {
				if (mod.compute || mod.tick <= depends) continue;
				mods_seen++;
				for (const auto& access: CbNow().accesses) {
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
	// ChainParallel, same-program runs: the program all dispatches since the last barrier are of (0: several),
	// and whether there was none yet; untracked: such a run recorded more ranges than the lists take.
	uint64_t run_program = 0;
	bool     run_fresh   = true, untracked = false;
	std::vector<std::pair<uint64_t, uint64_t>> written, read; // [begin, end)
	// [diag] per 2 s
	uint64_t dispatches = 0, started = 0, conflicts = 0, overflows = 0, guest_syncs = 0, closes = 0, same_run = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_batch_by[2]; // per recorder
ComputeBatch& BatchNow() { return g_batch_by[g_gpu_recorder]; }

bool Overlaps(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, uint64_t begin, uint64_t end) {
	for (const auto& [lo, hi]: ranges)
		if (begin < hi && lo < end) return true;
	return false;
}

void ComputeSyncBarrier(CommandRecorder vk_buffer) {
	const vk::MemoryBarrier barrier {
	    .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                     vk::AccessFlagBits::eIndirectCommandRead,
	    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                     vk::AccessFlagBits::eIndirectCommandRead};
	const auto stages = vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eDrawIndirect;
	vk_buffer.pipelineBarrier(stages, stages, vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

void ClearRanges() {
	BatchNow().written.clear();
	BatchNow().read.clear();
	BatchNow().reads_anything = false;
	BatchNow().has_writes     = false;
	BatchNow().run_program    = 0;
	BatchNow().run_fresh      = true;
	BatchNow().untracked      = false;
}
} // namespace

namespace {
std::FILE* g_seq_file  = nullptr;
int        g_seq_state = 0; // 0: not asked for yet, 1: tracing, 2: done
uint32_t   g_seq_left  = 0;
std::mutex g_seq_mutex;
} // namespace

bool DiagSeqOn() {
	if (g_seq_state == 1) return true;
	static int64_t checked = 0;
	static int     index   = 0;
	const auto     now     = Common::CoarseNowNs();
	if (now - checked < 1'000'000'000ll) return false;
	checked           = now;
	const bool wanted = std::filesystem::exists("C:/Dev/kyty_dispatch_seq_on");
	const std::lock_guard lock(g_seq_mutex);
	if (g_seq_state == 2 && !wanted) g_seq_state = 0; // (the switch removed and set again: another trace)
	if (g_seq_state != 0 || !wanted) return g_seq_state == 1;
	g_seq_file = std::fopen(fmt::format("C:/Dev/kyty_dispatch_seq{}.txt", index++).c_str(), "w");
	g_seq_left = 60000u;
	g_seq_state = g_seq_file != nullptr ? 1 : 2;
	return g_seq_state == 1;
}

void DiagSeq(const char* format, ...) {
	const std::lock_guard lock(g_seq_mutex);
	if (g_seq_state != 1) return;
	std::fprintf(g_seq_file, "q%d r%u ", DiagCurrentGuestQueue(), static_cast<unsigned>(g_gpu_recorder));
	va_list args;
	va_start(args, format);
	std::vfprintf(g_seq_file, format, args);
	va_end(args);
	std::fputc('\n', g_seq_file);
	if (--g_seq_left == 0u) {
		std::fclose(g_seq_file);
		g_seq_file  = nullptr;
		g_seq_state = 2;
		std::fprintf(stderr, "[diag] dispatch sequence written (C:/Dev/kyty_dispatch_seq<n>.txt)\n");
	}
}

uint32_t ChainParallel() {
	static const uint32_t mask = [] {
		const char* value = std::getenv("KYTY_CHAINPAR");
		return value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 15u;
	}();
	static std::atomic<int64_t>  checked {0};
	static std::atomic<uint32_t> on {0};
	if (const auto now = Common::CoarseNowNs(); now - checked.load(std::memory_order_relaxed) > 2'000'000'000ll) {
		checked.store(now, std::memory_order_relaxed);
		// (Only with the staged pipeline: that is the combination that was measured and soaked.)
		on.store(GpuPipelined() && !std::filesystem::exists("C:/Dev/kyty_chainpar_off") ? mask : 0u,
		         std::memory_order_relaxed);
	}
	return on.load(std::memory_order_relaxed);
}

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
	return BatchNow().pending;
}

void ComputeBatchClose(CommandRecorder vk_buffer) {
	RecorderBatchCloseDue() = false;
	if (!BatchNow().pending) return;
	BatchNow().pending = false;
	ClearRanges();
	BatchNow().closes++;
	if (DiagSeqOn()) {
		static std::unordered_map<void*, std::string> names; // (a symbol lookup per event is slow)
		auto [name, inserted] = names.try_emplace(g_diag_close_caller);
		if (inserted) name->second = g_diag_close_caller != nullptr ? DiagSymbolName(g_diag_close_caller).substr(0, 90) : "(not a handle)";
		DiagSeq("C batch closed by: opcode %02x %s, from %s", g_diag_cb_opcode, g_diag_cb_op != nullptr ? g_diag_cb_op : "",
		        name->second.c_str());
	}
	// The barrier every dispatch used to end with.
	ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eDrawIndirect);
}

void ComputeBatchSync(CommandRecorder vk_buffer) {
	if (!BatchNow().pending || (BatchNow().written.empty() && !BatchNow().has_writes)) return;
	ComputeSyncBarrier(vk_buffer);
	ClearRanges();
	BatchNow().guest_syncs++;
	if (DiagSeqOn()) DiagSeq("S barrier at the guest's sync");
}

void ComputeBatchDispatch(CommandRecorder vk_buffer, std::span<const ComputeAccess> accesses, bool reads_anything,
                          uint64_t program) {
	auto& b          = BatchNow();
	bool  has_writes = false, same_run = false;
	for (const auto& access: accesses) has_writes |= access.written;
	if (!b.pending) {
		// The first of a batch comes after whatever was recorded before, as every writer used to.
		if (has_writes) ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
		b.pending = true;
		b.started++;
		ClearRanges();
	} else if ((ChainParallel() & 4u) != 0u && program != 0u && !b.run_fresh && b.run_program == program) {
		// Another dispatch of the run's program: no barrier (see ChainParallel).
		same_run = true;
		b.same_run++;
	} else {
		bool conflict = b.untracked || (reads_anything && b.has_writes) || (has_writes && b.reads_anything);
		if (conflict && DiagSeqOn())
			DiagSeq("X conflict: %s", reads_anything && b.has_writes ? "it reads anywhere, the batch wrote" : "it writes, the batch reads anywhere");
		for (size_t i = 0; i < accesses.size() && !conflict; ++i) {
			const auto begin = accesses[i].address;
			const auto end   = begin + accesses[i].size;
			conflict = Overlaps(b.written, begin, end) || (accesses[i].written && Overlaps(b.read, begin, end));
			if (conflict && DiagSeqOn())
				DiagSeq("X conflict: its %s of 0x%llx+0x%llx overlaps what the batch %s", accesses[i].written ? "write" : "read",
				        static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end - begin),
				        Overlaps(b.written, begin, end) ? "wrote" : "read");
		}
		const bool overflow = b.written.size() + b.read.size() + accesses.size() > ComputeBatch::MaxRanges;
		if (conflict || overflow) {
			ComputeSyncBarrier(vk_buffer);
			ClearRanges();
			(conflict ? b.conflicts : b.overflows)++;
		}
	}
	if (same_run && b.written.size() + b.read.size() + accesses.size() > ComputeBatch::MaxRanges) {
		b.untracked = true; // (the next dispatch of another program gets its barrier)
	} else {
		for (const auto& access: accesses)
			(access.written ? b.written : b.read).emplace_back(access.address, access.address + access.size);
	}
	b.run_program = b.run_fresh || b.run_program == program ? program : 0u;
	b.run_fresh   = false;
	b.has_writes |= has_writes;
	b.reads_anything |= reads_anything;
	b.dispatches++;
	// Second host queue bookkeeping: what this command buffer's dispatches touch.
	CbNow().dispatches++;
	CbNow().reads_anything |= reads_anything;
	if (CbNow().accesses.size() + accesses.size() <= 8192u) {
		CbNow().accesses.insert(CbNow().accesses.end(), accesses.begin(), accesses.end());
	} else {
		CbNow().plain = false;
	}
	if (const auto now = std::chrono::steady_clock::now(); now - b.last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] compute batches 2s: %llu dispatches in %llu batches; barriers inside: %llu for a range "
		             "conflict, %llu for too many ranges, %llu at guest syncs; %llu closed by other work; %llu joined a run of "
		             "their own program without a check\n",
		             static_cast<unsigned long long>(b.dispatches), static_cast<unsigned long long>(b.started),
		             static_cast<unsigned long long>(b.conflicts), static_cast<unsigned long long>(b.overflows),
		             static_cast<unsigned long long>(b.guest_syncs), static_cast<unsigned long long>(b.closes),
		             static_cast<unsigned long long>(b.same_run));
		b.dispatches = b.started = b.conflicts = b.overflows = b.guest_syncs = b.closes = b.same_run = 0;
		b.last = now;
	}
}

ComputeBatchScope::ComputeBatchScope(): m_plain_watch(RecorderPlainWatch()) {
	RecorderScopeBegin();
	BatchNow().in_scope          = true;
	RecorderBatchCloseDue() = false;
	RecorderPlainWatch()          = false;
}
ComputeBatchScope::~ComputeBatchScope() {
	BatchNow().in_scope          = false;
	RecorderBatchCloseDue() = BatchNow().pending;
	RecorderPlainWatch()          = m_plain_watch && (CbNow().plain || ReasonsWanted());
}

void ShaderWriteBarrier(CommandRecorder vk_buffer, vk::PipelineStageFlags source_stages) {
	const auto barrier = MakeShaderWriteDependency();
	// A compute-only queue knows no graphics stages.
	vk_buffer.pipelineBarrier(source_stages,
	                          g_open_buffer_async ? vk::PipelineStageFlags {vk::PipelineStageFlagBits::eAllCommands}
	                                              : vk::PipelineStageFlagBits::eComputeShader |
	                                                    vk::PipelineStageFlagBits::eAllGraphics |
	                                                    vk::PipelineStageFlagBits::eTransfer,
	                          vk::DependencyFlags {}, 1, &barrier, 0, nullptr, 0, nullptr);
}

} // namespace Libs::Graphics
