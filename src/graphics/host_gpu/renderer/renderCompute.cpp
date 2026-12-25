#include "common/assert.h"
#include "common/diagSwitch.h"
#include <map>
#include <algorithm>
#include <bit>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shader.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <cstdio>
#include <string>
#include <fmt/format.h>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <optional>
#include <limits>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "gpu_blit_shaders/gpu_dispatch_threads_spv.h"
#include "gpu_blit_shaders/gpu_fingerprint_or_spv.h"

namespace Libs::Graphics {

// Thread-dimension indirect dispatches convert their arguments on the GPU (no CPU readback).
// KYTY_GPU_THREAD_DIMS=0, or the file C:/Dev/kyty_gputhreaddims_off at run time ([diag] A/B),
// restores the CPU path (CommandProcessor::DispatchIndirect).
bool GpuThreadDimsEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_GPU_THREAD_DIMS");
		return value == nullptr || value[0] != '0';
	}();
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_gputhreaddims_off");
	}
	return enabled && !off;
}
static bool FillSourcesDisjoint(std::span<const ShaderRecompiler::IR::DescriptorValue> sources,
                                 GuestRange destination, uint32_t output_buffer = UINT32_MAX) {
	for (uint32_t i = 0; i < sources.size(); ++i) {
		if (i == output_buffer) continue;
		const auto source = DecodeNativeDescriptor<ShaderBufferResource>(sources[i]);
		const auto bytes  = source.GetSize();
		if (source.Base48() < destination.End() && destination.address < source.Base48() + bytes)
			return false;
	}
	return true;
}

bool RenderExecutor::TryConsumeComputeMetaClear(const ShaderComputeInputInfo& input,
                                                const CommandBuffer&          buffer) {
	const auto& program   = input.stage.module->info;
	const auto& resources = *input.stage.resources;
	if (resources.buffers.size() != program.info.buffers.size()) {
		EXIT("compute runtime buffer count does not match shader metadata\n");
	}
	// A whole-surface clear needs no XOR-swizzled tile addresses, and image and address writes
	// reach memory other than metadata.
	if (program.info.has_bitwise_xor || program.has_address_writes ||
	    std::ranges::any_of(program.info.images, [](const auto& image) { return image.written; })) {
		return false;
	}
	auto& cache = buffer.GetContext().GetTextureCache();
	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		const auto& resource   = program.info.buffers[i];
		const auto  descriptor = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
		const bool  meta       = cache.IsMeta(descriptor.Base48());
		// Only write-only metadata becomes a clear: metadata that is also read is not proven to be
		// fully overwritten, and writes to other memory must still happen.
		if (resource.written != meta || (meta && resource.read)) {
			return false;
		}
	}

	for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
		const auto& resource = program.info.buffers[i];
		if (resource.written) {
			const auto descriptor =
			    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
			if (cache.ClearMeta(descriptor.Base48())) {
				return true;
			}
		}
	}
	return false;
}

bool ResolveComputeBufferFill(const ShaderComputeInputInfo& input, uint32_t group_x,
                              uint32_t group_y, uint32_t group_z, uint32_t mode,
                              ShaderBufferResource& resolved_descriptor, uint32_t& resolved_clear,
                              uint64_t& resolved_size) {
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	if (fill.kind != ShaderRecompiler::IR::UniformFillKind::Buffer) {
		return false;
	}
	const auto element_size = fill.words * sizeof(uint32_t);
	const auto descriptor =
	    DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[fill.resource]);
	constexpr std::array formats {
	    Prospero::BufferFormat::k32UInt, Prospero::BufferFormat::k32_32UInt,
	    Prospero::BufferFormat::k32_32_32UInt, Prospero::BufferFormat::k32_32_32_32UInt};
	// Offset-or-swizzle bounds do not describe the element range proved by the shader.
	if (descriptor.Stride() != element_size || descriptor.Format() != formats[fill.words - 1] ||
	    descriptor.SwizzleEnabled() || descriptor.IndexStride() != 0 || descriptor.AddTid() ||
	    descriptor.OutOfBounds() == 3 || descriptor.Base48() == 0) {
		return false;
	}
	if (input.threads_num[0] == 0 || input.threads_num[0] != fill.group_stride[0] ||
	    input.threads_num[1] != 1 || input.threads_num[2] != 1 || group_x == 0 || group_y != 1 ||
	    group_z != 1 || mode != (input.dispatch_thread_dimensions ? 0x61u : 0x41u)) {
		return false;
	}
	const uint64_t invocations = input.dispatch_thread_dimensions
	                                 ? group_x
	                                 : static_cast<uint64_t>(group_x) * input.threads_num[0];
	const auto     size        = descriptor.GetSize();
	const auto elements = descriptor.NumRecords();
	const bool covered = fill.bounded_elements != 0
	                         ? fill.bounded_elements == elements && invocations >= elements
	                         : invocations == elements;
	if (!covered || invocations > uint64_t {UINT32_MAX} + 1 || size == 0 || size > UINT32_MAX ||
	    (input.dispatch_thread_dimensions &&
	     (group_x % input.threads_num[0] != 0 || input.dispatch_threads_num[0] != group_x ||
	      input.dispatch_threads_num[1] != 1 || input.dispatch_threads_num[2] != 1))) {
		return false;
	}
	if (!FillSourcesDisjoint(resources.buffers, {descriptor.Base48(), size}, fill.resource))
		return false;
	resolved_descriptor = descriptor;
	resolved_clear      = fill.value;
	resolved_size       = size;
	return true;
}

bool RenderExecutor::TryConsumeComputeFill(const ShaderComputeInputInfo& input,
                                          CommandBuffer& command, uint32_t group_x,
                                          uint32_t group_y, uint32_t group_z, uint32_t mode) {
	const auto& program   = input.stage.module->info;
	const auto& resources = *input.stage.resources;
	const auto& fill      = resources.uniform_fill;
	auto&       cache     = command.GetContext().GetTextureCache();
	if (fill.kind == ShaderRecompiler::IR::UniformFillKind::Image) {
		if (mode != 0x41u || input.dispatch_thread_dimensions || fill.value > 255 ||
		    input.threads_num[2] != 1)
			return false;
		const auto  descriptor = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[0]);
		const auto& resource   = program.info.images[0];
		if (descriptor.IsNull() || descriptor.Format() != Prospero::BufferFormat::k8UInt ||
		    descriptor.Type() != Prospero::ImageType::kColor2DArray || descriptor.MetaCompress() ||
		    descriptor.WriteCompress() || descriptor.BaseLevel() > descriptor.LastLevel() ||
		    descriptor.BaseLevel() > descriptor.MaxMip() ||
		    descriptor.BaseArray5() > descriptor.Depth() || descriptor.DstSelX() != 4)
			return false;
		const std::array extents {
		    std::max(1u, (descriptor.Width5() + 1u) >> descriptor.BaseLevel()),
		    std::max(1u, (descriptor.Height5() + 1u) >> descriptor.BaseLevel()),
		    descriptor.Depth() - descriptor.BaseArray5() + 1u};
		const std::array groups {group_x, group_y, group_z};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const uint64_t threads = input.threads_num[axis];
			// Guest image writes outside the descriptor dimensions are discarded. Only the
			// final workgroup may extend beyond the selected image view.
			if (threads == 0 || threads != fill.group_stride[axis] ||
			    groups[axis] != (extents[axis] + threads - 1) / threads ||
			    groups[axis] * threads > UINT32_MAX) return false;
		}
		const auto  binding     = ResolveTexture(resource, resources.images[0]);
		const auto& destination = binding.desc.info.data;
		if (!FillSourcesDisjoint(resources.buffers, destination)) return false;
		std::scoped_lock lock {cache.m_lock};
		const auto&      image = cache.GetImage(binding.image_id);
		const auto&      view  = binding.desc.view_info;
		if (image.backing.format != vk::Format::eD32SfloatS8Uint || image.info.samples != 1 ||
		    image.info.stencil != destination || view.base_level >= image.backing.mip_levels ||
		    view.base_layer >= image.backing.layers || view.layer_count != extents[2] ||
		    view.layer_count > image.backing.layers - view.base_layer ||
		    std::max(1u, image.info.extent.width >> view.base_level) != extents[0] ||
		    std::max(1u, image.info.extent.height >> view.base_level) != extents[1]) return false;
		const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eStencil, view.base_level,
		                                       1, view.base_layer, view.layer_count};
		vk::ClearValue clear {};
		clear.depthStencil = vk::ClearDepthStencilValue {0.0f, fill.value};
		cache.ClearImage(command, binding.image_id, image.backing.format, range, clear);
		return true;
	}
	ShaderBufferResource descriptor;
	uint32_t             packed_clear = 0;
	uint64_t             size         = 0;
	if (!ResolveComputeBufferFill(input, group_x, group_y, group_z, mode, descriptor, packed_clear,
	                              size)) {
		return false;
	}
	const bool image_clear =
	    cache.ClearImageFromBuffer(command, descriptor.Base48(), size, packed_clear);
	if (!image_clear) {
		// CPU fills invalidate overlapping cached images. Preserve the native dispatch for
		// partial or ambiguous image backings, including pooled metadata aliases.
		if ((descriptor.Base48() & 3u) != 0 ||
		    !m_context.IsMapped(descriptor.Base48(), size) ||
		    cache.IsRegionRegistered(descriptor.Base48(), size)) {
			return false;
		}
		// Metadata need not have an image backing yet. Keep proven fills in guest memory
		// when CPU-owned, so color-clear discovery can read them without a GPU download.
		m_context.GetBufferCache().FillBuffer(descriptor.Base48(), size, packed_clear, false);
	}
	static std::atomic<uint32_t> logged_clears {0};
	if (logged_clears.fetch_add(1, std::memory_order_relaxed) < 32) {
		LOGF("GraphicsRenderDispatchDirect: compute %s shader=0x%016" PRIx64
		     " addr=0x%016" PRIx64 " size=0x%016" PRIx64 " value=0x%08" PRIx32 "\n",
		     image_clear ? "image clear" : "buffer fill", input.stage.module->info.shader_hash,
		     descriptor.Base48(), size, packed_clear);
	}
	return true;
}

// Global loads read pages without a buffer as zero. Cache the 32 KiB after each base the shader
// takes from user data or scalar loads before the dispatch reads it.
// [diag] Recent dispatches of shaders that write through device addresses, with their address bases.
struct DiagAddressWriter {
	uint64_t hash = 0, tick = 0;
	std::array<uint64_t, 4> bases {};
	uint32_t count = 0;
};
static std::array<DiagAddressWriter, 256> g_diag_address_writers {};
static uint32_t                           g_diag_address_writer_next = 0;

void DiagAddressWritersNear(uint64_t address) {
	uint32_t printed = 0;
	for (uint32_t i = 0; i < g_diag_address_writers.size() && printed < 8u; ++i) {
		const auto& w = g_diag_address_writers[(g_diag_address_writer_next - 1u - i) % g_diag_address_writers.size()];
		if (w.hash == 0) break;
		for (uint32_t b = 0; b < w.count && b < w.bases.size(); ++b) {
			const auto base = w.bases[b];
			if (base <= address + (uint64_t {16} << 20u) && address <= base + (uint64_t {64} << 20u)) {
				std::fprintf(stderr, "[diag]   address writer 0x%016llx tick %llu base 0x%llx (%+lld bytes to the read)\n",
				             (unsigned long long)w.hash, (unsigned long long)w.tick, (unsigned long long)base,
				             (long long)(address - base));
				printed++;
				break;
			}
		}
	}
	if (printed == 0) std::fprintf(stderr, "[diag]   no recent address writer near 0x%llx\n", (unsigned long long)address);
}

static void CacheDmaBases(RenderContext& context, const ShaderStageRuntime& stage) {
	if (stage.module->info.has_address_writes) {
		auto& w = g_diag_address_writers[g_diag_address_writer_next++ % g_diag_address_writers.size()];
		w       = {};
		w.hash  = stage.module->info.shader_hash;
		w.tick  = context.GetCommandScheduler().CurrentTick();
		const auto& info = stage.module->info.info;
		const auto& flat = stage.resources->flattened_srt;
		const auto& user = stage.resources->user_data;
		for (const auto [low, high]: info.address_bases)
			if (w.count < w.bases.size()) w.bases[w.count++] = flat[low] | uint64_t {flat[high]} << 32u;
		for (const auto [low, high]: info.user_address_bases)
			if (w.count < w.bases.size()) w.bases[w.count++] = user[low] | uint64_t {user[high]} << 32u;
	}
	const auto back = [&context](uint32_t low, uint32_t high) {
		const auto base = low | uint64_t {high} << 32u;
		for (uint64_t index = 0; index <= 2; ++index) {
			const auto page = base + index * BufferCache::CACHING_PAGESIZE;
			if (context.IsMapped(page, 1)) (void)context.GetBufferCache().FindBuffer(page, 1);
		}
	};
	const auto& info = stage.module->info.info;
	const auto& flat = stage.resources->flattened_srt;
	const auto& user = stage.resources->user_data;
	for (const auto [low, high]: info.address_bases) back(flat[low], flat[high]);
	for (const auto [low, high]: info.user_address_bases) back(user[low], user[high]);
	// Flat DWORDs the shader reads by address (ShaderInfo::flat_by_address): their buffers exist before the page
	// table is prepared.
	if (stage.module->info.bindings.flat_fill_dword != ShaderRecompiler::IR::PushData::NoStart) {
		for (const auto& [index, address]: stage.resources->gpu_fills)
			if (context.IsMapped(address, sizeof(uint32_t))) (void)context.GetBufferCache().FindBuffer(address, sizeof(uint32_t));
	}
}

// Recognized traversals trace the mirror of the TLAS whose header address the shader loads from
// scalar data.
static void PrepareRayQuery(RenderContext& context, const ShaderStageRuntime& stage,
                            PreparedBindings& bindings) {
	const auto& program = stage.module->info;
	const auto  dword   = program.bindings.ray_query_dword;
	if (dword == ShaderRecompiler::IR::PushData::NoStart) return;
	const auto& flat       = stage.resources->flattened_srt;
	const auto [low, high] = program.info.ray_query_tlas;
	const auto address = context.GetRayTracing()->Prepare(flat[low] | uint64_t {flat[high]} << 32u);
	bindings.shader_data[dword]     = static_cast<uint32_t>(address);
	bindings.shader_data[dword + 1] = static_cast<uint32_t>(address >> 32u);
}

static void BindSharedMemory(RenderContext& context, ShaderComputeInputInfo& input,
                             PreparedBindings& bindings, uint64_t indirect_args = 0) {
	if (input.stage.module->info.bindings.descriptor_counts[
	        static_cast<size_t>(ShaderRecompiler::IR::DescriptorBindingKind::SharedMemory)] == 0) {
		return;
	}
	auto& cache = context.GetBufferCache();
	if (indirect_args != 0) {
		{
			const BufferCache::DiagReadSite site("emu-indirect-args");
			cache.ReadMemory(indirect_args, sizeof(vk::DispatchIndirectCommand));
		}
		std::memcpy(input.workgroup_counts, reinterpret_cast<const void*>(indirect_args),
		            sizeof(input.workgroup_counts));
		if (input.dispatch_thread_dimensions) {
			for (uint32_t axis = 0; axis < 3u; ++axis) {
				const auto size = std::max(input.threads_num[axis], 1u);
				input.workgroup_counts[axis] = input.workgroup_counts[axis] / size +
				                               (input.workgroup_counts[axis] % size != 0u);
			}
		}
	}
	// LDS has no contents to preserve between dispatches. The existing shader hazard
	// barriers also order other users of this GPU-only utility buffer.
	auto& storage = cache.GetUtilityBuffer(MemoryUsage::DeviceLocal);
	const auto limit = std::min<uint64_t>(storage.Size(),
	    context.GetGraphics().GetPhysicalDeviceProperties().limits.maxStorageBufferRange);
	uint64_t size = sizeof(uint32_t);
	if (std::ranges::find(input.workgroup_counts, 0u) == std::end(input.workgroup_counts)) {
		size = uint64_t {input.lds_size_dwords} * sizeof(uint32_t);
		EXIT_IF(size == 0 || size > limit);
		for (const auto count: input.workgroup_counts) {
			EXIT_IF(size > limit / count);
			size *= count;
		}
	}
	bindings.shared_memory = {storage.Handle(), 0, size};
}

static bool HasStorageWrites(const ShaderComputeInputInfo& input_info,
                             const PreparedBindings&       bindings) {
	const auto& images = input_info.stage.module->info.info.images;
	return bindings.shared_memory.buffer != nullptr || HasShaderBufferWrites(input_info.stage) ||
	       std::ranges::any_of(images, [](const auto& image) {
		       return image.written &&
			          image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Storage;
	       });
}

namespace {
// Whether a compute dispatch can join the batch (see ComputeBatchDispatch), and what it touches:
// the ranges of its buffer descriptors, written or read. Only plain programs whose every access
// is one of those (or a device-address read, which counts as reading anything).
bool ComputeBatchAccesses(const ShaderComputeInputInfo& input_info, const PreparedBindings& bindings, uint32_t split_pass,
                          std::vector<ComputeAccess>& accesses, bool& reads_anything) {
	if (!ComputeBatchEnabled()) return false;
	const auto& module  = *input_info.stage.module;
	const auto& program = module.info;
	if (program.split_fingerprint != 0u || split_pass != 0u) return false;
	// (A linked program's accesses are its own like a plain one's: ChainParallel, part 8.)
	if (!module.function_code.empty() && (ChainParallel() & 8u) == 0u) return false;
	if (!program.info.images.empty() || program.info.uses_image_heap || program.info.uses_gds ||
	    program.has_address_writes || input_info.lds_storage || bindings.shared_memory.buffer != nullptr ||
	    program.bindings.ray_query_dword != ShaderRecompiler::IR::PushData::NoStart) {
		return false;
	}
	const auto& resources = *input_info.stage.resources;
	if (resources.buffers.size() != program.info.buffers.size()) return false;
	accesses.clear();
	for (size_t i = 0; i < resources.buffers.size(); ++i) {
		ShaderBufferResource descriptor;
		std::memcpy(descriptor.fields, resources.buffers[i].dwords.data(), sizeof(descriptor.fields));
		if (descriptor.Base48() == 0u || descriptor.GetSize() == 0u) continue;
		accesses.push_back({descriptor.Base48(), descriptor.GetSize(), program.info.buffers[i].written});
	}
	reads_anything = program.info.uses_dma;
	return true;
}

// [diag] One line of the dispatch sequence (DiagSeq): the program, how it is issued, what keeps it out of a batch,
// its buffers as the walk decoded them (W written, a by address) and the bounds bound for its windows.
void DiagSeqDispatch(const char* how, const ShaderComputeInputInfo& input_info, const PreparedBindings& bindings,
                     uint32_t split_pass, uint64_t args_addr) {
	const auto& module  = *input_info.stage.module;
	const auto& program = module.info;
	std::string text;
	if (!module.function_code.empty()) text += " linked";
	if (program.split_fingerprint != 0u || split_pass != 0u) text += " split";
	if (!program.info.images.empty()) text += " images";
	if (program.info.uses_image_heap) text += " heap";
	if (program.info.uses_gds) text += " gds";
	if (program.has_address_writes) text += " address-writes";
	if (input_info.lds_storage || bindings.shared_memory.buffer != nullptr) text += " shared-memory";
	if (program.info.uses_dma) text += " dma";
	if (args_addr != 0u) text += fmt::format(" args:{:x}", args_addr);
	const auto& resources = *input_info.stage.resources;
	for (size_t i = 0; i < resources.buffers.size() && i < program.info.buffers.size(); ++i) {
		ShaderBufferResource descriptor;
		std::memcpy(descriptor.fields, resources.buffers[i].dwords.data(), sizeof(descriptor.fields));
		const auto& buffer = program.info.buffers[i];
		text += fmt::format(" {}{}:{:x}+{:x}", buffer.written ? 'W' : 'R', buffer.by_address ? "a" : "", descriptor.Base48(),
		                    descriptor.GetSize());
	}
	for (const auto& bound: resources.window_bounds) text += fmt::format(" bound:{:x}+{:x}", bound.begin, bound.size);
	if (!resources.gpu_fills.empty()) text += fmt::format(" fills:{}", resources.gpu_fills.size());
	DiagSeq("D %016llx %s%s", static_cast<unsigned long long>(program.shader_hash), how, text.c_str());
}
} // namespace

void RenderExecutor::DispatchDirect(CommandBuffer& buffer, uint32_t thread_group_x,
                                    uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode,
                                    bool async_compute) {
	m_context.GetCommandScheduler().PopPendingOperations();
	// The pipeline cache's split state belongs to this dispatch until all passes are issued.
	const ContextLock lock(m_context);
	m_dispatch_cs = buffer.GetShaders().GetCs().cs_regs.data_addr;
	RunSplitPasses([&] {
		DispatchDirectPass(buffer, thread_group_x, thread_group_y, thread_group_z, mode, async_compute);
	});
}

void RenderExecutor::DispatchIndirect(CommandBuffer& buffer, uint64_t args_addr, uint32_t mode,
                                      bool async_compute) {
	m_context.GetCommandScheduler().PopPendingOperations();
	const ContextLock lock(m_context);
	m_dispatch_cs = buffer.GetShaders().GetCs().cs_regs.data_addr;
	RunSplitPasses([&] { DispatchIndirectPass(buffer, args_addr, mode, async_compute); });
}

namespace {
// [diag] GPU time of compute dispatches by kind (0 = linked material pass, 1 = other compute), from
// timestamp queries around each dispatch; reported every 2 s as GPU milliseconds per second.
// Thread-count indirect dispatches whose counts guest memory holds are dispatched directly (see
// DispatchIndirectPass). Off with the file C:/Dev/kyty_threaddims_cpu_off.
bool ThreadDimsOnCpuEnabled() {
	static int64_t checked = 0;
	static bool    on      = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = !std::filesystem::exists("C:/Dev/kyty_threaddims_cpu_off");
	}
	return on;
}
struct DiagThreadDims {
	uint64_t cpu = 0, gpu = 0, gpu_known = 0, by_fill = 0, ahead = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_diag_thread_dims;

struct DiagGpuTimer {
	vk::Device                              device;
	vk::QueryPool                           pool;
	double                                  period_ns = 1.0;
	static constexpr uint32_t               Pairs     = 16384;
	uint32_t                                next      = 0;
	std::array<int8_t, Pairs>               kinds {};
	std::array<double, 6>                   ms {}; // material passes, other compute, draws, split pass 0, split passes 1..N, recorders
	std::array<const char*, Pairs>          names {}; // recorder of each pair (kind 5)
	std::map<const char*, std::pair<double, uint64_t>> by_recorder;
	std::array<uint64_t, Pairs>             hashes {}; // program of each pair (other compute)
	std::unordered_map<uint64_t, std::pair<double, uint64_t>> by_program; // other compute: ms, count
	std::unordered_map<uint64_t, std::pair<double, uint64_t>> by_draw;    // draws by pixel shader: ms, count
	// Draws without host query reset: pairs reset in the command buffer before the render pass.
	uint32_t                                armed_next = 0, armed_end = 0;
	std::array<uint64_t, 6>                 count {};
	// Material passes by GPU time: < 0.02, 0.05, 0.1, 0.2, 0.5, 1 ms, and longer.
	static constexpr std::array<double, 6>  Edges {0.02, 0.05, 0.1, 0.2, 0.5, 1.0};
	std::array<uint64_t, 7>                 bucket_count {};
	std::array<double, 7>                   bucket_ms {};
	// The same for the passes 1..N of split dispatches (kind 4): passes whose function no workgroup asked for
	// return at once in every workgroup, and still cost their launch.
	std::array<uint64_t, 7>                 split_count {};
	std::array<double, 7>                   split_ms {};
	std::chrono::steady_clock::time_point   last = std::chrono::steady_clock::now();
};
DiagGpuTimer* g_gpu_timer = nullptr;
// [diag] Split dispatch number and pass of the dispatch being recorded; every 200th split dispatch
// logs the GPU time of each of its passes.
uint32_t g_diag_split_id   = 0;
uint32_t g_diag_multi_pass = 0; // multi-pass split dispatches so far
uint32_t g_diag_split_pass = 0;
std::array<std::pair<uint32_t, uint32_t>, DiagGpuTimer::Pairs> g_diag_pair_pass {};

// Reads the pair's result if it has one; false while the GPU has not written it yet (the pair is still
// in use and must not be reset).
bool DiagCollect(DiagGpuTimer& t, uint32_t pair) {
	if (t.kinds[pair] < 0) return true;
	std::array<uint64_t, 4> data {}; // begin, availability, end, availability
	const auto result = t.device.getQueryPoolResults(t.pool, pair * 2u, 2u, sizeof(data), data.data(),
	                                                 2u * sizeof(uint64_t),
	                                                 vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
	if ((result == vk::Result::eSuccess || result == vk::Result::eNotReady) && data[1] != 0u && data[3] != 0u &&
	    data[2] >= data[0]) {
		const double ms = static_cast<double>(data[2] - data[0]) * t.period_ns / 1e6;
		t.ms[t.kinds[pair]] += ms;
		t.count[t.kinds[pair]]++;
		if (t.kinds[pair] == 1) {
			auto& entry = t.by_program[t.hashes[pair]];
			entry.first += ms;
			entry.second++;
		}
		if (t.kinds[pair] == 2) {
			auto& entry = t.by_draw[t.hashes[pair]];
			entry.first += ms;
			entry.second++;
		}
		if (t.kinds[pair] == 5) {
			auto& entry = t.by_recorder[t.names[pair]];
			entry.first += ms;
			entry.second++;
		}
		if (t.kinds[pair] == 0 && g_diag_pair_pass[pair].first % 50u == 0u && g_diag_pair_pass[pair].first != 0u) {
			std::fprintf(stderr, "[diag] split %u pass %u: %.3f ms\n", g_diag_pair_pass[pair].first,
			             g_diag_pair_pass[pair].second, ms);
		}
		if (t.kinds[pair] == 0) {
			size_t b = 0;
			while (b < DiagGpuTimer::Edges.size() && ms >= DiagGpuTimer::Edges[b]) ++b;
			t.bucket_count[b]++;
			t.bucket_ms[b] += ms;
		}
		if (t.kinds[pair] == 4) {
			size_t b = 0;
			while (b < DiagGpuTimer::Edges.size() && ms >= DiagGpuTimer::Edges[b]) ++b;
			t.split_count[b]++;
			t.split_ms[b] += ms;
		}
	} else if (data[1] == 0u || data[3] == 0u) {
		return false;
	}
	t.kinds[pair] = -1;
	return true;
}

// [diag] Timer kind of a compute dispatch: 3 = pass 0 of a split dispatch, 4 = its passes 1..N,
// 0 = other linked (material) programs, 1 = other compute.
int DiagTimerKind(const ShaderComputeInputInfo& input_info, uint32_t split_pass) {
	const auto& module = *input_info.stage.module;
	if (module.info.split_fingerprint == 1u) return 3;
	if (split_pass != 0u) return 4;
	return module.function_code.empty() ? 1 : 0;
}

int DiagGpuTimerBegin(RenderContext& context, CommandRecorder buffer, int kind, uint64_t hash = 0) {
	if (!Common::DiagGpuTimersOn()) return -1;
	// Draws record inside render passes, where a command-buffer reset is not allowed: their queries are
	// reset from the host, or without that feature in the buffer before the pass (DiagGpuDrawTimerArm).
	const bool host_reset = context.GetGraphics().host_query_reset_enabled;
	if (kind == 2 && !host_reset) {
		if (g_gpu_timer == nullptr || g_gpu_timer->armed_next >= g_gpu_timer->armed_end) return -1;
		auto&      t    = *g_gpu_timer;
		const auto pair = t.armed_next++;
		buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, t.pool, pair * 2u);
		t.kinds[pair]  = 2;
		t.hashes[pair] = hash;
		return static_cast<int>(pair);
	}
	if (g_gpu_timer == nullptr) {
		auto* t   = new DiagGpuTimer;
		auto& g   = context.GetGraphics();
		t->device = g.device;
		t->period_ns = g.GetPhysicalDeviceProperties().limits.timestampPeriod;
		vk::QueryPoolCreateInfo info {};
		info.queryType  = vk::QueryType::eTimestamp;
		info.queryCount = DiagGpuTimer::Pairs * 2u;
		if (t->device.createQueryPool(&info, nullptr, &t->pool) != vk::Result::eSuccess) return -1;
		if (host_reset) t->device.resetQueryPool(t->pool, 0, info.queryCount);
		t->kinds.fill(-1);
		g_gpu_timer = t;
	}
	auto&      t    = *g_gpu_timer;
	const auto pair = t.next++ % DiagGpuTimer::Pairs;
	const bool used = t.kinds[pair] >= 0;
	if (!DiagCollect(t, pair)) return -1; // still in flight: this dispatch or draw is not timed
	if (host_reset) {
		if (used) t.device.resetQueryPool(t.pool, pair * 2u, 2u);
	} else {
		buffer.resetQueryPool(t.pool, pair * 2u, 2u);
	}
	buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, t.pool, pair * 2u);
	t.kinds[pair] = static_cast<int8_t>(kind);
	t.hashes[pair] = hash;
	g_diag_pair_pass[pair] = {g_diag_split_id, g_diag_split_pass};
	const auto now = std::chrono::steady_clock::now();
	if (now - t.last > std::chrono::seconds(2)) {
		const double seconds = std::chrono::duration<double>(now - t.last).count();
		std::fprintf(stderr, "[diag] gpu compute time: material passes %.0f ms/s (%llu), other compute %.0f ms/s (%llu), "
		                     "draws %.0f ms/s (%llu); split pass 0 %.0f ms/s (%llu), split passes 1..N %.0f ms/s (%llu)\n",
		             t.ms[0] / seconds, static_cast<unsigned long long>(t.count[0]), t.ms[1] / seconds,
		             static_cast<unsigned long long>(t.count[1]), t.ms[2] / seconds,
		             static_cast<unsigned long long>(t.count[2]), t.ms[3] / seconds,
		             static_cast<unsigned long long>(t.count[3]), t.ms[4] / seconds,
		             static_cast<unsigned long long>(t.count[4]));
		std::string buckets;
		const char* names[] = {"<0.02", "<0.05", "<0.1", "<0.2", "<0.5", "<1", ">=1"};
		for (size_t b = 0; b < t.bucket_count.size(); ++b)
			buckets += fmt::format(" {}ms:{}/{:.0f}ms", names[b], t.bucket_count[b], t.bucket_ms[b]);
		std::fprintf(stderr, "[diag] material pass times (count/total over %.1f s):%s\n", seconds, buckets.c_str());
		std::string split_buckets;
		for (size_t b = 0; b < t.split_count.size(); ++b)
			split_buckets += fmt::format(" {}ms:{}/{:.0f}ms", names[b], t.split_count[b], t.split_ms[b]);
		std::fprintf(stderr, "[diag] split pass 1..N times (count/total over %.1f s):%s\n", seconds, split_buckets.c_str());
		t.split_count = {};
		t.split_ms    = {};
		std::vector<std::pair<double, uint64_t>> top;
		for (const auto& [hash, entry]: t.by_program) top.emplace_back(entry.first, hash);
		std::sort(top.begin(), top.end(), std::greater<>());
		std::string programs;
		for (size_t i = 0; i < top.size() && i < 12u; ++i)
			programs += fmt::format(" 0x{:016x}:{:.0f}ms/{}x", top[i].second, top[i].first / seconds,
			                        t.by_program[top[i].second].second);
		std::fprintf(stderr, "[diag] other compute by program (ms/s, dispatches over %.1f s):%s\n", seconds, programs.c_str());
		if (!t.by_recorder.empty()) {
			std::vector<std::pair<double, const char*>> recorders;
			double                                      total = 0.0;
			for (const auto& [name, entry]: t.by_recorder) {
				recorders.emplace_back(entry.first, name);
				total += entry.first;
			}
			std::sort(recorders.begin(), recorders.end(), std::greater<>());
			std::string list;
			for (const auto& [ms, name]: recorders)
				list += fmt::format(" [{}: {:.1f} ms/s in {}]", name, ms / seconds, t.by_recorder[name].second);
			std::fprintf(stderr, "[diag] gpu time by recorder (over %.1f s): %.0f ms/s:%s\n", seconds, total / seconds, list.c_str());
			t.by_recorder.clear();
		}
		t.by_program.clear();
		if (!t.by_draw.empty()) {
			std::vector<std::pair<double, uint64_t>> draws;
			double                                   total = 0.0;
			uint64_t                                 n     = 0;
			for (const auto& [ps, entry]: t.by_draw) {
				draws.emplace_back(entry.first, ps);
				total += entry.first;
				n += entry.second;
			}
			std::sort(draws.begin(), draws.end(), std::greater<>());
			std::string list;
			for (size_t i = 0; i < draws.size() && i < 16u; ++i)
				list += fmt::format(" 0x{:016x}:{:.1f}ms/{}x", draws[i].second, draws[i].first / seconds,
				                    t.by_draw[draws[i].second].second);
			std::fprintf(stderr, "[diag] draws by pixel shader (ms/s, draws over %.1f s; 0 = no pixel shader): %.0f ms/s in %llu "
			             "timed draws, %zu shaders:%s\n", seconds, total / seconds, static_cast<unsigned long long>(n),
			             t.by_draw.size(), list.c_str());
			t.by_draw.clear();
		}
		t.ms    = {};
		t.count = {};
		t.bucket_count = {};
		t.bucket_ms    = {};
		t.last  = now;
	}
	return static_cast<int>(pair);
}

void DiagGpuTimerEnd(CommandRecorder buffer, int pair) {
	if (pair < 0 || g_gpu_timer == nullptr) return;
	buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, g_gpu_timer->pool, static_cast<uint32_t>(pair) * 2u + 1u);
}
} // namespace

// [diag] GPU time of other recorders (kind 5), by name.
int DiagGpuScopeBegin(const CommandBuffer& command, const char* name) {
	const int pair = DiagGpuTimerBegin(command.GetContext(), command.RawForDiag(), 5);
	if (pair >= 0) g_gpu_timer->names[static_cast<size_t>(pair)] = name;
	return pair;
}
void DiagGpuScopeEnd(const CommandBuffer& command, int pair) {
	DiagGpuTimerEnd(command.RawForDiag(), pair);
}

// [diag] GPU time of draws (kind 2), reported with the compute times.
int DiagGpuDrawTimerBegin(RenderContext& context, CommandRecorder buffer, uint64_t hash) {
	return DiagGpuTimerBegin(context, buffer, 2, hash);
}
void DiagGpuDrawTimerArm(RenderContext& context, CommandRecorder buffer) {
	if (!Common::DiagGpuTimersOn() || context.GetGraphics().host_query_reset_enabled) return;
	if (g_gpu_timer == nullptr) {
		// Created by the first timed dispatch (DiagGpuTimerBegin).
		return;
	}
	auto&              t = *g_gpu_timer;
	constexpr uint32_t N = 64;
	if (t.next % DiagGpuTimer::Pairs + N > DiagGpuTimer::Pairs) t.next += DiagGpuTimer::Pairs - t.next % DiagGpuTimer::Pairs;
	const auto start = t.next % DiagGpuTimer::Pairs;
	for (uint32_t i = 0; i < N; ++i)
		if (!DiagCollect(t, start + i)) return; // one of them is still in flight: this pass is not timed
	t.next += N;
	buffer.resetQueryPool(t.pool, start * 2u, N * 2u);
	t.armed_next = start;
	t.armed_end  = start + N;
}
void DiagGpuDrawTimerEnd(CommandRecorder buffer, int pair) {
	DiagGpuTimerEnd(buffer, pair);
}

namespace {
// The fingerprint bit table: every split-pass target gets its own bit (1..255; keys not registered
// read 0, they are only recorded, never checked). The file C:/Dev/kyty_fpindex_off gives each target
// the old shared bucket (address bits 8..13) instead, from the same shaders (A/B at run time).
struct SplitFingerprintTable {
	std::unordered_map<uint32_t, uint32_t> exact; // key -> bit
	bool                                   buckets = false;
	int64_t                                checked = 0;
	bool                                   cleared = false;
};
SplitFingerprintTable g_fp_table;

void UpdateSplitFingerprintTable(Buffer& buffer, const std::vector<uint64_t>& targets) {
	auto& t = g_fp_table;
	if (!t.cleared) {
		buffer.Fill(ShaderRecompiler::SplitFingerprintTableOffset,
		            uint64_t {ShaderRecompiler::SplitFingerprintTableEntries} * 4u, 0);
		t.cleared = true;
	}
	const auto key_of = [](uint64_t target) {
		return static_cast<uint32_t>((target >> 8u) & (ShaderRecompiler::SplitFingerprintTableEntries - 1u));
	};
	const auto bit_of = [&](uint32_t key, uint32_t exact) { return t.buckets ? key & 63u : exact; };
	const auto write  = [&](uint32_t key, uint32_t bit) {
		buffer.Fill(ShaderRecompiler::SplitFingerprintTableOffset + uint64_t {key} * 4u, 4u, bit);
	};
	if (const auto now = Common::CoarseNowNs(); now - t.checked > 2'000'000'000ll) {
		t.checked          = now;
		const bool buckets = std::filesystem::exists("C:/Dev/kyty_fpindex_off");
		if (buckets != t.buckets) {
			t.buckets = buckets;
			for (const auto& [key, bit]: t.exact) write(key, bit_of(key, bit));
			std::fprintf(stderr, "[diag] split fingerprint table: %s bits for %zu targets\n",
			             buckets ? "old shared (address bits 8..13)" : "exact", t.exact.size());
		}
	}
	for (const auto target: targets) {
		const auto key = key_of(target);
		if (t.exact.contains(key)) continue;
		const auto bit = 1u + static_cast<uint32_t>(t.exact.size() % 255u);
		t.exact.emplace(key, bit);
		write(key, bit_of(key, bit));
	}
}
} // namespace

// The fingerprint bit of a split-pass target, or -1 if it has none (not registered).
int SplitFingerprintBit(uint64_t target) {
	auto&      t     = g_fp_table;
	const auto key   = static_cast<uint32_t>((target >> 8u) & (ShaderRecompiler::SplitFingerprintTableEntries - 1u));
	const auto found = t.exact.find(key);
	if (found == t.exact.end()) return -1;
	return static_cast<int>(t.buckets ? (key & 63u) : found->second);
}

// Passes whose function no workgroup of pass 0 calls exit at their first instruction on every
// workgroup, so they need not be recorded at all (most passes of a material dispatch: ~99% of them
// ran for under 20 us). The workgroups' fingerprints are ORed on the GPU into 256 bits read back
// here, which waits for pass 0 to finish. KYTY_SPLIT_SKIP=0 or the file C:/Dev/kyty_splitskip_off
// records every pass instead.
static bool SplitSkipEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SPLIT_SKIP");
		return value == nullptr || value[0] != '0';
	}();
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		// Without fingerprints (their own A/B switch) nothing is recorded to skip by.
		off = std::filesystem::exists("C:/Dev/kyty_splitskip_off") || std::filesystem::exists("C:/Dev/kyty_fingerprint_off");
	}
	return enabled && !off;
}

// The census waits for the GPU; the passes of functions used by one of the program's last N
// censuses can be recorded meanwhile (those not used after all exit at once, as every pass did
// before the census existed). Opt-in, KYTY_SPLIT_PREDICT=N or the file C:/Dev/kyty_splitpredict_on
// (N = 16): in Wolverine gameplay it halves the census wait (~230 -> 120-165 ms per 2 s) but ~40%
// of the passes recorded ahead are unused, and the frame rate does not change (A/B 8.6 vs 8.7 fps).
static uint64_t SplitPredictWindow() {
	static const uint64_t window = [] {
		const char* value = std::getenv("KYTY_SPLIT_PREDICT");
		return value != nullptr ? std::strtoull(value, nullptr, 10) : 0ull;
	}();
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_splitpredict_on");
	}
	return window != 0u ? window : on ? 16u : 0u;
}

// Experiment, run-time switch (file C:/Dev/kyty_splitnowait_on): the census is not waited for. The passes
// of the functions that one of the program's last SplitNoWaitWindow censuses used are recorded at once
// (a pass whose function is not used after all exits at its first instruction on every workgroup); a
// function that newly appears is NOT shaded in that dispatch - its pass is recorded from the next
// census read on. Measures what the census wait costs and how often a function would be missed.
static constexpr uint64_t SplitNoWaitWindow = 512;
static constexpr uint32_t SplitRingSlots    = 64;
// With the staged pipeline it is the default (user decision 2026-12-23, to be revisited: it is not exact);
// the file C:/Dev/kyty_splitnowait_off goes back to waiting.
static bool SplitNoWaitOn(bool pipelined) {
	static int64_t checked = 0;
	static bool    on = false, off = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_splitnowait_on");
		off     = std::filesystem::exists("C:/Dev/kyty_splitnowait_off");
	}
	return on || (pipelined && !off);
}
// Split passes side by side. On by default (2026-12-25); off: polled file C:/Dev/kyty_splitpar_off, or
// KYTY_SPLIT_PAR=0.
// The passes 1..N of a split dispatch are the same guest dispatch, each with one function linked: a lane runs to
// its end in the pass of its function and is killed in every other (docs/table-calls-design.md), so the passes
// write different pixels and none reads what another writes - on the console they are ONE dispatch whose waves
// run side by side. Here every pass stood between two global barriers and every bind of an output image added a
// barrier of its own, so the GPU ran them one after the other: a used pass takes 0.2-1.3 ms and none less than
// 0.2 ms however few pixels it shades (2026-12-25), ~20 of them a frame in one 15-25 ms command buffer that the
// frame's last label waits for. With the switch the first pass recorded keeps the barrier in front of it (pass 0
// and the census come first), the passes after it get none, and one barrier follows the last. Nothing is
// reordered and no command is dropped but those barriers.
// t_split_par: 0 = off, 1 = the first pass of such a run, 2 = a later one.
static bool SplitParOn() {
	static const bool disabled = [] {
		const char* value = std::getenv("KYTY_SPLIT_PAR");
		return value != nullptr && value[0] == '0';
	}();
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_splitpar_off");
	}
	return !disabled && !off;
}
static thread_local uint32_t t_split_par = 0;
// A pass after the first of a side-by-side run is being recorded: a repeated barrier of an image it writes (same
// layout, same access as the pass before left it in) is left out (Image::Transit).
bool SplitPassSideBySide() {
	return t_split_par == 2u;
}
namespace {
// [diag] "[diag] split census no-wait 2s", per thread.
struct DiagNoWait {
	uint64_t nowait = 0, waited = 0, harvested = 0, missed_censuses = 0, missed_functions = 0, used = 0, recorded = 0;
	uint64_t overflow = 0;
	double   record_ms = 0.0; // CPU time recording the predicted passes
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
thread_local DiagNoWait t_diag_nowait;
} // namespace

// Reads the summaries of the censuses nobody waited for whose command buffers have finished.
void RenderExecutor::SplitCensusHarvest() {
	if (m_fp_pending.empty() || m_fp_ring == nullptr) return;
	auto& scheduler = m_context.GetCommandScheduler();
	auto& d         = t_diag_nowait;
	const auto* ring = reinterpret_cast<const volatile uint32_t*>(m_fp_ring->Mapped().data());
	size_t kept = 0;
	for (size_t i = 0; i < m_fp_pending.size(); ++i) {
		const auto pending = m_fp_pending[i];
		if (!scheduler.IsFree(pending.tick)) {
			m_fp_pending[kept++] = pending;
			continue;
		}
		const auto* words  = ring + pending.slot * 16u;
		auto&       memory = m_split_memory[pending.hash];
		++memory.count;
		++d.harvested;
		if (words[8] != 0u) {
			// More workgroups than fingerprints: nothing known about this one. Wait for the next ones.
			memory.wait_until = memory.count + 16u;
			++d.overflow;
			continue;
		}
		uint32_t missing = 0;
		for (uint32_t w = 0; w < 8u; ++w) {
			const uint32_t used = w == 0u ? words[w] & ~1u : words[w]; // bit 0 is no function's
			missing += static_cast<uint32_t>(std::popcount(used & ~pending.recorded[w]));
			d.used += static_cast<uint32_t>(std::popcount(used));
		}
		d.missed_functions += missing;
		d.missed_censuses += missing != 0u ? 1u : 0u;
		for (uint32_t bit = 1; bit < 256u; ++bit) {
			if (((words[bit >> 5u] >> (bit & 31u)) & 1u) != 0u) memory.seen[bit] = memory.count;
		}
	}
	m_fp_pending.resize(kept);
}

bool RenderExecutor::SplitCensusRecord(int ring_slot) {
	auto* fingerprints = m_context.GetSplitFingerprints();
	if (fingerprints == nullptr) return false;
	auto& graphics = m_context.GetGraphics();
	if (m_fp_or_pipeline == nullptr) {
		const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0, 48u};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(graphics.device.createPipelineLayout(&layout_info, nullptr, &m_fp_or_layout),
		                     "create fingerprint census pipeline layout");
		m_fp_or_pipeline = CreateComputePipeline(graphics.device, GPU_FINGERPRINT_OR_SPV, m_fp_or_layout,
		                                         "create fingerprint census pipeline");
		m_fp_summary = std::make_unique<Buffer>(graphics, m_context.GetCommandScheduler(), MemoryUsage::Download, 0,
		                                        vk::BufferUsageFlagBits::eStorageBuffer |
		                                            vk::BufferUsageFlagBits::eShaderDeviceAddress |
		                                            vk::BufferUsageFlagBits::eTransferDst,
		                                        64u);
	}
	if (ring_slot >= 0 && m_fp_ring == nullptr) {
		m_fp_ring = std::make_unique<Buffer>(graphics, m_context.GetCommandScheduler(), MemoryUsage::Download, 0,
		                                     vk::BufferUsageFlagBits::eStorageBuffer |
		                                         vk::BufferUsageFlagBits::eShaderDeviceAddress |
		                                         vk::BufferUsageFlagBits::eTransferDst,
		                                     64u * SplitRingSlots);
	}
	auto* words = ring_slot >= 0
	                  ? reinterpret_cast<volatile uint32_t*>(m_fp_ring->Mapped().data()) + static_cast<uint32_t>(ring_slot) * 16u
	                  : reinterpret_cast<volatile uint32_t*>(m_fp_summary->Mapped().data());
	// The summary's last census has completed: it was waited for, or its ring slot was read (harvested).
	for (uint32_t i = 0; i < 16u; ++i) words[i] = 0u;
	auto& scheduler = m_context.GetCommandScheduler();
	auto& buffer    = scheduler.Current();
	buffer.EndRendering();
	const auto command = buffer.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eShaderRead;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eComputeShader, {}, 1,
	                        &before, 0, nullptr, 0, nullptr);
	struct {
		uint64_t fingerprints;
		uint64_t summary;
		uint64_t arguments;
		uint64_t pad; // the uvec4 is 16-byte aligned
		uint32_t direct[4];
	} parameters {};
	static_assert(sizeof(parameters) == 48u);
	parameters.fingerprints = fingerprints->BufferDeviceAddress();
	parameters.summary      = ring_slot >= 0 ? m_fp_ring->BufferDeviceAddress() + static_cast<uint64_t>(ring_slot) * 64u
	                                         : m_fp_summary->BufferDeviceAddress();
	parameters.arguments    = m_split_fp.arguments;
	parameters.direct[0]    = m_split_fp.groups[0];
	parameters.direct[1]    = m_split_fp.groups[1];
	parameters.direct[2]    = m_split_fp.groups[2];
	parameters.direct[3]    = ShaderRecompiler::SplitFingerprintWorkgroups;
	command.bindPipeline(vk::PipelineBindPoint::eCompute, m_fp_or_pipeline);
	command.pushConstants(m_fp_or_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(parameters), &parameters);
	command.dispatch(64, 1, 1);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eHost, {}, 1, &after,
	                        0, nullptr, 0, nullptr);
	return true;
}

void DiagSetWaitKind(const char* kind); // [diag] commandScheduler.cpp

bool RenderExecutor::SplitCensusRead(uint64_t tick, std::vector<uint8_t>& run) {
	auto& scheduler = m_context.GetCommandScheduler();
	// The census is submitted and this dispatch has nothing bound: the other guest queue thread may have
	// the renderer while the GPU works (thread split).
	DiagSetWaitKind("census");
	scheduler.WaitPaused(tick);
	scheduler.WaitPriorityOperations(tick);
	DiagSetWaitKind(nullptr);
	auto* words = reinterpret_cast<volatile uint32_t*>(m_fp_summary->Mapped().data());
	if (words[8] != 0u) return false; // more workgroups than fingerprints: run them all
	{
		// [diag] Would a prediction from this program's last 8 censuses have covered this one? Counts
		// censuses with bits outside that union (a predicted dispatch would miss those functions).
		struct History {
			std::array<std::array<uint32_t, 8>, 8> bits {};
			uint32_t                               next = 0, filled = 0;
		};
		static std::unordered_map<uint64_t, History> histories;
		static uint64_t censuses = 0, misses = 0, missed_bits = 0, used_bits = 0;
		static auto     last = std::chrono::steady_clock::now();
		auto&           h    = histories[m_context.GetPipelineCache().SplitHash()];
		std::array<uint32_t, 8> now_bits {};
		for (uint32_t i = 0; i < 8u; ++i) now_bits[i] = words[i];
		if (h.filled >= 8u) {
			++censuses;
			uint32_t missing = 0;
			for (uint32_t w = 0; w < 8u; ++w) {
				uint32_t predicted = 0;
				for (const auto& past: h.bits) predicted |= past[w];
				missing += static_cast<uint32_t>(std::popcount(now_bits[w] & ~predicted));
				used_bits += static_cast<uint32_t>(std::popcount(now_bits[w]));
			}
			if (missing != 0u) ++misses;
			missed_bits += missing;
		}
		h.bits[h.next++ % 8u] = now_bits;
		h.filled = std::min(h.filled + 1u, 8u);
		{
			// [diag] The same for longer memories: a function counts as predicted if one of this
			// program's last W censuses used it. Per W: censuses with a function outside, missed
			// functions, and the predicted functions (what a predicting dispatch would record).
			struct Sticky {
				std::array<uint64_t, 256> seen {}; // census number + 1 of the last use
				uint64_t                  count = 0;
			};
			static constexpr std::array<uint64_t, 4> Windows {8u, 32u, 128u, 512u};
			static std::unordered_map<uint64_t, Sticky> stickies;
			static std::array<uint64_t, 4> miss_census {}, miss_bits {}, predicted {};
			static uint64_t sticky_censuses = 0, sticky_used = 0;
			static auto     sticky_last = std::chrono::steady_clock::now();
			auto& sticky = stickies[m_context.GetPipelineCache().SplitHash()];
			++sticky.count;
			if (sticky.count > 8u) {
				++sticky_censuses;
				for (size_t w = 0; w < Windows.size(); ++w) {
					uint32_t missing = 0;
					for (uint32_t bit = 1; bit < 256u; ++bit) {
						const bool used = ((now_bits[bit >> 5u] >> (bit & 31u)) & 1u) != 0u;
						const bool known = sticky.seen[bit] != 0u && sticky.count - sticky.seen[bit] <= Windows[w];
						missing += used && !known ? 1u : 0u;
						predicted[w] += known ? 1u : 0u;
						if (w == 0u) sticky_used += used ? 1u : 0u;
					}
					miss_bits[w] += missing;
					miss_census[w] += missing != 0u ? 1u : 0u;
				}
			}
			for (uint32_t bit = 1; bit < 256u; ++bit) {
				if (((now_bits[bit >> 5u] >> (bit & 31u)) & 1u) != 0u) sticky.seen[bit] = sticky.count;
			}
			if (const auto t = std::chrono::steady_clock::now(); t - sticky_last > std::chrono::seconds(2)) {
				std::string text;
				for (size_t w = 0; w < Windows.size(); ++w)
					text += fmt::format(" [last {}: {} censuses miss, {} functions missed, {} predicted]", Windows[w],
					                    miss_census[w], miss_bits[w], predicted[w]);
				std::fprintf(stderr, "[diag] split census memory 2s: %llu censuses, %llu functions used;%s\n",
				             (unsigned long long)sticky_censuses, (unsigned long long)sticky_used, text.c_str());
				miss_census = miss_bits = predicted = {};
				sticky_censuses = sticky_used = 0;
				sticky_last = t;
			}
		}
		if (const auto t = std::chrono::steady_clock::now(); t - last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] split census prediction 2s: %llu censuses, %llu with functions outside the last 8 "
			             "(%llu of %llu used bits)\n", (unsigned long long)censuses, (unsigned long long)misses,
			             (unsigned long long)missed_bits, (unsigned long long)used_bits);
			censuses = misses = missed_bits = used_bits = 0;
			last = t;
		}
	}
	{
		auto& memory = m_split_memory[m_context.GetPipelineCache().SplitHash()];
		++memory.count;
		for (uint32_t bit = 1; bit < 256u; ++bit) {
			if (((words[bit >> 5u] >> (bit & 31u)) & 1u) != 0u) memory.seen[bit] = memory.count;
		}
	}
	const auto& targets = m_context.GetPipelineCache().SplitTargets();
	run.assign(targets.size() + 1u, 1u);
	for (size_t i = 0; i < targets.size(); ++i) {
		const int bit = SplitFingerprintBit(targets[i]);
		if (bit <= 0) continue; // no bit of its own: keep it
		run[i + 1u] = static_cast<uint8_t>((words[bit >> 5] >> (bit & 31)) & 1u);
	}
	return true;
}

void RenderExecutor::SubmitPeriodically() {
	// KYTY_PERIODIC_SUBMIT=N: every N draws/dispatches (default 48, 0 = off); the file
	// C:/Dev/kyty_periodic_off turns it off at run time (A/B).
	static const uint32_t every = [] {
		const char* value = std::getenv("KYTY_PERIODIC_SUBMIT");
		return value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 48u;
	}();
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_periodic_off");
	}
	if (every == 0u || off) return;
	auto&      scheduler = m_context.GetCommandScheduler();
	const auto tick      = scheduler.CurrentTick();
	if (tick != m_periodic_tick) {
		m_periodic_tick  = tick;
		m_periodic_count = 0;
	}
	if (++m_periodic_count < every) return;
	scheduler.Flush();
	m_periodic_tick  = scheduler.CurrentTick();
	m_periodic_count = 0;
}

namespace {
// Compute shaders whose dispatches waited for a census (GPU thread only). A handful per game.
std::array<uint64_t, 16> g_waiting_dispatches {};
void NoteDispatchWaits(uint64_t cs_address) {
	if (cs_address == 0u) return;
	for (auto& entry: g_waiting_dispatches) {
		if (entry == cs_address) return;
		if (entry == 0u) {
			entry = cs_address;
			return;
		}
	}
	g_waiting_dispatches[cs_address % g_waiting_dispatches.size()] = cs_address;
}
// (1 is no shader's address and keeps the list's end where it is.)
void ForgetDispatchWaits(uint64_t cs_address) {
	for (auto& entry: g_waiting_dispatches)
		if (entry == cs_address && cs_address != 0u) entry = 1u;
}
} // namespace

bool RenderExecutor::DispatchWaits(uint64_t cs_address) noexcept {
	if (cs_address == 0u) return false;
	for (const auto entry: g_waiting_dispatches) {
		if (entry == cs_address) return true;
		if (entry == 0u) return false;
	}
	return false;
}

void RenderExecutor::RunSplitPasses(const std::function<void()>& dispatch_pass) {
	auto& cache = m_context.GetPipelineCache();
	cache.m_split_diag = {};
	const auto diag_start = std::chrono::steady_clock::now();
	uint32_t   diag_passes = 1;
	cache.BeginSplitDispatch();
	// Numbered by multi-pass dispatches only; single-pass ones share the next number (pass 0).
	g_diag_split_id   = g_diag_multi_pass + 1u;
	g_diag_split_pass = 0;
	dispatch_pass();
	struct DiagReport {
		PipelineCache&                         cache;
		std::chrono::steady_clock::time_point  start;
		uint32_t&                              passes;
		~DiagReport() {
			// [diag] CPU time of split dispatches (every 50th, and any slower than 1 s).
			if (passes <= 1u) return;
			static std::atomic<uint32_t> count {0};
			const auto n  = count.fetch_add(1) + 1u;
			const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			if (n % 50u != 1u && ms < 1000.0) return;
			std::fprintf(stderr,
			             "[diag] split dispatch #%u: %u passes, %.1f ms total, program lookup %.1f ms "
			             "(prepare %.1f, get program %.1f: source refresh %.1f, plan restore %.1f, module find %.1f; "
			             "pass 0: refresh %.1f, find %.1f)\n",
			             n, passes, ms, cache.m_split_diag.program, cache.m_split_diag.prepare,
			             cache.m_split_diag.get_program, cache.m_split_diag.refresh, cache.m_split_diag.restore,
			             cache.m_split_diag.find, cache.m_split_diag.refresh0, cache.m_split_diag.find0);
			std::fflush(stderr);
		}
	} diag_report {cache, diag_start, diag_passes};
	diag_passes = cache.SplitPassCount();
	if (diag_passes > 1u) ++g_diag_multi_pass;
	// Only the passes whose function a workgroup of pass 0 calls (see SplitCensusRecord). The census
	// needs the GPU to finish pass 0 and everything before it. Meanwhile the passes of the functions
	// this program's last censuses used are recorded and submitted; after it, the used ones left.
	auto&                scheduler   = m_context.GetCommandScheduler();
	const auto           count       = cache.SplitPassCount();
	if (count <= 1u) { // not a split dispatch
		m_split_fp = {};
		cache.BeginSplitDispatch();
		return;
	}
	std::vector<uint8_t> done(count, 0u);
	uint64_t             census_tick = 0;
	bool                 census      = false;
	bool                 nowait      = false;
	std::vector<uint8_t> nowait_want;
	if (count > 3u && m_split_fp.recorded && SplitSkipEnabled()) {
		SplitCensusHarvest();
		// Without waiting: only for a program whose memory holds enough censuses, and while a ring slot
		// is free (a slot is free once its census was read).
		SplitCensusPending pending {.hash = cache.SplitHash()};
		if (SplitNoWaitOn(m_context.GetGpu().Pipelined()) && m_fp_pending.size() < SplitRingSlots) {
			if (const auto found = m_split_memory.find(pending.hash);
			    found != m_split_memory.end() && found->second.count >= 16u && found->second.count > found->second.wait_until) {
				const auto& memory  = found->second;
				const auto& targets = cache.SplitTargets();
				nowait_want.assign(count, 0u);
				nowait = targets.size() + 1u == count;
				for (size_t i = 0; nowait && i < targets.size(); ++i) {
					const int bit = SplitFingerprintBit(targets[i]);
					if (bit <= 0) {
						nowait_want[i + 1u] = 1u; // no bit of its own: always recorded
						continue;
					}
					if (memory.seen[bit] != 0u && memory.count - memory.seen[bit] < SplitNoWaitWindow) {
						nowait_want[i + 1u] = 1u;
						pending.recorded[static_cast<uint32_t>(bit) >> 5u] |= 1u << (static_cast<uint32_t>(bit) & 31u);
					}
				}
			}
		}
		if (nowait) {
			// A slot no pending census uses.
			std::array<bool, SplitRingSlots> busy {};
			for (const auto& p: m_fp_pending) busy[p.slot] = true;
			while (busy[m_fp_ring_next % SplitRingSlots]) ++m_fp_ring_next;
			pending.slot = m_fp_ring_next++ % SplitRingSlots;
		}
		if (SplitCensusRecord(nowait ? static_cast<int>(pending.slot) : -1)) {
			if (nowait) ForgetDispatchWaits(m_dispatch_cs);
			else NoteDispatchWaits(m_dispatch_cs);
			census      = true;
			census_tick = scheduler.CurrentTick();
			if (nowait) {
				pending.tick = census_tick;
				m_fp_pending.push_back(pending);
			} else {
				scheduler.Flush();
			}
		} else {
			nowait = false;
		}
		auto& d = t_diag_nowait;
		(nowait ? d.nowait : d.waited)++;
		if (nowait) for (uint32_t pass = 1; pass < count; ++pass) d.recorded += nowait_want[pass];
		if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
			if (d.nowait != 0u || d.harvested != 0u)
				std::fprintf(stderr, "[diag] split census no-wait 2s: %llu dispatches without waiting (%llu passes recorded in %.1f ms), %llu "
				             "waited for; %llu censuses read later: %llu functions used, %llu censuses with a function that "
				             "was not recorded (%llu functions), %llu without fingerprints for every workgroup\n",
				             (unsigned long long)d.nowait, (unsigned long long)d.recorded, d.record_ms, (unsigned long long)d.waited,
				             (unsigned long long)d.harvested, (unsigned long long)d.used, (unsigned long long)d.missed_censuses,
				             (unsigned long long)d.missed_functions, (unsigned long long)d.overflow);
			d      = {};
			d.last = now;
		}
	}
	m_split_fp = {};
	// Records the passes of `want` that are not recorded yet.
	const auto record = [&](const std::vector<uint8_t>& want) {
		const auto wanted = [&](uint32_t pass) { return want[pass] != 0u && done[pass] == 0u; };
		// Looks up the programs of the passes from `first` on and starts their missing pipeline
		// builds in parallel, before any of them dispatches.
		const auto prefetch_from = [&](uint32_t first) {
			m_split_prefetch = true;
			for (uint32_t pass = first; pass < count; ++pass) {
				if (!wanted(pass)) continue;
				cache.SetSplitPass(pass);
				dispatch_pass();
			}
			m_split_prefetch = false;
		};
		if (count > 1u && cache.SplitPrefetchNeeded()) prefetch_from(1u);
		// The passes' SRT walks, done ahead on worker threads (the GPU thread repeats any that failed).
		if (count > 2u && PipelineCache::SplitPrewalkEnabled()) {
			cache.SetSplitPrewalk(true);
			for (uint32_t pass = 1; pass < count; ++pass) {
				if (!wanted(pass)) continue;
				cache.SetSplitPass(pass);
				dispatch_pass();
			}
			cache.SetSplitPrewalk(false);
			cache.RunPrewalks();
		}
		const bool side_by_side = SplitParOn();
		uint32_t   in_run       = 0;
		for (uint32_t pass = 1; pass < count; ++pass) {
			if (!wanted(pass)) continue;
			cache.SetSplitPass(pass);
			g_diag_split_pass = pass;
			t_split_par       = side_by_side ? (in_run == 0u ? 1u : 2u) : 0u;
			++in_run;
			// A pass whose module has no pipeline yet (a new specialization of a pass seen before)
			// stops here, so it and the passes after it build in parallel instead of one by one.
			m_split_check_stall = true;
			dispatch_pass();
			m_split_check_stall = false;
			if (m_split_stalled) {
				m_split_stalled = false;
				prefetch_from(pass);
				cache.SetSplitPass(pass);
				dispatch_pass();
			}
			done[pass] = 1u;
		}
		t_split_par = 0;
		if (side_by_side && in_run != 0u) {
			// The barrier every pass used to end with, once for the run.
			auto& run_buffer = scheduler.Current();
			run_buffer.EndRendering();
			ShaderAccessBarrier(run_buffer.Handle(), vk::PipelineStageFlagBits::eComputeShader);
			static uint64_t diag_runs = 0, diag_passes = 0;
			static auto     diag_last = std::chrono::steady_clock::now();
			++diag_runs;
			diag_passes += in_run;
			if (const auto now = std::chrono::steady_clock::now(); now - diag_last > std::chrono::seconds(2)) {
				std::fprintf(stderr, "[diag] split passes side by side 2s: %llu runs, %llu passes\n",
				             static_cast<unsigned long long>(diag_runs), static_cast<unsigned long long>(diag_passes));
				diag_runs = diag_passes = 0;
				diag_last               = now;
			}
		}
	};
	if (nowait) {
		// The predicted passes and no wait: the census only feeds the memory (SplitCensusHarvest).
		const auto record_start = std::chrono::steady_clock::now();
		record(nowait_want);
		t_diag_nowait.record_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - record_start).count();
		cache.BeginSplitDispatch();
		return;
	}
	std::vector<uint8_t> want(count, 1u);
	std::vector<uint8_t> predicted;
	uint32_t             predicted_count = 0;
	if (const auto window = SplitPredictWindow(); census && window != 0u) {
		if (const auto found = m_split_memory.find(cache.SplitHash()); found != m_split_memory.end()) {
			const auto& memory  = found->second;
			const auto& targets = cache.SplitTargets();
			predicted.assign(count, 0u);
			for (size_t i = 0; i < targets.size(); ++i) {
				const int bit = SplitFingerprintBit(targets[i]);
				if (bit > 0 && memory.seen[bit] != 0u && memory.count - memory.seen[bit] < window) {
					predicted[i + 1u] = 1u;
					++predicted_count;
				}
			}
			if (predicted_count != 0u) {
				record(predicted);
				scheduler.Flush();
			}
		}
	}
	{
		// [diag] Per 2 s: censuses, the time waiting for them, and the passes by fate.
		static uint64_t diag_dispatches = 0, diag_census = 0, diag_passes_total = 0, diag_skipped = 0;
		static uint64_t diag_predicted = 0, diag_predicted_unused = 0, diag_late = 0;
		static double   diag_wait_ms   = 0.0;
		static auto     diag_last      = std::chrono::steady_clock::now();
		if (count > 3u) {
			++diag_dispatches;
			diag_passes_total += count - 1u;
		}
		if (census) {
			const auto           start = std::chrono::steady_clock::now();
			std::vector<uint8_t> run;
			if (SplitCensusRead(census_tick, run) && run.size() == count) {
				++diag_census;
				want = std::move(run);
				for (uint32_t pass = 1; pass < count; ++pass) {
					const bool ahead = predicted_count != 0u && predicted[pass] != 0u;
					diag_skipped += want[pass] == 0u && !ahead ? 1u : 0u;
					diag_predicted_unused += want[pass] == 0u && ahead ? 1u : 0u;
					diag_late += want[pass] != 0u && !ahead ? 1u : 0u;
				}
				diag_predicted += predicted_count;
			}
			diag_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		}
		if (const auto now = std::chrono::steady_clock::now(); now - diag_last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] split pass skip 2s: %llu dispatches, %llu with a census (%.1f ms waiting), %llu of %llu passes skipped; "
			             "%llu recorded ahead (%llu of them unused), %llu after the census\n",
			             (unsigned long long)diag_dispatches, (unsigned long long)diag_census, diag_wait_ms,
			             (unsigned long long)diag_skipped, (unsigned long long)diag_passes_total,
			             (unsigned long long)diag_predicted, (unsigned long long)diag_predicted_unused,
			             (unsigned long long)diag_late);
			diag_dispatches = diag_census = diag_passes_total = diag_skipped = 0;
			diag_predicted = diag_predicted_unused = diag_late = 0;
			diag_wait_ms = 0.0;
			diag_last    = now;
		}
	}
	record(want);
	cache.BeginSplitDispatch();
}

// [diag] KYTY_DIAG_SKIP_PS=1 (with the pixel shader sweep): the file C:/Dev/kyty_skipcs.txt (polled every 0.5 s)
// holds the hash of a compute program (hex); its dispatches are dropped. Only plain programs (no split
// dispatch, no linked function: their passes depend on each other). Every one met is listed once
// ("[skipcs] cs ...").
static bool DiagSkipCompute(const ShaderComputeInputInfo& input, uint32_t split_pass) {
	static const bool diag = [] {
		const char* value = std::getenv("KYTY_DIAG_SKIP_PS");
		return value != nullptr && value[0] == '1';
	}();
	if (!diag || input.stage.module == nullptr) return false;
	const auto& module = *input.stage.module;
	if (split_pass != 0u || module.info.split_fingerprint != 0u || !module.function_code.empty()) return false;
	const auto                   hash = module.info.shader_hash;
	static std::vector<uint64_t> seen;
	static int64_t               checked = 0;
	static uint64_t              skipped = 0, count = 0;
	if (std::find(seen.begin(), seen.end(), hash) == seen.end()) {
		seen.push_back(hash);
		std::fprintf(stderr, "[skipcs] cs 0x%016llx images %zu buffers %zu\n", static_cast<unsigned long long>(hash),
		             module.info.info.images.size(), module.info.info.buffers.size());
		std::fflush(stderr);
	}
	if (const auto now = Common::CoarseNowNs(); now - checked > 500'000'000ll) {
		checked = now;
		skipped = 0;
		if (std::FILE* file = std::fopen("C:/Dev/kyty_skipcs.txt", "r")) {
			char text[64] {};
			if (std::fgets(text, sizeof(text), file) != nullptr) skipped = std::strtoull(text, nullptr, 16);
			std::fclose(file);
		}
	}
	if (skipped == 0u || hash != skipped) return false;
	if ((++count & (count - 1u)) == 0u)
		std::fprintf(stderr, "[skipcs] %llu dispatches dropped so far\n", static_cast<unsigned long long>(count));
	return true;
}

void RenderExecutor::DispatchDirectPass(CommandBuffer& buffer, uint32_t thread_group_x,
                                        uint32_t thread_group_y, uint32_t thread_group_z, uint32_t mode,
                                        bool async_compute) {
	// Second host queue, overlap: a dispatch touches bound buffer ranges and images, which are tracked.
	const CommandBufferPlainScope overlap_scope;
	auto& sh_ctx = buffer.GetShaders();

	if (thread_group_x == 0 || thread_group_y == 0 || thread_group_z == 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: skipping zero-sized dispatch groups=%ux%ux%u "
			     "mode=0x%08" PRIx32 " shader=0x%016" PRIx64 "\n",
			     thread_group_x, thread_group_y, thread_group_z, mode,
			     sh_ctx.GetCs().cs_regs.data_addr);
		}
		return;
	}

	const ContextLock lock(m_context);
	if (sh_ctx.GetCs().cs_regs.data_addr == 0) {
		LOGF("GraphicsRenderDispatchDirect: temporary: ignoring dispatch with null CS shader, "
		     "groups=%ux%ux%u mode=%u\n",
		     thread_group_x, thread_group_y, thread_group_z, mode);
		return;
	}

	constexpr uint32_t DISPATCH_INITIATOR_BASE_BITS     = 0x41u;
	constexpr uint32_t DISPATCH_INITIATOR_MODIFIER_BITS = 0xa038u;
	constexpr uint32_t DISPATCH_INITIATOR_KNOWN_MASK =
	    DISPATCH_INITIATOR_BASE_BITS | DISPATCH_INITIATOR_MODIFIER_BITS;

	const uint32_t unknown_mode_bits = mode & ~DISPATCH_INITIATOR_KNOWN_MASK;
	if (unknown_mode_bits != 0) {
		static std::atomic<uint32_t> log_count {0};
		if (log_count.fetch_add(1, std::memory_order_relaxed) < 32) {
			LOGF("GraphicsRenderDispatchDirect: unknown dispatch initiator bits "
			     "mode=0x%08" PRIx32 " unknown=0x%08" PRIx32 " shader=0x%016" PRIx64
			     " groups=%ux%ux%u\n",
			     mode, unknown_mode_bits, sh_ctx.GetCs().cs_regs.data_addr, thread_group_x,
			     thread_group_y, thread_group_z);
		}
	}

	const auto& cs_regs = sh_ctx.GetCs();

	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	const bool use_thread_dimensions =
	    (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	input_info.dispatch_thread_dimensions = use_thread_dimensions;
	input_info.workgroup_counts[0]        = thread_group_x;
	input_info.workgroup_counts[1]        = thread_group_y;
	input_info.workgroup_counts[2]        = thread_group_z;
	if (use_thread_dimensions) {
		const uint32_t group_sizes[] = {cs_regs.cs_regs.num_thread_x, cs_regs.cs_regs.num_thread_y,
		                                cs_regs.cs_regs.num_thread_z};
		for (uint32_t axis = 0; axis < 3u; ++axis) {
			const auto size = std::max(group_sizes[axis], 1u);
			const auto threads = input_info.workgroup_counts[axis];
			input_info.workgroup_counts[axis] = threads / size + (threads % size != 0u);
		}
	}
	if (!m_context.GetPipelineCache().SplitPrewalkActive()) m_context.GetImageHeap().BeginDraw();
	if (!m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info)) return;
	if (DiagSkipCompute(input_info, m_context.GetPipelineCache().SplitPass())) { // [diag]
		ResetBindings();
		return;
	}
	if (m_split_prefetch) {
		m_context.GetPipelineCache().PrefetchComputePipeline(input_info);
		return;
	}
	if (m_split_check_stall && m_context.GetPipelineCache().NeedsComputePipeline(input_info)) {
		m_split_stalled = true;
		return;
	}
	if (!m_context.GetPipelineCache().ComputePipelineReadyOrStart(input_info)) {
		ResetBindings();
		return;
	}
	if (use_thread_dimensions) {
		input_info.dispatch_threads_num[0]    = thread_group_x;
		input_info.dispatch_threads_num[1]    = thread_group_y;
		input_info.dispatch_threads_num[2]    = thread_group_z;
	}

	const auto& program   = input_info.stage.module->info;
	const auto& resources = *input_info.stage.resources;
	if (resources.specialization_reads.empty() &&
	    (TryConsumeComputeMetaClear(input_info, buffer) ||
	     TryConsumeComputeFill(input_info, buffer, thread_group_x, thread_group_y,
	                           thread_group_z, mode))) {
		ResetBindings();
		return;
	}

	if (use_thread_dimensions) {
		thread_group_x = input_info.workgroup_counts[0];
		thread_group_y = input_info.workgroup_counts[1];
		thread_group_z = input_info.workgroup_counts[2];
	}

	{
		// The lane for this dispatch, while nothing of it is bound or recorded: the compute-only queue
		// takes it if it uses no images (no layout transitions there) and is no split or linked pass.
		const auto& lane_module = *input_info.stage.module;
		m_context.GetCommandScheduler().SelectDispatchLane(
		    lane_module.function_code.empty() && lane_module.info.split_fingerprint == 0u &&
		    m_context.GetPipelineCache().SplitPass() == 0u && lane_module.info.info.images.empty() &&
		    !lane_module.info.info.uses_image_heap);
	}
	buffer.EndRendering();
	bool records_fingerprints = false;
	if (input_info.stage.module->info.split_fingerprint == 1u) {
		// Pass 0 of a split dispatch records each workgroup's call targets from a clear buffer.
		if (auto* fingerprints = m_context.GetSplitFingerprints()) {
			UpdateSplitFingerprintTable(*fingerprints, m_context.GetPipelineCache().SplitTargets());
			fingerprints->Fill(0, ShaderRecompiler::SplitFingerprintTableOffset, 0);
			records_fingerprints = true;
		}
	}
	if (records_fingerprints)
		m_split_fp = {.recorded = true, .arguments = 0, .groups = {thread_group_x, thread_group_y, thread_group_z}};
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info);
	auto& bindings = m_compute_bindings;
	PrepareBindings(input_info.stage, bindings);
	if (program.bindings.dispatch_thread_dword != ShaderRecompiler::IR::PushData::NoStart) {
		std::copy(std::begin(input_info.dispatch_threads_num), std::end(input_info.dispatch_threads_num),
		          bindings.shader_data.begin() + program.bindings.dispatch_thread_dword);
	}
	PreparedBindings* descriptor_stage = &bindings;
	CacheDmaBases(m_context, input_info.stage);
	FindBuffers(std::span {&descriptor_stage, 1u});
	if (program.info.uses_dma) {
		m_context.PrepareBda();
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	if (program.info.uses_image_heap) {
		m_context.GetImageHeap().Rebind(*this);
	}
	RebindImages(bindings);
	BindSharedMemory(m_context, input_info, bindings);
	RebindBuffers(bindings);

	// From here to the dispatch nothing but this dispatch is recorded: a batch stays open.
	thread_local std::vector<ComputeAccess> batch_accesses;
	bool                                    batch_reads_anything = false;
	{
		// Second host queue, overlap: what the queues share beyond bound ranges and images.
		const auto& overlap_module = *input_info.stage.module;
		if (!overlap_module.function_code.empty() || overlap_module.info.split_fingerprint != 0u ||
		    m_context.GetPipelineCache().SplitPass() != 0u) {
			OverlapNoteShared("a split or linked dispatch");
		}
		if (overlap_module.info.info.uses_gds) OverlapNoteShared("GDS");
		if (input_info.lds_storage || bindings.shared_memory.buffer != nullptr) OverlapNoteShared("a shared memory buffer");
	}
	const bool batched = ComputeBatchAccesses(input_info, bindings, m_context.GetPipelineCache().SplitPass(),
	                                          batch_accesses, batch_reads_anything);
	g_diag_cb_op = batched ? "direct, batched" : "direct, not batchable";
	if (DiagSeqOn()) DiagSeqDispatch(g_diag_cb_op, input_info, bindings, m_context.GetPipelineCache().SplitPass(), 0u);
	std::optional<ComputeBatchScope> batch_scope;
	if (batched) batch_scope.emplace();
	const auto vk_buffer = buffer.Handle();
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	if (batched) {
		ComputeBatchDispatch(vk_buffer, batch_accesses, batch_reads_anything, input_info.stage.module->info.shader_hash);
	} else if (HasStorageWrites(input_info, bindings)) {
		// A host fence used to serialize every dispatch. Preserve its read-before-write ordering
		// while allowing the queue to execute asynchronously.
		if (t_split_par != 2u) ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	if (Config::GraphicsDebugDumpEnabled()) {
		const auto sampled_images = std::count_if(
		    program.info.images.begin(), program.info.images.end(), [](const auto& image) {
			    return image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled;
		    });
		const uint32_t frame_num = static_cast<uint32_t>(m_context.GetGpu().GetFrameNum());
		LOGF("GraphicsRenderDispatchDirect: frame=%u shader=0x%016" PRIx64
		     " hash=0x%016" PRIx64 " tick=%" PRIu64 " completed_tick=%" PRIu64
		     " groups=%ux%ux%u mode=0x%08" PRIx32 " local=%ux%ux%u "
		     "buffers=%zu textures=%zu sampled=%zu storage=%zu samplers=%zu push=%u\n",
		     frame_num, sh_ctx.GetCs().cs_regs.data_addr, program.shader_hash,
		     m_context.GetCommandScheduler().CurrentTick(),
		     m_context.GetCommandScheduler().GetMasterSemaphore().KnownGpuTick(),
		     thread_group_x, thread_group_y, thread_group_z, mode,
		     input_info.threads_num[0], input_info.threads_num[1],
		     input_info.threads_num[2], program.info.buffers.size(), program.info.images.size(),
		     sampled_images, program.info.images.size() - sampled_images,
		     program.info.samplers.size(),
		     program.bindings.UsesPushData()
		         ? static_cast<uint32_t>(sizeof(ShaderRecompiler::IR::PushData))
		         : 0u);
		for (uint32_t i = 0; i < program.info.buffers.size(); i++) {
			const auto& buffer = program.info.buffers[i];
			const auto  r      = DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[i]);
			LOGF("  CS buffer[%u]: source=%u usage=%s addr=0x%012" PRIx64
			     " stride=%u records=%u format=%u\n",
			     i, buffer.source, buffer.written ? "read-write" : "read-only", r.Base48(),
			     r.Stride(), r.NumRecords(), r.RawFormat());
		}
		for (uint32_t i = 0; i < program.info.images.size(); i++) {
			const auto& image = program.info.images[i];
			const auto  r     = DecodeNativeDescriptor<ShaderTextureResource>(resources.images[i]);
			const auto  max_mip = image.r128 ? r.LastLevel() : r.MaxMip();
			LOGF("  CS texture[%u]: source=%u usage=%s sampled=%s addr=0x%010" PRIx64
			     " type=%u fmt=%u extent=%ux%u depth=%u levels=%u tile=%u\n",
			     i, image.source, image.written ? "read-write" : "read-only",
			     image.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled
			         ? "true"
			         : "false",
			     r.Base40(), static_cast<uint32_t>(r.Type()), static_cast<uint32_t>(r.Format()),
			     static_cast<uint32_t>(r.Width5()) + 1u, static_cast<uint32_t>(r.Height5()) + 1u,
			     static_cast<uint32_t>(r.Depth()) + 1u,
			     r.Type() == Prospero::ImageType::kColor2DMsaa ||
			             r.Type() == Prospero::ImageType::kColor2DMsaaArray
			         ? 1u
			         : static_cast<uint32_t>(max_mip) + 1u,
			     static_cast<uint32_t>(r.TileMode()));
		}
		for (uint32_t i = 0; i < program.info.samplers.size(); i++) {
			const auto r = DecodeNativeDescriptor<ShaderSamplerResource>(
			    resources.samplers[program.info.samplers[i].snapshot_index]);
			LOGF("  CS sampler[%u]: source=%u clamp=%u/%u/%u filter=%u/%u/%u mip=%u "
			     "lod=%u-%u bias=%d\n",
			     i, program.info.samplers[i].source, static_cast<uint32_t>(r.ClampX()),
			     static_cast<uint32_t>(r.ClampY()), static_cast<uint32_t>(r.ClampZ()),
			     static_cast<uint32_t>(r.XyMagFilter()), static_cast<uint32_t>(r.XyMinFilter()),
			     static_cast<uint32_t>(r.ZFilter()), static_cast<uint32_t>(r.MipFilter()),
			     static_cast<uint32_t>(r.MinLod()), static_cast<uint32_t>(r.MaxLod()),
			     static_cast<int32_t>(r.LodBias()));
		}
	}

	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	constexpr uint32_t DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE = 1u << 3u;
	const uint64_t     group_threads = uint64_t {std::max(input_info.threads_num[0], 1u)} *
	                                   std::max(input_info.threads_num[1], 1u) *
	                                   std::max(input_info.threads_num[2], 1u);
	if ((mode & DISPATCH_INITIATOR_ORDERED_APPEND_ENABLE) != 0 && program.info.uses_gds &&
	    group_threads <= input_info.wave_size && !input_info.lds_storage) {
		// A single guest wave per group can run in launch order without a device-wide
		// spinlock. Keep the guest workgroup IDs when splitting the dispatch.
		for (uint32_t z = 0; z < thread_group_z; ++z) {
			for (uint32_t y = 0; y < thread_group_y; ++y) {
				for (uint32_t x = 0; x < thread_group_x; ++x) {
					if ((x | y | z) != 0u) {
						ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
					}
					vk_buffer.dispatchBase(x, y, z, 1, 1, 1);
				}
			}
		}
	} else {
		const int diag_timer = DiagGpuTimerBegin(m_context, vk_buffer, DiagTimerKind(input_info, m_context.GetPipelineCache().SplitPass()),
		                                         input_info.stage.module->info.shader_hash);
		{
			// [diag] Workgroups of the program named by KYTY_DIAG_DUMP_HASH (first 8 dispatches).
			static const uint64_t dump_hash = [] {
				const char* value = std::getenv("KYTY_DIAG_DUMP_HASH");
				return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
			}();
			static uint32_t logged = 0;
			if (dump_hash != 0u && input_info.stage.module->info.shader_hash == dump_hash && logged++ < 8u)
				std::fprintf(stderr, "[diag] dispatch 0x%016llx: groups %u x %u x %u, threads %u x %u x %u, wave %u, lds %u dw, scratch %u dw\n",
				             static_cast<unsigned long long>(dump_hash), thread_group_x, thread_group_y, thread_group_z,
				             input_info.threads_num[0], input_info.threads_num[1], input_info.threads_num[2],
				             input_info.wave_size, input_info.lds_size_dwords, input_info.scratch_size_dwords);
		}
		const auto crumb = DiagBreadcrumbBegin(vk_buffer, 1u, input_info.stage.module->info.shader_hash,
		                                       (uint64_t {g_diag_split_id} << 32u | g_diag_split_pass), thread_group_x, thread_group_y, thread_group_z);
		vk_buffer.dispatch(thread_group_x, thread_group_y, thread_group_z);
		DiagBreadcrumbEnd(vk_buffer, crumb);
		m_context.GetBufferCache().StampWrites();
		DiagGpuTimerEnd(vk_buffer, diag_timer);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);

	// The removed host fence also ordered read-only dispatches before later writers. A batched
	// dispatch gets this barrier when its batch is closed (a side-by-side split pass: after its run).
	if (!batched && t_split_par == 0u) ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	batch_scope.reset();
	ResetBindings();
	SubmitPeriodically();
}

extern uint64_t g_diag_span_program; // [diag] descriptors.cpp
void DiagBindingsNear(uint64_t address, uint64_t size); // [diag] descriptors.cpp

void RenderExecutor::DispatchIndirectPass(CommandBuffer& buffer, uint64_t args_addr, uint32_t mode,
                                          bool async_compute) {
	EXIT_IF(args_addr == 0 || (args_addr & 3u) != 0);
	const CommandBufferPlainScope overlap_scope; // as in DispatchDirectPass
	const bool thread_dimensions = (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0;
	const ContextLock lock(m_context);
	// The arguments as guest memory holds them, when no GPU write to them is outstanding.
	vk::DispatchIndirectCommand args {};
	bool args_known = !m_context.GetBufferCache().HasGpuDirtyBytes(args_addr, sizeof(args)) &&
	                  !m_context.GetBufferCache().IsHot(args_addr, sizeof(args)) &&
	                  LibKernel::Memory::TryReadBacking(args_addr, &args, sizeof(args));
	if (!args_known) {
		// Or as small command-stream fills left them (see BufferCache::m_known_dwords).
		auto& cache = m_context.GetBufferCache();
		args_known  = cache.KnownGpuDword(args_addr, args.x) && cache.KnownGpuDword(args_addr + 4u, args.y) &&
		              cache.KnownGpuDword(args_addr + 8u, args.z);
		if (args_known) g_diag_thread_dims.by_fill++;
	}
	if (args_known && (args.x == 0 || args.y == 0 || args.z == 0)) {
		return;
	}
	const auto& cs_regs = buffer.GetShaders().GetCs();
	if (cs_regs.cs_regs.data_addr == 0) {
		return;
	}
	{
		// [diag] Thread-dimension indirect dispatches of the program at KYTY_DIAG_DUMP_HASH: the args
		// address and the recent bindings that wrote it (once per address).
		static const uint64_t dump_hash = [] {
			const char* value = std::getenv("KYTY_DIAG_DUMP_HASH");
			return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
		}();
		// [diag] KYTY_DIAG_INIT_ARGS=1: thread-dimension dispatches of the init kernels at 0x909973900..0x909974300
		// read their args back from the GPU; absurd counts are explained (they hang the GPU otherwise).
		static const bool init_args = [] {
			const char* value = std::getenv("KYTY_DIAG_INIT_ARGS");
			return value != nullptr && value[0] == '1';
		}();
		const auto cs_address = buffer.GetShaders().GetCs().cs_regs.data_addr;
		if (init_args && thread_dimensions && cs_address >= 0x909973900ull && cs_address < 0x909974300ull) {
			auto&                       cache = m_context.GetBufferCache();
			vk::DispatchIndirectCommand gpu {};
			if (cache.DiagReadGpuBuffer(args_addr, sizeof(gpu), &gpu)) {
				const double count = double(gpu.x) * double(gpu.y) * double(gpu.z);
				static uint64_t checked = 0, absurd = 0;
				checked++;
				if (count > 1e9) {
					absurd++;
					std::fprintf(stderr, "[diag] ABSURD init args at 0x%llx (cs 0x%llx): GPU (%u, %u, %u) threads; %llu of %llu so far\n",
					             static_cast<unsigned long long>(args_addr), static_cast<unsigned long long>(cs_address),
					             gpu.x, gpu.y, gpu.z, (unsigned long long)absurd, (unsigned long long)checked);
					cache.DiagDescribe(args_addr, sizeof(gpu));
					DiagBindingsNear(args_addr & ~uint64_t {0x7f}, 0x80);
					std::fflush(stderr);
					return; // [diag] only under KYTY_DIAG_INIT_ARGS, so the run survives to log more
				}
			}
		}
		static std::unordered_set<uint64_t> seen;
		if (dump_hash != 0u && thread_dimensions && seen.size() < 32u && seen.insert(args_addr).second) {
			vk::DispatchIndirectCommand cpu {};
			LibKernel::Memory::TryReadBacking(args_addr, &cpu, sizeof(cpu));
			std::fprintf(stderr, "[diag] thread-dims indirect args at 0x%llx (cs 0x%llx): CPU copy (%u, %u, %u), gpu dirty %d\n",
			             static_cast<unsigned long long>(args_addr),
			             static_cast<unsigned long long>(buffer.GetShaders().GetCs().cs_regs.data_addr), cpu.x, cpu.y, cpu.z,
			             m_context.GetBufferCache().HasGpuDirtyBytes(args_addr, sizeof(cpu)) ? 1 : 0);
			DiagBindingsNear(args_addr, sizeof(cpu));
			std::fflush(stderr);
		}
	}
	ShaderComputeInputInfo input_info {};
	input_info.async_compute = async_compute;
	input_info.indirect_args_address = args_addr;
	input_info.dispatch_thread_dimensions = thread_dimensions;
	if (!m_context.GetPipelineCache().SplitPrewalkActive()) m_context.GetImageHeap().BeginDraw();
	if (!m_context.GetPipelineCache().GetComputeProgram(cs_regs, input_info)) return;
	if (DiagSkipCompute(input_info, m_context.GetPipelineCache().SplitPass())) { // [diag]
		ResetBindings();
		return;
	}
	{
		// [diag] Indirect dispatches of the program at KYTY_DIAG_DUMP_HASH: args address, the args as the GPU
		// holds them (read back), and the recent bindings that wrote them. Absurd sizes are logged always
		// and skipped (diagnostic only: they hang the GPU).
		static const uint64_t dump_hash = [] {
			const char* value = std::getenv("KYTY_DIAG_DUMP_HASH");
			return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
		}();
		if (dump_hash != 0u && input_info.stage.module != nullptr &&
		    input_info.stage.module->info.shader_hash == dump_hash && !m_context.GetPipelineCache().SplitPrewalkActive()) {
			static uint64_t checked = 0, logged = 0;
			auto&                       cache = m_context.GetBufferCache();
			vk::DispatchIndirectCommand gpu {};
			const bool read = cache.DiagReadGpuBuffer(args_addr, sizeof(gpu), &gpu);
			const double groups = double(gpu.x) * double(gpu.y) * double(gpu.z);
			const bool absurd = read && groups > (thread_dimensions ? 1.7e10 : 6.7e7);
			if (absurd || (++checked % 200u) == 1u || logged < 16u) {
				++logged;
				std::fprintf(stderr, "[diag] %sindirect 0x%016llx #%llu args at 0x%llx: GPU (%u, %u, %u)%s mode %s\n",
				             absurd ? "ABSURD " : "", static_cast<unsigned long long>(dump_hash),
				             static_cast<unsigned long long>(checked), static_cast<unsigned long long>(args_addr), gpu.x,
				             gpu.y, gpu.z, read ? "" : " (unreadable)", thread_dimensions ? "threads" : "groups");
				if (absurd || logged <= 4u) {
					cache.DiagDescribe(args_addr, sizeof(gpu));
					DiagBindingsNear(args_addr, sizeof(gpu));
				}
				std::fflush(stderr);
			}
			if (absurd) {
				ResetBindings();
				return;
			}
		}
	}
	if (m_split_prefetch) {
		m_context.GetPipelineCache().PrefetchComputePipeline(input_info);
		return;
	}
	if (m_split_check_stall && m_context.GetPipelineCache().NeedsComputePipeline(input_info)) {
		m_split_stalled = true;
		return;
	}
	if (!m_context.GetPipelineCache().ComputePipelineReadyOrStart(input_info)) {
		ResetBindings();
		return;
	}
	{
		// The lane for this dispatch, while nothing of it is bound or recorded: the compute-only queue
		// takes it if it uses no images (no layout transitions there) and is no split or linked pass.
		const auto& lane_module = *input_info.stage.module;
		m_context.GetCommandScheduler().SelectDispatchLane(
		    lane_module.function_code.empty() && lane_module.info.split_fingerprint == 0u &&
		    m_context.GetPipelineCache().SplitPass() == 0u && lane_module.info.info.images.empty() &&
		    !lane_module.info.info.uses_image_heap);
	}
	buffer.EndRendering();
	bool records_fingerprints = false;
	if (input_info.stage.module->info.split_fingerprint == 1u) {
		// Pass 0 of a split dispatch records each workgroup's call targets from a clear buffer.
		if (auto* fingerprints = m_context.GetSplitFingerprints()) {
			UpdateSplitFingerprintTable(*fingerprints, m_context.GetPipelineCache().SplitTargets());
			fingerprints->Fill(0, ShaderRecompiler::SplitFingerprintTableOffset, 0);
			records_fingerprints = true;
		}
	}
	auto& pipeline = m_context.GetPipelineCache().GetComputePipeline(input_info);
	auto& bindings = m_compute_bindings;
	PrepareBindings(input_info.stage, bindings);
	if (g_diag_span_program != 0u && g_diag_span_program == input_info.stage.module->info.shader_hash) {
		// [diag] A dispatch that bound a hole-spanning pool window: its arguments as the GPU holds them.
		g_diag_span_program = 0;
		static uint32_t logged = 0;
		vk::DispatchIndirectCommand gpu {};
		if (logged < 40u && m_context.GetBufferCache().DiagReadGpuBuffer(args_addr, sizeof(gpu), &gpu)) {
			++logged;
			std::fprintf(stderr, "[diag]   its indirect args at 0x%llx: GPU (%u, %u, %u) %s, workgroup %u x %u x %u\n",
			             static_cast<unsigned long long>(args_addr), gpu.x, gpu.y, gpu.z,
			             thread_dimensions ? "threads" : "groups", input_info.threads_num[0], input_info.threads_num[1],
			             input_info.threads_num[2]);
			std::fflush(stderr);
		}
	}
	PreparedBindings* descriptor_stage = &bindings;
	CacheDmaBases(m_context, input_info.stage);
	FindBuffers(std::span {&descriptor_stage, 1u});
	const auto& program = input_info.stage.module->info;
	if (program.info.uses_dma) {
		m_context.PrepareBda();
	}
	PrepareRayQuery(m_context, input_info.stage, bindings);
	BindSharedMemory(m_context, input_info, bindings, args_addr);
	if (program.info.uses_image_heap) {
		m_context.GetImageHeap().Rebind(*this);
	}
	RebindImages(bindings);
	// Acquiring arguments can merge cache buffers; finalize shader bindings afterward.
	auto [args_buffer, args_offset] = m_context.GetBufferCache().ObtainBuffer(
	    args_addr, sizeof(vk::DispatchIndirectCommand), false);
	EXIT_IF((args_offset & 3u) != 0);
	// Thread counts the CPU can read become a direct dispatch: the group counts are worked out here,
	// and the shader takes the thread counts inline (address 0). Otherwise a small compute shader
	// converts them on the GPU for an indirect dispatch, which costs a second dispatch and a barrier
	// that the first one must finish behind. Wolverine issues ~4000 such dispatches a second.
	bool     cpu_groups = false;
	bool     counts_ahead = false; // the counts are in the conversion ring behind a barrier already (ChainParallel)
	uint32_t groups[3] {};
	if (thread_dimensions) {
		const uint32_t group_size[3] = {input_info.threads_num[0], input_info.threads_num[1],
		                                input_info.threads_num[2]};
		const auto dword = program.bindings.dispatch_thread_dword;
		if (args_known && ThreadDimsOnCpuEnabled()) {
			const uint32_t threads[3] = {args.x, args.y, args.z};
			if (dword != ShaderRecompiler::IR::PushData::NoStart) {
				std::copy(std::begin(threads), std::end(threads), bindings.shader_data.begin() + dword);
				bindings.shader_data[dword + 3u] = 0;
				bindings.shader_data[dword + 4u] = 0;
			}
			for (uint32_t axis = 0; axis < 3u; ++axis) {
				const auto size = std::max(group_size[axis], 1u);
				groups[axis]    = threads[axis] / size + (threads[axis] % size != 0u);
			}
			cpu_groups = true;
			g_diag_thread_dims.cpu++;
		} else {
			const auto threads_address = args_buffer->BufferDeviceAddress() + args_offset;
			if (dword != ShaderRecompiler::IR::PushData::NoStart) {
				bindings.shader_data[dword]      = 0;
				bindings.shader_data[dword + 1u] = 0;
				bindings.shader_data[dword + 2u] = 0;
				bindings.shader_data[dword + 3u] = static_cast<uint32_t>(threads_address);
				bindings.shader_data[dword + 4u] = static_cast<uint32_t>(threads_address >> 32u);
			}
			m_diag_thread_dims_tag = cs_regs.cs_regs.data_addr;
			// Converted ahead by the first dispatch of this run (ChainParallel, part 2)?
			bool ahead = false;
			if (const auto sequence = GpuOperationSequence(); sequence != 0u && !m_counts_ahead.empty()) {
				for (const auto& entry: m_counts_ahead) {
					if (entry.sequence != sequence) continue;
					if (entry.args_addr == args_addr && std::equal(std::begin(group_size), std::end(group_size), entry.group_size)) {
						args_offset = entry.offset;
						ahead       = true;
					}
					break;
				}
				// (Entries of operations that are behind us were never asked for: gone with the rest of their run.)
				std::erase_if(m_counts_ahead, [&](const auto& entry) { return entry.sequence <= sequence; });
			}
			if (ahead) {
				g_diag_thread_dims.ahead++;
				counts_ahead = true;
				if (DiagSeqOn()) DiagSeq("t thread counts were converted ahead");
			} else {
				g_diag_cb_op = "thread-count conversion on the GPU";
				args_offset  = RecordThreadDimsConversion(buffer.Handle(), threads_address, group_size, args_addr);
				counts_ahead = (ChainParallel() & 2u) != 0u;
				// The conversions ahead looked buffers up: this dispatch's own stand as they are (FindBuffers
				// ran), but the counts' buffer may have been merged.
				if (counts_ahead && dword != ShaderRecompiler::IR::PushData::NoStart) {
					const auto [again_buffer, again_offset] =
					    m_context.GetBufferCache().ObtainBuffer(args_addr, sizeof(vk::DispatchIndirectCommand), false);
					const auto again = again_buffer->BufferDeviceAddress() + again_offset;
					bindings.shader_data[dword + 3u] = static_cast<uint32_t>(again);
					bindings.shader_data[dword + 4u] = static_cast<uint32_t>(again >> 32u);
				}
				(args_known ? g_diag_thread_dims.gpu_known : g_diag_thread_dims.gpu)++;
			}
			args_buffer = m_thread_dims_ring.get();
		}
		if (const auto now = std::chrono::steady_clock::now(); now - g_diag_thread_dims.last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] thread-count dispatches 2s: %llu with counts read on the CPU (direct; %llu indirect "
			             "dispatches of any kind had their counts from fills), %llu converted on the GPU (%llu of them "
			             "readable, path off), %llu more had theirs converted ahead by the first of their run\n",
			             static_cast<unsigned long long>(g_diag_thread_dims.cpu),
			             static_cast<unsigned long long>(g_diag_thread_dims.by_fill),
			             static_cast<unsigned long long>(g_diag_thread_dims.gpu + g_diag_thread_dims.gpu_known),
			             static_cast<unsigned long long>(g_diag_thread_dims.gpu_known),
			             static_cast<unsigned long long>(g_diag_thread_dims.ahead));
			g_diag_thread_dims      = {};
			g_diag_thread_dims.last = now;
		}
	}
	if (records_fingerprints) {
		m_split_fp = cpu_groups ? decltype(m_split_fp) {.recorded = true, .arguments = 0, .groups = {groups[0], groups[1], groups[2]}}
		                        : decltype(m_split_fp) {.recorded = true, .arguments = args_buffer->BufferDeviceAddress() + args_offset, .groups = {}};
	}
	RebindBuffers(bindings);
	// Only a dispatch whose counts the CPU worked out joins a batch: the others read their counts
	// on the GPU, behind the conversion's own barriers.
	thread_local std::vector<ComputeAccess> batch_accesses;
	bool                                    batch_reads_anything = false;
	{
		// Second host queue, overlap: what the queues share beyond bound ranges and images.
		const auto& overlap_module = *input_info.stage.module;
		if (!overlap_module.function_code.empty() || overlap_module.info.split_fingerprint != 0u ||
		    m_context.GetPipelineCache().SplitPass() != 0u) {
			OverlapNoteShared("a split or linked dispatch");
		}
		if (overlap_module.info.info.uses_gds) OverlapNoteShared("GDS");
		if (input_info.lds_storage || bindings.shared_memory.buffer != nullptr) OverlapNoteShared("a shared memory buffer");
	}
	const bool batched = (cpu_groups || counts_ahead) &&
	                     ComputeBatchAccesses(input_info, bindings, m_context.GetPipelineCache().SplitPass(), batch_accesses,
	                                          batch_reads_anything);
	g_diag_cb_op = batched ? "indirect, batched" : cpu_groups ? "indirect, not batchable" : "indirect, counts on the GPU";
	if (DiagSeqOn()) DiagSeqDispatch(g_diag_cb_op, input_info, bindings, m_context.GetPipelineCache().SplitPass(), args_addr);
	std::optional<ComputeBatchScope> batch_scope;
	if (batched) batch_scope.emplace();
	CommitBindings(buffer, vk::PipelineBindPoint::eCompute, pipeline,
	               std::span {&descriptor_stage, 1u});
	const auto vk_buffer = buffer.Handle();
	if (batched) {
		ComputeBatchDispatch(vk_buffer, batch_accesses, batch_reads_anything, input_info.stage.module->info.shader_hash);
	} else if (HasStorageWrites(input_info, bindings)) {
		if (t_split_par != 2u) ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	const int diag_timer = DiagGpuTimerBegin(m_context, vk_buffer, DiagTimerKind(input_info, m_context.GetPipelineCache().SplitPass()),
		                                         input_info.stage.module->info.shader_hash);
	const auto crumb = DiagBreadcrumbBegin(vk_buffer, 2u, input_info.stage.module->info.shader_hash, (uint64_t {g_diag_split_id} << 32u | g_diag_split_pass),
	                                       0u, 0u, 0u);
	if (cpu_groups) {
		vk_buffer.dispatch(groups[0], groups[1], groups[2]);
	} else {
		vk_buffer.dispatchIndirect(args_buffer->Handle(), args_offset);
	}
	DiagBreadcrumbEnd(vk_buffer, crumb);
	m_context.GetBufferCache().StampWrites();
	DiagGpuTimerEnd(vk_buffer, diag_timer);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	if (!batched && t_split_par == 0u) ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	batch_scope.reset();
	ResetBindings();
	SubmitPeriodically();
}


uint64_t RenderExecutor::RecordThreadDimsConversion(CommandRecorder command, uint64_t threads_address,
                                                    const uint32_t (&group_size)[3], uint64_t args_addr) {
	const DiagGpuScope gpu_scope(m_context.GetCommandScheduler(), "thread-count conversion");
	// ChainParallel, part 2: the dispatches that follow this one with nothing but dispatches between (no guest
	// sync, no label, no draw) and GPU-held thread counts have theirs converted here too, between the same two
	// barriers. The guest issues such a run without waiting for anything in it, so no count of it depends on a
	// dispatch of it (on the console the command processor reads the counts while earlier dispatches still run).
	struct Ahead {
		uint64_t sequence, args_addr, threads_address;
		uint32_t group_size[3];
	};
	thread_local std::vector<Ahead> ahead;
	ahead.clear();
	if (args_addr != 0u && (ChainParallel() & 2u) != 0u && GpuOperationSequence() != 0u) {
		auto&             cache = m_context.GetBufferCache();
		UpcomingOperation next;
		for (uint32_t n = 0; n < 512u && ahead.size() < 256u && GpuPeekOperation(n, next) && next.dispatch; ++n) {
			if (!next.indirect || (next.mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) == 0u) continue;
			if (next.args_addr == 0u || (next.args_addr & 3u) != 0u ||
			    !m_context.IsMapped(next.args_addr, sizeof(vk::DispatchIndirectCommand))) continue;
			// Only counts the GPU wrote, in a buffer the cache has (no lookup here creates or merges one). The others
			// are looked at when their dispatch executes: the CPU may read them, or the game is still writing them.
			constexpr uint64_t CountsSize = sizeof(vk::DispatchIndirectCommand);
			if (!cache.HasGpuDirtyBytes(next.args_addr, CountsSize) || cache.IsHot(next.args_addr, CountsSize) ||
			    !cache.IsRegionRegistered(next.args_addr, CountsSize))
				continue;
			ahead.push_back({next.sequence, next.args_addr, 0u, {next.group_size[0], next.group_size[1], next.group_size[2]}});
		}
		// The buffers first (a lookup can merge cache buffers), then their addresses.
		for (const auto& entry: ahead) (void)cache.ObtainBuffer(entry.args_addr, sizeof(vk::DispatchIndirectCommand), false);
		for (auto& entry: ahead) {
			const auto [counts_buffer, counts_offset] = cache.ObtainBuffer(entry.args_addr, sizeof(vk::DispatchIndirectCommand), false);
			entry.threads_address = counts_buffer->BufferDeviceAddress() + counts_offset;
		}
		if (!ahead.empty()) {
			const auto [own_buffer, own_offset] = cache.ObtainBuffer(args_addr, sizeof(vk::DispatchIndirectCommand), false);
			threads_address = own_buffer->BufferDeviceAddress() + own_offset;
			command         = m_context.GetCommandScheduler().Current().Handle(); // (a merge records copies: the handle again)
		}
	}
	if (DiagSeqOn()) DiagSeq("T thread counts converted on the GPU (barrier, helper dispatch, barrier), %zu more ahead", ahead.size());
	constexpr uint64_t Slot  = 16u; // VkDispatchIndirectCommand, padded
	constexpr uint32_t Slots = 4096u;
	auto&              graphics = m_context.GetGraphics();
	if (m_thread_dims_pipeline == nullptr) {
		const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0, 48u};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(graphics.device.createPipelineLayout(&layout_info, nullptr, &m_thread_dims_layout),
		                     "create thread-dimension pipeline layout");
		m_thread_dims_pipeline = CreateComputePipeline(graphics.device, GPU_DISPATCH_THREADS_SPV, m_thread_dims_layout,
		                                               "create thread-dimension pipeline");
		m_thread_dims_ring = std::make_unique<Buffer>(
		    graphics, m_context.GetCommandScheduler(), MemoryUsage::DeviceLocal, 0,
		    vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndirectBuffer |
		        vk::BufferUsageFlagBits::eShaderDeviceAddress | vk::BufferUsageFlagBits::eTransferDst,
		    Slot * Slots);
	}
	const uint64_t offset = Slot * (m_thread_dims_next++ % Slots);
	// Earlier writes of the thread counts (and earlier indirect reads of this slot) come first.
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite;
	before.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eComputeShader, {}, 1,
	                        &before, 0, nullptr, 0, nullptr);
	// [diag] KYTY_DIAG_THREADS_GUARD=1: sizes over 2^26 workgroups run as empty dispatches and are
	// reported with their thread counts and argument address (diagnostic, not a fix: they hang the GPU).
	static const bool guard = [] {
		const char* value = std::getenv("KYTY_DIAG_THREADS_GUARD");
		return value != nullptr && value[0] == '1';
	}();
	static std::unique_ptr<Buffer> report;
	static uint32_t                reported = 0;
	if (guard && report == nullptr) {
		report = std::make_unique<Buffer>(graphics, m_context.GetCommandScheduler(), MemoryUsage::Download, 0,
		                                  vk::BufferUsageFlagBits::eStorageBuffer |
		                                      vk::BufferUsageFlagBits::eShaderDeviceAddress |
		                                      vk::BufferUsageFlagBits::eTransferDst,
		                                  32u + 64u * 32u);
		std::memset(report->Mapped().data(), 0, report->Mapped().size());
	}
	if (guard) {
		const auto* words = reinterpret_cast<const volatile uint32_t*>(report->Mapped().data());
		const auto  count = words[0];
		for (; reported < count && reported < 64u; ++reported) {
			const volatile uint32_t* e = words + 8u + reported * 8u;
			std::fprintf(stderr, "[diag] ABSURD thread-dims dispatch #%u: threads (%u, %u, %u) read at 0x%llx, cs 0x%llx\n",
			             reported + 1u, e[2], e[3], e[4],
			             static_cast<unsigned long long>(uint64_t {e[0]} | uint64_t {e[1]} << 32u),
			             static_cast<unsigned long long>(uint64_t {e[5]} | uint64_t {e[6]} << 32u));
			std::fflush(stderr);
		}
	}
	struct {
		uint64_t threads;
		uint64_t groups;
		uint32_t size[4];
		uint64_t report;
		uint64_t tag;
	} parameters {threads_address, m_thread_dims_ring->BufferDeviceAddress() + offset,
	              {group_size[0], group_size[1], group_size[2], guard ? (1u << 26u) : 0u},
	              guard ? report->BufferDeviceAddress() : 0u, m_diag_thread_dims_tag};
	command.bindPipeline(vk::PipelineBindPoint::eCompute, m_thread_dims_pipeline);
	command.pushConstants(m_thread_dims_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(parameters), &parameters);
	command.dispatch(1, 1, 1);
	for (const auto& entry: ahead) {
		// (Each writes a slot of its own: no barrier between them.)
		const uint64_t slot = Slot * (m_thread_dims_next++ % Slots);
		parameters.threads  = entry.threads_address;
		parameters.groups   = m_thread_dims_ring->BufferDeviceAddress() + slot;
		std::copy(std::begin(entry.group_size), std::end(entry.group_size), parameters.size);
		command.pushConstants(m_thread_dims_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(parameters), &parameters);
		command.dispatch(1, 1, 1);
		if (m_counts_ahead.size() >= 1024u) m_counts_ahead.erase(m_counts_ahead.begin());
		m_counts_ahead.push_back({entry.sequence, entry.args_addr, slot, {entry.group_size[0], entry.group_size[1], entry.group_size[2]}});
	}
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	after.dstAccessMask = vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eShaderRead;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                        vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eComputeShader, {}, 1,
	                        &after, 0, nullptr, 0, nullptr);
	return offset;
}

} // namespace Libs::Graphics
