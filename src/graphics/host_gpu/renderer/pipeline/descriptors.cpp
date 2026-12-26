#include "graphics/host_gpu/renderer/pipeline/descriptors.h"

#include "common/diagSwitch.h"
#include "common/alignment.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/shader/recompiler/ir/passes/ResourceTracking.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <filesystem>
#include <chrono>
#include <atomic>
#include <bit>
#include <fmt/format.h>
#include <limits>
#include <span>
#include <vector>

namespace Libs::Graphics {

namespace {

using BindingKind = ShaderRecompiler::IR::DescriptorBindingKind;

} // namespace

vk::DescriptorType NativeDescriptorType(BindingKind kind) {
	const auto image_class = ShaderRecompiler::IR::ImageBindingResourceClass(kind);
	if (image_class == ShaderRecompiler::IR::ImageResourceClass::Sampled) {
		return vk::DescriptorType::eSampledImage;
	}
	if (image_class == ShaderRecompiler::IR::ImageResourceClass::Storage) {
		return vk::DescriptorType::eStorageImage;
	}
	switch (kind) {
		case BindingKind::Samplers: return vk::DescriptorType::eSampler;
		case BindingKind::Buffers:
		case BindingKind::Gds:
		case BindingKind::BdaPagetable:
		case BindingKind::FaultBuffer:
		case BindingKind::FlattenedSrt:
		case BindingKind::ShaderData:
		case BindingKind::SharedMemory: return vk::DescriptorType::eStorageBuffer;
		case BindingKind::Count: EXIT("invalid native descriptor binding kind");
	}
	EXIT("invalid native descriptor binding kind");
}

vk::DescriptorImageInfo MakeImageInfo(const TextureBinding& texture, uint32_t element) {
	if (!texture.image_id) {
		EXIT_IF(texture.image_view != nullptr || !texture.mip_views.empty());
		return {nullptr, nullptr, vk::ImageLayout::eGeneral};
	}
	vk::ImageView view = nullptr;
	if (texture.mip_views.empty()) {
		if (element == 0u) {
			view = texture.image_view;
		}
	} else if (element < texture.mip_views.size()) {
		view = texture.mip_views[element];
	}
	EXIT_IF(view == nullptr || texture.layout == vk::ImageLayout::eUndefined);
	return {nullptr, view, texture.layout};
}

static Prospero::ImageType TextureType(const ShaderTextureResource& descriptor) {
	const auto type = descriptor.Type();
	return type == Prospero::ImageType::kCube ? Prospero::ImageType::kColor2DArray : type;
}

// 1D textures are 2D images one texel high, so they share 2D surfaces at their address.
static Prospero::ImageType TextureBaseType(Prospero::ImageType type) {
	switch (type) {
		case Prospero::ImageType::kColor1D:
		case Prospero::ImageType::kColor1DArray:
		case Prospero::ImageType::kColor2DArray:
		case Prospero::ImageType::kColor2DMsaa:
		case Prospero::ImageType::kColor2DMsaaArray: return Prospero::ImageType::kColor2D;
		default: return type;
	}
}

static bool IsMultisampledTexture(Prospero::ImageType type) {
	return type == Prospero::ImageType::kColor2DMsaa ||
	       type == Prospero::ImageType::kColor2DMsaaArray;
}

// [diag] Program that bound a descriptor spanning sparse holes beyond 8 GB (renderCompute.cpp reports
// that dispatch's indirect arguments).
uint64_t g_diag_span_program = 0;

// [diag] last program that prepared bindings, for the reset report.
static uint64_t g_diag_last_bind_program = 0;

static vk::DescriptorBufferInfo
NativeStorageBuffer(RenderContext& context, const PreparedBindings::BufferSource& source,
                    const ShaderRecompiler::IR::BufferResource& resource, uint32_t& buffer_offset,
                    bool tracked = false) {
	buffer_offset = 0;

	const auto  address = source.address;
	const auto  size    = source.size;
	const auto& id      = source.id;
	if (address == 0 || size == 0) {
		// Null descriptors read zero and drop writes, with or without shader bounds checks.
		return {nullptr, 0, vk::WholeSize};
	}
	const auto& graphics  = context.GetGraphics();
	const auto  alignment = graphics.StorageMinAlignment();
	if (size > graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange) {
		std::fprintf(stderr,
		             "[diag] storage buffer too large: 0x%016llx size 0x%llx (program 0x%016llx, written %d formatted %d, "
		             "pc 0x%x, indirect root %u)\n",
		             static_cast<unsigned long long>(address), static_cast<unsigned long long>(size),
		             static_cast<unsigned long long>(g_diag_last_bind_program), resource.written ? 1 : 0,
		             resource.formatted ? 1 : 0, static_cast<unsigned>(resource.first_use_pc), static_cast<unsigned>(resource.indirect_root));
		std::fflush(stderr);
		EXIT("storage buffer range is unsupported\n");
	}
	{
		// [diag] KYTY_DIAG_WINDOW=1: the written buffers whose V# comes from GPU-written memory (the walker waits
		// for it today). Is their memory already in cache buffers, and marked as written on the GPU, BEFORE this
		// binding? Then a shader that took the V# from the GPU itself could write there by address.
		static const bool on = [] {
			const char* value = std::getenv("KYTY_DIAG_WINDOW");
			return value != nullptr && value[0] == '1';
		}();
		struct Watched {
			uint64_t program;
			uint32_t pc;
			uint64_t binds = 0, backed = 0, marked = 0, pages = 0, pages_missing = 0, bytes = 0, max_size = 0;
			uint64_t last_address = 0, last_size = 0, moved = 0;
			uint64_t covered = 0, covered_by = 0, covered_age = 0, cpu_pending = 0, same_as_own_last = 0;
			// The covering binding's size and where the range lies in it; and per base address of the range: does
			// the range ever grow beyond the largest one seen at that base (could the host bind that hull)?
			uint64_t cover_bytes = 0, cover_min = UINT64_MAX, cover_max = 0, cover_offset = 0;
			uint64_t hull_first = 0, hull_grew = 0, hull_grew_bytes = 0, hull_bases = 0;
		};
		// The written bindings before this one (any program), newest last: was the watched range inside a range
		// ANOTHER program bound as written shortly before (that binding uploaded what the CPU had pending there
		// and marked it)?
		struct Written {
			uint64_t begin = 0, end = 0, program = 0;
		};
		constexpr size_t       Ring = 8192;
		static std::vector<Written> ring(Ring);
		static uint64_t             ring_next = 0;
		static Watched watched[] = {{0xa19405f3da6f63beull, 644}, {0xd18adac417c5bda2ull, 1400}, {0xf733f4ddd4c445ccull, 92},
		                            {0x1877cfd510b8e088ull, 356}, {0xcb9ae72eee6f8215ull, 356}, {0x78272daf629b667cull, 320},
		                            {0xfb3ca6c727da6121ull, 184}};
		static std::unordered_map<uint64_t, uint64_t> hulls[std::size(watched)]; // base -> largest size seen
		if (on && resource.written) {
			for (auto& w: watched) {
				if (w.program != g_diag_last_bind_program || w.pc != resource.first_use_pc) continue;
				auto&    cache   = context.GetBufferCache();
				uint64_t missing = 0, count = 0;
				for (uint64_t page = address & ~uint64_t {4095}; page < address + size; page += 4096u, ++count)
					missing += cache.IsRegionRegistered(page, 4096u) ? 0u : 1u;
				w.binds++;
				w.backed += missing == 0u ? 1u : 0u;
				w.marked += cache.IsRegionGpuModified(address, size) ? 1u : 0u;
				w.pages += count;
				w.pages_missing += missing;
				w.bytes += size;
				w.max_size = std::max<uint64_t>(w.max_size, size);
				w.moved += w.last_address != address || w.last_size != size ? 1u : 0u;
				w.last_address = address;
				w.last_size    = size;
				w.cpu_pending += cache.IsRegionCpuModified(address, size) ? 1u : 0u;
				for (uint64_t back = 1; back <= Ring && back <= ring_next; ++back) {
					const auto& earlier = ring[(ring_next - back) % Ring];
					if (earlier.program == w.program || earlier.begin > address || earlier.end < address + size) continue;
					w.covered++;
					w.covered_by = earlier.program;
					w.covered_age += back;
					w.cover_bytes += earlier.end - earlier.begin;
					w.cover_min = std::min(w.cover_min, earlier.end - earlier.begin);
					w.cover_max = std::max(w.cover_max, earlier.end - earlier.begin);
					w.cover_offset += address - earlier.begin;
					break;
				}
				auto& hull = hulls[&w - watched];
				if (hull.size() > (size_t {1} << 18u)) hull.clear();
				if (const auto [seen, fresh] = hull.try_emplace(address, size); fresh) {
					w.hull_first++;
				} else if (size > seen->second) {
					w.hull_grew++;
					w.hull_grew_bytes += size - seen->second;
					seen->second = size;
				}
				w.hull_bases = hull.size();
			}
			ring[ring_next++ % Ring] = {address, address + size, g_diag_last_bind_program};
			static auto last = std::chrono::steady_clock::now();
			if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
				last = now;
				for (auto& w: watched) {
					if (w.binds == 0u) continue;
					std::fprintf(stderr, "[diag] window 2s: 0x%016llx pc %u: %llu bindings, %llu with every page already in a cache "
					             "buffer (%llu of %llu pages missing), %llu already marked GPU-written; %llu bytes on average, "
					             "largest %llu; last 0x%llx + 0x%llx; differs from the binding before %llu times; inside a range "
					             "another program bound as written before: %llu (last by 0x%016llx, %llu written bindings back on "
					             "average); with CPU changes pending in the range: %llu\n",
					             (unsigned long long)w.program, w.pc, (unsigned long long)w.binds, (unsigned long long)w.backed,
					             (unsigned long long)w.pages_missing, (unsigned long long)w.pages, (unsigned long long)w.marked,
					             (unsigned long long)(w.bytes / w.binds), (unsigned long long)w.max_size,
					             (unsigned long long)w.last_address, (unsigned long long)w.last_size, (unsigned long long)w.moved,
					             (unsigned long long)w.covered, (unsigned long long)w.covered_by,
					             (unsigned long long)(w.covered != 0u ? w.covered_age / w.covered : 0u), (unsigned long long)w.cpu_pending);
					std::fprintf(stderr, "[diag] window cover 2s: 0x%016llx pc %u: covering binding %llu bytes on average (%llu .. %llu), "
					             "the range begins %llu bytes into it on average; per base address (%llu bases known): %llu first "
					             "sights, %llu times larger than ever seen at that base (by %llu bytes on average)\n",
					             (unsigned long long)w.program, w.pc,
					             (unsigned long long)(w.covered != 0u ? w.cover_bytes / w.covered : 0u),
					             (unsigned long long)(w.covered != 0u ? w.cover_min : 0u), (unsigned long long)w.cover_max,
					             (unsigned long long)(w.covered != 0u ? w.cover_offset / w.covered : 0u),
					             (unsigned long long)w.hull_bases, (unsigned long long)w.hull_first, (unsigned long long)w.hull_grew,
					             (unsigned long long)(w.hull_grew != 0u ? w.hull_grew_bytes / w.hull_grew : 0u));
					const auto program = w.program;
					const auto pc      = w.pc;
					w                  = {program, pc};
				}
				std::fflush(stderr);
			}
		}
	}
	// A buffer the shader writes by address while a load that forms its V# does not wait (file
	// C:/Dev/kyty_window_nowait_on): the size is the one the GPU had about a frame ago. The host binds and marks
	// the largest range seen at this base, so a count that goes up and down stays inside it.
	const uint64_t marked_size = size;
	auto [buffer, offset] = context.GetBufferCache().ObtainBuffer(
	    address, marked_size, resource.written,
	    resource.formatted || (resource.read && Config::SyncRawImageBuffersEnabled()), id, tracked);
	const auto aligned_offset = Common::AlignDown(offset, alignment);
	const auto adjustment     = offset - aligned_offset;
	const auto max_range      = graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange;
	if (adjustment >= 256 || size > max_range - adjustment) {
		EXIT("storage buffer offset adjustment is unsupported\n");
	}
	buffer_offset = static_cast<uint32_t>(adjustment);
	const vk::DescriptorBufferInfo result {buffer->Handle(), aligned_offset, size + adjustment};
	if (resource.written) {
		static const bool notex = [] {
			const char* value = std::getenv("KYTY_WINDOW_NOTEX");
			return value != nullptr && value[0] == '1';
		}();
		if (!(notex && source.bound)) context.GetTextureCache().InvalidateMemoryFromGPU(address, marked_size);
	}
	return result;
}

// Reserved and unsupported T# fields must be zero; perf_mod only scales sampler state and the
// mip-stats counter only counts sampling.
static bool IsCanonicalTextureEncoding(const ShaderTextureResource& descriptor, bool r128) {
	constexpr uint32_t field1_reserved_mask = 1u << 29u;
	constexpr uint32_t field2_reserved_mask = 0xf0003000u;
	const uint32_t     field3_expected = descriptor.DstSelXYZW() |
	                                     (static_cast<uint32_t>(descriptor.BaseLevel()) << 12u) |
	                                     (static_cast<uint32_t>(descriptor.LastLevel()) << 16u) |
	                                     (static_cast<uint32_t>(descriptor.TileMode()) << 20u) |
	                                     (static_cast<uint32_t>(descriptor.Type()) << 28u);
	const uint32_t     field4_expected = descriptor.Depth() | (descriptor.BaseArray5() << 16u);
	const uint32_t     field5_expected = (static_cast<uint32_t>(descriptor.PerfMod5()) << 20u) |
	                                     (uint32_t {descriptor.MipStatsCntEn()} << 25u) |
	                                     (static_cast<uint32_t>(descriptor.MaxMip()) << 4u);
	if ((descriptor.fields[1] & field1_reserved_mask) != 0 ||
	    (descriptor.fields[2] & field2_reserved_mask) != 0 || descriptor.fields[3] != field3_expected) {
		return false;
	}
	if (r128) {
		return descriptor.fields[4] == 0 && descriptor.fields[5] == 0 && descriptor.fields[6] == 0 &&
		       descriptor.fields[7] == 0;
	}
	return descriptor.fields[4] == field4_expected && descriptor.fields[5] == field5_expected;
}

bool IsSupportedDepthTextureEncoding(const ShaderTextureResource& descriptor, bool r128) {
	if (!IsCanonicalTextureEncoding(descriptor, r128)) {
		return false;
	}
	if (r128) {
		return true;
	}
	if (descriptor.MsaaDepth() && !IsMultisampledTexture(descriptor.Type())) {
		return false;
	}
	// Bits 0-7 name the mip-stats counter. A clear COMPRESSION_EN disables the metadata and its
	// settings.
	const auto         metadata_control = descriptor.fields[6] & 0x00ffff00u;
	constexpr uint32_t pipe_aligned     = 1u << 19u;
	if (!descriptor.MetaCompress()) {
		return true;
	}
	constexpr uint32_t htile_control = pipe_aligned | 1u << 21u;
	const uint32_t expected_control  = htile_control | (descriptor.MsaaDepth() ? (1u << 10u) : 0u);
	const auto     metadata_addr     = descriptor.MetaAddr() << 8u;
	return metadata_control == expected_control && GuestRange {metadata_addr, 1}.Valid() &&
	       (metadata_addr & 0x7fffu) == 0 &&
	       descriptor.TileMode() == Prospero::TileMode::kDepth;
}

static void ValidateSampledDepthBinding(const ShaderRecompiler::IR::ImageResource& resource,
                                        const ShaderTextureResource& descriptor, const Image& image,
                                        vk::Format view_format, uint64_t size) {
	const bool resource_ok = IsSupportedSampledDepthResource(resource);
	// Comparison sampling changes the host format, not the guest metadata encoding.
	const bool encoding_ok = descriptor.TileMode() != Prospero::TileMode::kDepth ||
	                         IsSupportedDepthTextureEncoding(descriptor, resource.r128);
	const bool view_ok =
	    IsSupportedSampledDepthView(image.info.pixel_format, view_format, descriptor.DstSelXYZW());
	if (resource_ok && encoding_ok && view_ok) {
		return;
	}
	const auto descriptor_pitch =
	    TileGetTexturePitch(descriptor.Format(), static_cast<uint32_t>(descriptor.Width5()) + 1u,
	                        descriptor.TileMode());
	EXIT("unsupported sampled depth image: resource=%d encoding=%d view=%d "
	     "class=%u numeric=%u dimension=%u mip_mode=%u read=%d written=%d atomic=%d compare=%d "
	     "guest_format=%u swizzle=0x%03x image_format=%d view_format=%d image_layers=%u "
	     "descriptor_type=%u base_array=%u depth=%u descriptor_pitch=%u target_pitch=%u "
	     "addr=0x%016" PRIx64 " size=0x%016" PRIx64
	     " dwords=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
	     resource_ok, encoding_ok, view_ok,
	     static_cast<uint32_t>(resource.resource_class),
	     static_cast<uint32_t>(resource.numeric_class), static_cast<uint32_t>(resource.dimension),
	     static_cast<uint32_t>(resource.mip_mode), resource.read, resource.written, resource.atomic,
	     resource.depth_compare, static_cast<uint32_t>(descriptor.Format()),
	     descriptor.DstSelXYZW(), static_cast<int>(image.info.pixel_format),
	     static_cast<int>(view_format), image.info.resources.layers,
	     static_cast<uint32_t>(descriptor.Type()), descriptor.BaseArray5(), descriptor.Depth(),
	     descriptor_pitch, image.info.pitch, descriptor.Base40(), size, descriptor.fields[0],
	     descriptor.fields[1], descriptor.fields[2], descriptor.fields[3], descriptor.fields[4],
	     descriptor.fields[5], descriptor.fields[6], descriptor.fields[7]);
}

static bool IsSupportedStorageTextureDescriptor(const ShaderRecompiler::IR::ImageResource& resource,
                                                const ShaderTextureResource& descriptor) {
	const auto tile              = descriptor.TileMode();
	const bool is_color_1d       = descriptor.Type() == Prospero::ImageType::kColor1D;
	const bool is_color_1d_array = descriptor.Type() == Prospero::ImageType::kColor1DArray;
	const bool valid_1d_slice =
	    (is_color_1d && descriptor.Depth() == 0 && descriptor.BaseArray5() == 0) ||
	    (is_color_1d_array && descriptor.BaseArray5() <= descriptor.Depth());
	const bool is_1d = resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim1D &&
	                   descriptor.Height5() == 0 && valid_1d_slice;
	const bool is_1d_array =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim1DArray &&
	    is_color_1d_array && descriptor.Height5() == 0 &&
	    descriptor.BaseArray5() <= descriptor.Depth();
	const bool is_color_2d       = descriptor.Type() == Prospero::ImageType::kColor2D;
	const bool is_color_2d_array = descriptor.Type() == Prospero::ImageType::kColor2DArray;
	const bool valid_2d_slice =
	    (is_color_2d && descriptor.Depth() == 0 && descriptor.BaseArray5() == 0) ||
	    (is_color_2d_array && descriptor.BaseArray5() <= descriptor.Depth());
	const bool is_2d =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim2D && valid_2d_slice;
	// Storage cube coordinates address individual faces, including partial cube views.
	const bool is_cube = resource.cube && descriptor.Type() == Prospero::ImageType::kCube &&
	                     descriptor.Width5() == descriptor.Height5() &&
	                     descriptor.BaseArray5() <= descriptor.Depth();
	const bool is_2d_array =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim2DArray &&
	    ((!resource.cube && is_color_2d_array && descriptor.BaseArray5() <= descriptor.Depth()) ||
	     is_cube);
	const bool is_3d = resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim3D &&
	                   descriptor.Type() == Prospero::ImageType::kColor3D &&
	                   descriptor.BaseArray5() == 0;
	const bool is_2d_msaa =
	    resource.dimension == ShaderRecompiler::Decoder::ImageDimension::Dim2DMsaa &&
	    descriptor.Type() == Prospero::ImageType::kColor2DMsaa && descriptor.Depth() == 0 &&
	    descriptor.BaseArray5() == 0;
	TileTextureBlockLayout tile_layout {};
	bool                   supported_tile = false;
	switch (tile) {
		case Prospero::TileMode::kLinear: supported_tile = true; break;
		case Prospero::TileMode::kDepth:
			supported_tile =
			    !resource.read && !Prospero::IsFmaskTextureFormat(descriptor.Format()) &&
			    (is_2d || is_2d_array) &&
			    TileGetTextureBlockLayout(descriptor.Format(), tile, false, tile_layout);
			break;
		case Prospero::TileMode::kStandard256B:
			supported_tile =
			    (is_2d || is_2d_array) &&
			    TileGetTextureBlockLayout(descriptor.Format(), tile, false, tile_layout);
			break;
		case Prospero::TileMode::kStandard4KB:
		case Prospero::TileMode::kStandard64KB:
			supported_tile =
			    TileGetTextureBlockLayout(descriptor.Format(), tile, is_3d, tile_layout);
			break;
		case Prospero::TileMode::kRenderTarget:
			supported_tile =
			    TileGetTextureBlockLayout(descriptor.Format(), tile, false, tile_layout);
			break;
		default: break;
	}
	const auto swizzle = descriptor.DstSelXYZW();
	const bool supported_swizzle =
	    IsValidImageSwizzle(swizzle) &&
	    (swizzle == DstSel(4, 5, 6, 7) || !resource.read || resource.atomic);
	// A 4.8 fixed-point MIN_LOD at or below BASE_LEVEL clamps no level of the view. MIN_LOD only
	// clamps reads, so a write-only storage texture may carry any.
	return (is_1d || is_1d_array || is_2d || is_2d_array || is_3d || is_2d_msaa) &&
	       supported_tile && descriptor.BaseLevel() <= descriptor.LastLevel() &&
	       (!resource.read || descriptor.MinLod() <= descriptor.BaseLevel() * 256u) && supported_swizzle &&
	       descriptor.BCSwizzle() == 0 && !descriptor.MsaaDepth();
}

void ValidateStorageTexture(const ShaderRecompiler::IR::ImageResource& resource,
                            const ShaderTextureResource& descriptor, uint64_t size) {
	const auto format        = descriptor.Format();
	const bool resource_ok   = IsSupportedStorageImageResource(resource);
	const bool descriptor_ok = IsSupportedStorageTextureDescriptor(resource, descriptor);
	const bool encoding_ok   = IsCanonicalTextureEncoding(descriptor, resource.r128);
	const bool uint_resource    = resource.numeric_class == Prospero::TextureNumericClass::Uint;
	const bool raw_sint_storage = uint_resource &&
	    ShaderRecompiler::IR::RawSignedStorageFormat(resource, format) != Prospero::BufferFormat::kInvalid;
	const auto numeric_class =
	    Prospero::SampledTextureNumericClass(Prospero::RemapTextureFormat(format));
	const bool format_ok = resource.atomic
	    ? ShaderRecompiler::IR::IsSupportedAtomicImageFormat(format, resource.atomic64)
	    : raw_sint_storage || (numeric_class != Prospero::TextureNumericClass::Unsupported &&
	                           numeric_class != Prospero::TextureNumericClass::Sint &&
	                           uint_resource == (numeric_class == Prospero::TextureNumericClass::Uint));
	if (resource_ok && descriptor_ok && encoding_ok && format_ok && size != 0) {
		return;
	}
	EXIT("unsupported storage texture: resource=%d descriptor=%d encoding=%d format=%d "
	     "class=%u numeric=%u dimension=%u mip_mode=%u atomic=%d compare=%d "
	     "base_level=%u last_level=%u max_mip=%u min_lod=%u base_array=%u bc=%u msaa=%d "
	     "depth_tile_bpe=%u swizzle_ok=%d "
	     "addr=0x%016" PRIx64 " size=0x%016" PRIx64
	     " extent=%ux%ux%u type=%u format=%u tile=%u swizzle=0x%03x read=%d written=%d "
	     "dwords=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
	     resource_ok, descriptor_ok, encoding_ok, format_ok,
	     static_cast<uint32_t>(resource.resource_class),
	     static_cast<uint32_t>(resource.numeric_class), static_cast<uint32_t>(resource.dimension),
	     static_cast<uint32_t>(resource.mip_mode), resource.atomic, resource.depth_compare,
	     descriptor.BaseLevel(), descriptor.LastLevel(), descriptor.MaxMip(), descriptor.MinLod(),
	     descriptor.BaseArray5(), descriptor.BCSwizzle(), descriptor.MsaaDepth(),
	     Prospero::RenderTargetBytesPerElement(format),
	     IsValidImageSwizzle(descriptor.DstSelXYZW()), descriptor.Base40(), size,
	     static_cast<uint32_t>(descriptor.Width5()) + 1u,
	     static_cast<uint32_t>(descriptor.Height5()) + 1u,
	     static_cast<uint32_t>(descriptor.Depth()) + 1u, static_cast<uint32_t>(descriptor.Type()),
	     static_cast<uint32_t>(format), static_cast<uint32_t>(descriptor.TileMode()),
	     descriptor.DstSelXYZW(), resource.read, resource.written, descriptor.fields[0],
	     descriptor.fields[1], descriptor.fields[2], descriptor.fields[3], descriptor.fields[4],
	     descriptor.fields[5], descriptor.fields[6], descriptor.fields[7]);
}

// sRGB views decode before filtering; a sampler that skips degamma reads through a UNorm view.
static vk::Format SampledViewFormat(const GraphicContext& graphics, Prospero::BufferFormat format,
                                    vk::Format pixel_format, bool skip_degamma) {
	if (skip_degamma) return SrgbUnormViewFormat(pixel_format);
	switch (format) {
		case Prospero::BufferFormat::k8Srgb:
			return graphics.r8_srgb_views ? vk::Format::eR8Srgb : pixel_format;
		case Prospero::BufferFormat::k8_8Srgb:
			return graphics.r8g8_srgb_views ? vk::Format::eR8G8Srgb : pixel_format;
		default: return pixel_format;
	}
}

// Atomics and raw signed stores use unsigned integer views; sRGB images store through UNorm.
static vk::Format StorageViewFormat(const ShaderRecompiler::IR::ImageResource& resource,
                                    Prospero::BufferFormat format, vk::Format pixel_format) {
	if (resource.atomic64) return vk::Format::eR64Uint;
	if (resource.atomic) return vk::Format::eR32Uint;
	const auto raw_sint_format = ShaderRecompiler::IR::RawSignedStorageFormat(resource, format);
	if (raw_sint_format != Prospero::BufferFormat::kInvalid) return VulkanFormat(raw_sint_format);
	return SrgbUnormViewFormat(pixel_format);
}

static ImageViewInfo TextureViewInfo(const ShaderRecompiler::IR::ImageResource& resource,
                                     const ShaderTextureResource& descriptor, vk::Format format,
                                     const SurfaceFormatInfo& surface_format, bool storage,
                                     uint32_t view_levels, uint32_t image_layers) {
	ImageViewInfo view {};
	view.format      = format;
	view.aspect      = vk::ImageAspectFlagBits::eColor;
	view.base_level  = descriptor.BaseLevel();
	view.level_count = view_levels;
	if (descriptor.MinLod() > descriptor.LastLevel() * 256u) {
		EXIT("texture minimum LOD exceeds last mip level: min_lod=%u last_level=%u\n",
		     descriptor.MinLod(), descriptor.LastLevel());
	}
	const auto base_lod = view.base_level * 256u;
	// MIN_LOD clamps sampling; on a Vulkan storage view it would also clamp loads and stores.
	if (!storage && descriptor.MinLod() > base_lod) {
		view.min_lod = descriptor.MinLod() - base_lod;
	}
	view.usage = storage ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlagBits::eSampled;
	view.mapping =
	    storage || resource.conversion_format != Prospero::BufferFormat::kInvalid
	        ? vk::ComponentMapping {}
	        : TextureGetComponentMapping(descriptor.DstSelXYZW(), surface_format.host_to_storage);
	switch (resource.dimension) {
		case ShaderRecompiler::Decoder::ImageDimension::Dim3D:
			view.type        = vk::ImageViewType::e3D;
			view.base_layer  = 0;
			view.layer_count = 1;
			break;
		case ShaderRecompiler::Decoder::ImageDimension::Dim1DArray:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2DArray:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2DMsaaArray:
			view.type       = vk::ImageViewType::e2DArray;
			view.base_layer = descriptor.BaseArray5();
			if (view.base_layer >= image_layers) {
				EXIT("texture array base layer is out of bounds\n");
			}
			view.layer_count = image_layers - view.base_layer;
			break;
		case ShaderRecompiler::Decoder::ImageDimension::Dim1D:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2D:
		case ShaderRecompiler::Decoder::ImageDimension::Dim2DMsaa:
			view.type       = vk::ImageViewType::e2D;
			view.base_layer = descriptor.BaseArray5();
			if (view.base_layer >= image_layers) {
				EXIT("texture base layer is out of bounds\n");
			}
			view.layer_count = 1;
			break;
		default: EXIT("unsupported texture view dimension\n");
	}
	return view;
}

static bool ResolveTextureMipView(ImageInfo& info, uint32_t physical_levels, bool metadata,
                                  uint32_t view_levels, uint32_t& base_level) {
	if (!info.IsTiled()) {
		return false;
	}
	ImageInfo physical = info;
	// A view entirely past MAX_MIP addresses its own chain starting at its base mip (PPSA02110
	// compresses mip 1 through a T# that declares one level).
	if (base_level >= physical_levels) {
		const auto mip  = info.MipExtent(base_level);
		physical.extent = {mip.width, mip.height, info.IsVolume() ? mip.depth : 1u};
		physical_levels = view_levels;
	}
	physical.resources.levels = physical_levels;
	physical.UpdateSize();
	info.UpdateSize();
	const auto same_mip = [&](uint32_t target, uint32_t source) {
		return physical.mip_layout[target] == info.mip_layout[source] &&
		       physical.MipExtent(target) == info.MipExtent(source);
	};
	if (physical.first_tail_level == info.first_tail_level &&
	    physical.tiled_slice_stride == info.tiled_slice_stride &&
	    physical.data.size == info.data.size) {
		bool matches = true;
		for (uint32_t level = 0; level < physical_levels; ++level) {
			matches &= same_mip(level, level);
		}
		if (matches) {
			return true;
		}
	}
	if (metadata ||
	    (info.TransferLayers() > 1 && physical.tiled_slice_stride != info.tiled_slice_stride)) {
		return false;
	}
	// T# addresses the last mip. A view can select the same stored subresources
	// with different mip indices; inaccessible mips need no host representation.
	for (uint32_t base = 0; base + view_levels <= physical_levels; ++base) {
		bool matches = true;
		for (uint32_t i = 0; i < view_levels; ++i) {
			const auto source = base_level + i;
			const auto target = base + i;
			if (!same_mip(target, source) ||
			    (target >= physical.first_tail_level) != (source >= info.first_tail_level)) {
				matches = false;
				break;
			}
		}
		if (matches) {
			info       = std::move(physical);
			base_level = base;
			return true;
		}
	}
	return false;
}

TextureBinding RenderExecutor::ResolveTexture(const ShaderRecompiler::IR::ImageResource&   resource,
                                              const ShaderRecompiler::IR::DescriptorValue& value) {
	if (resource.atomic64 && !m_context.GetGraphics().shader_image_int64_atomics_enabled) {
		EXIT("64-bit image atomics require shaderImageInt64Atomics\n");
	}
	auto descriptor = DecodeNativeDescriptor<ShaderTextureResource>(value);
	const bool storage = resource.written;
	if (storage) {
		ValidateStorageImageResource(resource);
	}

	auto& texture_cache = m_context.GetTextureCache();
	if (descriptor.IsNull() || ShaderRecompiler::IR::DropsAtomicUpdates(resource, descriptor.Format())) {
		return {.layout = vk::ImageLayout::eGeneral};
	}
	// Image heap resolves do not follow the draws that sample them and storage access is not
	// sampling: neither reports samples.
	if (m_lod_stats && descriptor.MipStatsCntEn() && !resource.heap && !storage) {
		auto&         counter = m_mip_stats[descriptor.MipStatsCntId()];
		const uint8_t base    = descriptor.BaseLevel();
		counter.finest_level  = std::min(counter.finest_level, base);
		if (descriptor.MinLod() > base << 8u) {
			counter.clamped = true;
		} else {
			counter.unclamped = true;
		}
	}

	const auto address         = descriptor.Base40();
	const auto width           = static_cast<uint32_t>(descriptor.Width5()) + 1u;
	const auto height          = static_cast<uint32_t>(descriptor.Height5()) + 1u;
	const auto base_level      = descriptor.BaseLevel();
	const auto last_level      = descriptor.LastLevel();
	const auto type            = TextureType(descriptor);
	const bool multisampled    = IsMultisampledTexture(type);
	const auto max_mip         = resource.r128 ? last_level : descriptor.MaxMip();
	const auto physical_levels = multisampled ? 1u : static_cast<uint32_t>(max_mip) + 1u;
	// IMAGE_STORE addresses BASE_LEVEL; only IMAGE_STORE_MIP selects other view mips.
	const bool single_storage_mip =
	    storage && resource.mip_mode != ShaderRecompiler::IR::ImageMipMode::Dynamic;
	auto view_levels = multisampled || single_storage_mip
	                       ? 1u
	                       : static_cast<uint32_t>(last_level - base_level) + 1u;
	auto levels =
	    multisampled ? 1u : std::max(physical_levels, base_level + view_levels);
	const auto tile       = descriptor.TileMode();
	const bool depth_tile = tile == Prospero::TileMode::kDepth;
	const bool msaa_tile  = depth_tile || tile == Prospero::TileMode::kRenderTarget;
	const bool msaa_array = type == Prospero::ImageType::kColor2DMsaaArray;
	if ((!multisampled && base_level > last_level) ||
	    (multisampled &&
	     (base_level != 0 || last_level == 0 || last_level > 3 || max_mip != last_level ||
	      !msaa_tile || (descriptor.MsaaDepth() && !depth_tile) ||
	      (!msaa_array && (descriptor.Depth() != 0 || descriptor.BaseArray5() != 0))))) {
		EXIT("unsupported texture mip view: base=%u last=%u levels=%u max=%u type=%u tile=%u "
		     "class=%u numeric=%u dimension=%u mip_mode=%u read=%d written=%d "
		     "dwords=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
		     base_level, last_level, levels, descriptor.MaxMip(),
		     static_cast<uint32_t>(descriptor.Type()), static_cast<uint32_t>(tile),
		     static_cast<uint32_t>(resource.resource_class),
		     static_cast<uint32_t>(resource.numeric_class),
		     static_cast<uint32_t>(resource.dimension), static_cast<uint32_t>(resource.mip_mode),
		     resource.read, resource.written, descriptor.fields[0], descriptor.fields[1],
		     descriptor.fields[2], descriptor.fields[3], descriptor.fields[4], descriptor.fields[5],
		     descriptor.fields[6], descriptor.fields[7]);
	}
	const auto samples = multisampled ? 1u << last_level : 1u;
	const auto depth          = static_cast<uint32_t>(descriptor.Depth()) + 1u;
	const auto format         = ShaderRecompiler::IR::ReadsDepthBits(resource)
	                                ? Prospero::BufferFormat::k16UNorm
	                                : descriptor.Format();
	const auto surface_format = TextureGetSurfaceFormatInfo(format);
	const bool sampled_numeric_class =
	    storage || resource.numeric_class ==
	                   Prospero::SampledTextureNumericClass(Prospero::RemapTextureFormat(format));
	if (!storage && resource.resource_class == ShaderRecompiler::IR::ImageResourceClass::Sampled &&
	    !sampled_numeric_class) {
		EXIT("sampled image numeric class mismatch: numeric=%u format=%u addr=0x%016" PRIx64 "\n",
		     static_cast<uint32_t>(resource.numeric_class), static_cast<uint32_t>(format), address);
	}

	const bool    volume       = type == Prospero::ImageType::kColor3D;
	const bool    layered      = type == Prospero::ImageType::kColor1DArray ||
	                             type == Prospero::ImageType::kColor2DArray ||
	                             type == Prospero::ImageType::kColor2DMsaaArray;
	auto          image_layers = layered ? depth : 1u;
	// A cube holds six faces even when DEPTH, its last face slice, ends before them (Teardown's
	// sky cube has DEPTH 0).
	if (descriptor.Type() == Prospero::ImageType::kCube) {
		image_layers = std::max(image_layers, 6u);
	}
	auto          view_base    = static_cast<uint32_t>(base_level);
	const auto pixel_format = SampledDepthCompareFormat(format, resource.depth_compare).value_or(surface_format.vk_format);
	const auto view_format =
	    storage ? StorageViewFormat(resource, format, pixel_format) : pixel_format;
	const auto              block_bytes = Prospero::BlockCompressedBytesPerBlock(format);
	TextureCache::ImageDesc desc {};
	desc.info.data         = {address, 0};
	desc.info.pixel_format = pixel_format;
	desc.info.guest_format = format;
	desc.info.type         = TextureBaseType(type);
	desc.info.extent       = {width, height, volume ? depth : 1u};
	desc.info.resources    = {levels, image_layers};
	desc.info.bytes_per_block =
	    block_bytes != 0 ? block_bytes : Prospero::NumBytesPerElement(format);
	desc.info.samples   = samples;
	desc.info.tile_mode = tile;
	if (!resource.r128 && descriptor.MetaCompress() && tile != Prospero::TileMode::kDepth) {
		desc.info.metadata.kind = ImageMetadataKind::Dcc;
	}
	if (levels > physical_levels) {
		if (!ResolveTextureMipView(desc.info, physical_levels,
		                           !resource.r128 && descriptor.MetaCompress(), view_levels,
		                           view_base)) {
			// The layout stores no mip past MAX_MIP here, so a view starting in the chain ends at
			// MAX_MIP; dynamic-mip shaders still count mips up to LAST_LEVEL.
			if (base_level >= physical_levels ||
			    resource.mip_mode == ShaderRecompiler::IR::ImageMipMode::Dynamic) {
				EXIT("unsupported texture mip view changes physical layout: base=%u last=%u "
				     "max=%u extent=%ux%ux%u tile=%u\n",
				     base_level, last_level, max_mip, width, height, depth,
				     static_cast<uint32_t>(tile));
			}
			view_levels                = physical_levels - base_level;
			desc.info.resources.levels = physical_levels;
			desc.info.data.size        = 0;
			desc.info.UpdateSize();
		}
	} else {
		desc.info.UpdateSize();
	}
	// Image heaps keep the descriptors of unmapped textures, which PS5 never samples, whatever
	// their layout.
	// PS5 (Marvel's Wolverine): a streamed texture stores its levels from the smallest up and maps the
	// memory of the detailed ones as they arrive; MIN_LOD keeps samples off the levels that are not there
	// yet. The levels whose memory is mapped have the layout of the same texture without its first
	// levels: that image is sampled. (Held null, such a texture reads black: skin, faces, cloth masks.)
	// KYTY_HEAP_PARTIAL=0 restores the null image; KYTY_DIAG_HEAP_PARTIAL=1 lists these textures.
	uint32_t dropped_levels = 0;
	if (resource.heap && !m_context.IsMapped(address, desc.info.data.size)) {
		static const bool partial = [] {
			const char* value = std::getenv("KYTY_HEAP_PARTIAL");
			return value == nullptr || value[0] != '0';
		}();
		static const bool diag = [] {
			const char* value = std::getenv("KYTY_DIAG_HEAP_PARTIAL");
			return value != nullptr && value[0] == '1';
		}();
		const auto full_size = desc.info.data.size;
		if (!storage && !multisampled && !volume && image_layers == 1u && levels == physical_levels && levels > 1u &&
		    desc.info.metadata.kind == ImageMetadataKind::None && m_context.IsMapped(address, 4096u)) {
			for (uint32_t drop = 1; drop < levels && dropped_levels == 0u; ++drop) {
				if (static_cast<uint32_t>(last_level) < drop) break;
				auto       part   = desc.info;
				const auto extent = desc.info.MipExtent(drop);
				part.extent           = {extent.width, extent.height, 1u};
				part.resources.levels = levels - drop;
				part.pitch            = 0;
				part.data.size        = 0;
				part.UpdateSize();
				bool same = part.data.size < full_size;
				for (uint32_t level = 0; same && level < part.resources.levels; ++level) {
					same = part.mip_layout[level].offset == desc.info.mip_layout[level + drop].offset &&
					       part.mip_layout[level].size == desc.info.mip_layout[level + drop].size;
				}
				if (!same) break;
				if (m_context.IsMapped(address, part.data.size)) {
					if (partial) desc.info = part;
					dropped_levels = drop;
				}
			}
		}
		if (diag) {
			// [diag] each partly mapped heap texture once per set of mapped levels
			static std::vector<uint64_t> shown;
			const auto key = address ^ (static_cast<uint64_t>(dropped_levels) << 56u) ^ (static_cast<uint64_t>(descriptor.MinLod()) << 44u);
			if (m_context.IsMapped(address, 4096u) && shown.size() < 4000u && std::ranges::find(shown, key) == shown.end()) {
				shown.push_back(key);
				std::fprintf(stderr, "[heappartial] 0x%llx+0x%llx %ux%u levels %u layers %u format %u min lod %u: memory mapped for the levels from "
				             "%u on (0 = none found)%s\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(full_size),
				             width, height, levels, image_layers, static_cast<unsigned>(format), descriptor.MinLod(), dropped_levels,
				             dropped_levels != 0u && partial ? " -> sampled" : "");
			}
		}
		if (dropped_levels == 0u || !partial) {
			return {.layout = vk::ImageLayout::eGeneral};
		}
	}
	const auto alignment = desc.info.DataAlignment();
	EXIT_NOT_IMPLEMENTED(desc.info.data.size == 0 || alignment == 0 ||
	                     (address & (static_cast<uint64_t>(alignment) - 1u)) != 0);
	if (storage) {
		ValidateStorageTexture(resource, descriptor, desc.info.data.size);
	}
	if (!resource.r128 && descriptor.MetaCompress() && tile != Prospero::TileMode::kDepth) {
		TileSizeAlign metadata_size {};
		(void)TileGetDccSize(width, height, volume ? depth : image_layers,
		                     desc.info.bytes_per_block, physical_levels, tile, metadata_size,
		                     std::countr_zero(samples));
		desc.info.metadata.range         = {descriptor.MetaAddr() << 8u, metadata_size.size};
		desc.info.metadata.dcc_alpha_msb = descriptor.DccAlphaPos();
	}
	desc.view_info = TextureViewInfo(resource, descriptor, view_format, surface_format, storage,
	                                 view_levels, desc.info.resources.layers);
	desc.view_info.base_level = view_base;
	if (dropped_levels != 0u) {
		// The view starts at its first level that is there; its clamp is counted from that level.
		const auto first   = std::max<uint32_t>(base_level, dropped_levels);
		const auto skipped = first - base_level;
		desc.view_info.base_level  = first - dropped_levels;
		desc.view_info.level_count = static_cast<uint32_t>(last_level) - first + 1u;
		desc.view_info.min_lod     = desc.view_info.min_lod > skipped * 256u ? desc.view_info.min_lod - skipped * 256u : 0u;
	}
	desc.type = storage ? TextureCache::BindingType::Storage : TextureCache::BindingType::Texture;
	desc.heap = resource.heap;

	auto id = texture_cache.FindImage(desc);
	if (!id) {
		// Another extent at the address holds it; the heap retries once an image is created.
		return {.desc = std::move(desc), .layout = vk::ImageLayout::eGeneral};
	}
	auto*      image               = &texture_cache.GetImage(id);
	const bool stencil_association = static_cast<bool>(image->depth_id);
	if (stencil_association) {
		id    = image->depth_id;
		image = &texture_cache.GetImage(id);
	} else if (image->info.IsDepth()) {
		if (storage) {
			EXIT("depth target cannot be bound as a storage image\n");
		}
		ValidateSampledDepthBinding(resource, descriptor, *image, pixel_format,
		                            desc.info.data.size);
	} else if (storage) {
		ValidateStorageColorView(image->info.pixel_format, view_format, descriptor.DstSelXYZW());
	} else {
		// Set after FindImage, whose metadata clears need the attachment-capable format.
		desc.view_info.format = SampledViewFormat(m_context.GetGraphics(), format, pixel_format,
		                                          resource.skip_degamma);
		(void)SelectSampledColorView(image->info.pixel_format, desc.view_info.format,
		                             descriptor.DstSelXYZW());
	}
	return {id, nullptr, std::move(desc)};
}

// The file C:/Dev/kyty_samplermemo_off resolves every sampler of every binding again (A/B at run time).
static bool SamplerMemoEnabled() {
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_samplermemo_off");
	}
	return !off;
}

static vk::Sampler NativeSampler(RenderContext&                       context,
                                 const ShaderRecompiler::IR::CompiledShaderInfo& program,
                                 uint32_t index,
                                 const ShaderRecompiler::IR::DescriptorValue& value) {
	auto        descriptor = DecodeNativeDescriptor<ShaderSamplerResource>(value);
	const auto& sampler = program.info.samplers[index];
	if (!sampler.depth_compare) {
		descriptor.fields[0] &= ~(0x7u << 12u);
	}
	if (sampler.force_point_filtering) {
		descriptor.SetPointFiltering();
	}
	return context.GetSamplerCache().GetSampler(descriptor, sampler.integer_border);
}

static vk::DescriptorBufferInfo NativeUpload(RenderContext&            context,
                                             std::span<const uint32_t> data) {
	EXIT_IF(data.empty());
	auto&      buffer = context.GetBufferCache().GetUtilityBuffer(MemoryUsage::Stream);
	const auto offset = buffer.Copy(data.data(), data.size_bytes(), 256);
	return {buffer.Handle(), offset, data.size_bytes()};
}


// [diag] A short native stack (offsets from the executable's base) once unreset binds pile up.
static void DiagBindStack(size_t bound) {
	if (bound != 1000u && bound != 2000u && bound != 4000u && bound != 8000u) return;
	void*      frames[12] {};
	const auto count = CaptureStackBackTrace(1, 12, frames, nullptr);
	const auto base  = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
	std::string text;
	for (USHORT i = 0; i < count; ++i) text += fmt::format(" +0x{:x}", reinterpret_cast<uint64_t>(frames[i]) - base);
	std::fprintf(stderr, "[diag] %zu binds without a reset (program 0x%016llx); stack:%s\n", bound,
	             static_cast<unsigned long long>(g_diag_last_bind_program), text.c_str());
	std::fflush(stderr);
}

void RenderExecutor::BindImage(ImageId id, bool storage) {
	if (!id) {
		return;
	}
	auto& image = m_context.GetTextureCache().GetImage(id);
	if (image.binding.is_bound) {
		image.binding.force_general |= image.binding.shader_write != storage;
	}
	image.binding.is_bound = true;
	image.binding.shader_write |= storage;
	image.bind_epoch = m_context.GetTextureCache().m_bind_epoch;
	m_bound_images.push_back(id);
	DiagBindStack(m_bound_images.size());
}

void RenderExecutor::BindRenderTarget(ImageId id) {
	auto& image             = m_context.GetTextureCache().GetImage(id);
	image.binding.is_target = true;
	image.bind_epoch        = m_context.GetTextureCache().m_bind_epoch;
	m_bound_images.push_back(id);
	DiagBindStack(m_bound_images.size());
}


void RenderExecutor::ResetBindings() {
	++m_context.GetTextureCache().m_bind_epoch;
	for (const auto id: m_bound_images) {
		m_context.GetTextureCache().m_slot_images[id].binding = {};
	}
	m_bound_images.clear();
}

static uint64_t g_diag_table_storage_skipped = 0; // [diag] storage table candidates left null

void RenderExecutor::PrepareBindings(const ShaderStageRuntime& runtime,
                                     PreparedBindings& prepared) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(!runtime);
	const auto& program  = runtime.module->info;
	const auto& snapshot = *runtime.resources;
	prepared.runtime = &runtime;
	g_diag_last_bind_program = program.shader_hash;
	if (program.info.images.size() >= 256u) {
		// [diag] Before binding: a stage with this many image slots creates every image they name.
		size_t heap = 0;
		for (const auto& image: program.info.images) heap += image.heap ? 1u : 0u;
		static uint32_t logged = 0;
		if (logged++ < 20u)
			std::fprintf(stderr, "[diag] program 0x%016llx stage %d binds %zu image slots (%zu on the heap); %llu storage "
			                     "table candidates left null so far\n",
			             static_cast<unsigned long long>(program.shader_hash), static_cast<int>(program.stage),
			             program.info.images.size(), heap, static_cast<unsigned long long>(g_diag_table_storage_skipped));
	}
	prepared.gds = {nullptr, 0, VK_WHOLE_SIZE};
	prepared.flattened_srt = {};
	prepared.shader_data_buffer = {};
	prepared.shared_memory = {};
	prepared.images.resize(program.info.images.size());
	prepared.image_sources.resize(program.info.images.size());
	prepared.samplers.clear();
	prepared.shader_data.clear();
	auto& resolve_cache = m_context.GetResolveCache();
	for (uint32_t i = 0; i < program.info.images.size(); i++) {
		auto& image = prepared.images[i];
		if (program.info.images[i].heap) {
			image = {};
			continue;
		}
		auto& source = prepared.image_sources[i];
		// A storage candidate of a huge table (tens of thousands of textures a shader selects on the
		// GPU) binds only an image that exists already: stores go to GPU-made images, and creating
		// every candidate exhausts VRAM. Its reads use the heap, which creates what is read.
		if (const auto& resource = program.info.images[i];
		    resource.written && resource.indirect_root != ShaderRecompiler::IR::ImageResource::NoIndirectImage &&
		    resource.indirect_root < program.info.images.size() &&
		    program.info.images[resource.indirect_root].indirect_resources.size() > 1024u) {
			// Missing images in a writable format are created (the shader may be their first writer);
			// block-compressed ones, which no storage view can take, stay null.
			const auto table_entry = DecodeNativeDescriptor<ShaderTextureResource>(snapshot.images[i]);
			const auto base        = table_entry.Base40();
			// Nor does a candidate that is a depth image or a render target: binding it as storage would
			// replace the attachment (the table names every texture, this draw's depth buffer too).
			// [diag] The file C:/Dev/kyty_tablewrite_null leaves every such candidate null (stores dropped).
			static std::atomic<int64_t> write_null_checked {0};
			static std::atomic<bool>    write_null {false};
			if (const auto now = Common::CoarseNowNs();
			    now - write_null_checked.load(std::memory_order_relaxed) > 2'000'000'000ll) {
				write_null_checked.store(now, std::memory_order_relaxed);
				write_null.store(std::filesystem::exists("C:/Dev/kyty_tablewrite_null"), std::memory_order_relaxed);
			}
			if (base == 0u || write_null.load(std::memory_order_relaxed) || m_context.GetTextureCache().IsDepthOrTargetAt(base) ||
			    (Prospero::BlockCompressedBytesPerBlock(Prospero::RemapTextureFormat(table_entry.Format())) != 0u &&
			     !m_context.GetTextureCache().IsRegionRegistered(base, 256u))) {
				image  = {};
				source = {};
				++g_diag_table_storage_skipped;
				continue;
			}
		}
		// ResolveTexture counts mip stats.
		if (m_lod_stats || source.module != runtime.module->id ||
		    source.value != snapshot.images[i] ||
		    !resolve_cache.Reuse(image.image_id, image.desc.stamp)) {
			source       = {snapshot.images[i], runtime.module->id};
			auto binding = ResolveTexture(program.info.images[i], snapshot.images[i]);
			binding.mip_views.swap(image.mip_views);
			binding.mip_views.clear();
			image = std::move(binding);
		}
		BindImage(image.image_id, image.desc.type == TextureCache::BindingType::Storage);
	}
	if (program.info.images.size() >= 64u) {
		// [diag] Programs that bind many images: how much, how many render-target images, how many
		// share an address (size variants), so the binding path behind a memory burst is known.
		auto&    textures = m_context.GetTextureCache();
		uint64_t bytes = 0, target_bytes = 0;
		uint32_t bound = 0, targets = 0;
		std::unordered_map<uint64_t, uint32_t> per_address;
		for (const auto& image: prepared.images) {
			if (!image.image_id) continue;
			const auto& cached = textures.m_slot_images[image.image_id];
			++bound;
			bytes += cached.AccountedSize();
			++per_address[cached.info.data.address];
			if (cached.info.tile_mode == Prospero::TileMode::kRenderTarget) {
				++targets;
				target_bytes += cached.AccountedSize();
			}
		}
		uint32_t shared = 0;
		for (const auto& [address, count]: per_address)
			if (count > 1u) shared += count;
		static uint32_t diag_logged = 0;
		if (diag_logged < 30u || bytes > (1ull << 30u)) {
			++diag_logged;
			std::fprintf(stderr,
			             "[diag] program 0x%016llx binds %u images (%u slots): %.2f GB, render targets %u / %.2f GB, "
			             "%u images on shared addresses, %zu addresses\n",
			             static_cast<unsigned long long>(program.shader_hash), bound,
			             static_cast<unsigned>(program.info.images.size()), bytes / 1073741824.0, targets,
			             target_bytes / 1073741824.0, shared, per_address.size());
		}
	}
	if (const auto count = program.info.samplers.size(); count != 0) {
		// A stage binds its whole list of sampler candidates (Wolverine: ~47 per stage, ~160k per
		// frame, the same descriptors frame after frame), and each one cost a sampler-cache lookup.
		// Per module: the descriptors and samplers of its last binding, reused while they match.
		struct SamplerMemo {
			std::vector<ShaderRecompiler::IR::DescriptorValue> values;
			std::vector<vk::Sampler>                           handles;
		};
		static std::unordered_map<uint64_t, SamplerMemo> memos; // by module id; GPU thread only
		static uint64_t diag_hits = 0, diag_misses = 0, diag_samplers = 0;
		static auto     diag_last = std::chrono::steady_clock::now();
		auto&      memo = memos[runtime.module->id];
		const bool same = SamplerMemoEnabled() && memo.handles.size() == count && memo.values == snapshot.samplers;
		if (!same) {
			memo.handles.clear();
			memo.handles.reserve(count);
			for (uint32_t i = 0; i < count; i++) {
				memo.handles.push_back(NativeSampler(
				    m_context, program, i, snapshot.samplers[program.info.samplers[i].snapshot_index]));
			}
			memo.values = snapshot.samplers;
		}
		prepared.samplers.assign(memo.handles.begin(), memo.handles.end());
		(same ? diag_hits : diag_misses)++;
		diag_samplers += count;
		if (const auto now = std::chrono::steady_clock::now(); now - diag_last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] sampler lists 2s: %llu bound (%llu samplers), %llu resolved again, %zu modules remembered\n",
			             (unsigned long long)(diag_hits + diag_misses), (unsigned long long)diag_samplers,
			             (unsigned long long)diag_misses, memos.size());
			diag_hits = diag_misses = diag_samplers = 0;
			diag_last = now;
		}
	}
	prepared.shader_data.reserve(program.bindings.ShaderDataDwords());
	for (const auto reg: program.info.user_data_registers) {
		prepared.shader_data.push_back(snapshot.user_data[reg - program.user_data_base]);
	}
	prepared.shader_data.resize(program.bindings.ShaderDataDwords());
	if (program.bindings.descriptor_counts[static_cast<size_t>(BindingKind::Gds)] != 0) {
		prepared.gds.buffer = m_context.GetBufferCache().GetGdsBuffer()->Handle();
	}
}

void RenderExecutor::FindBuffers(std::span<PreparedBindings* const> stages) {
	KYTY_PROFILER_FUNCTION();
	auto& cache = m_context.GetBufferCache();
	for (auto* stage: stages) {
		auto&       prepared = *stage;
		const auto& program  = prepared.runtime->module->info;
		const auto& snapshot = *prepared.runtime->resources;
		const auto& layout   = program.bindings;
		prepared.buffer_sources.resize(layout.descriptor_counts[static_cast<size_t>(BindingKind::Buffers)]);
		if (layout.descriptor_counts[static_cast<size_t>(BindingKind::Buffers)] == 0) {
			continue;
		}
		for (uint32_t resource = 0; resource < program.info.buffers.size(); ++resource) {
			const auto& metadata = program.info.buffers[resource];
			if (metadata.descriptor_index == UINT32_MAX) continue;
			auto& source = prepared.buffer_sources[metadata.descriptor_index];
			const auto descriptor = DecodeNativeDescriptor<ShaderBufferResource>(snapshot.buffers[resource]);
			const auto address = descriptor.Base48();
			auto size = BufferBindingSize(metadata, descriptor);
			if (metadata.by_address && metadata.written) {
				// A load that forms this V# did not wait for the GPU: the walker's bound is bound instead of the
				// V#'s range (and the shader is held to it). Else the V# is the GPU's: the walker learns from it.
				const ShaderRecompiler::IR::ResourceSnapshot::WindowBound* bound = nullptr;
				for (const auto& candidate: snapshot.window_bounds)
					if (candidate.source == metadata.source) bound = &candidate;
				// [diag] KYTY_WINDOW_NOBIND=1: the bound is not bound (the V# of the last value the walker saw is, as
				// stage 2 did): does the hang need the megabytes the host binds, or only the missing wait?
				static const bool nobind = [] {
					const char* value = std::getenv("KYTY_WINDOW_NOBIND");
					return value != nullptr && value[0] == '1';
				}();
				if (nobind) bound = nullptr;
				// [diag] KYTY_WINDOW_NOTEX=1: the texture cache is not told about the bound (NativeStorageBuffer).
				if (bound != nullptr) {
					source       = {bound->begin, bound->size, cache.FindBuffer(bound->begin, bound->size)};
					source.bound = true;
					continue;
				}
				if (address != 0 && size != 0)
					ShaderRecompiler::IR::SrtWalkerNoteWindowRange(program.shader_hash, metadata.source, address, address + size);
			}
			if (address == 0 || size == 0) {
				source = {};
				continue;
			}
			if (descriptor.NumRecords() == UINT32_MAX) {
				if (program.info.buffers[resource].written) {
					// Sentinel write ranges end before tables captured by any bound stage.
					for (const auto* reader: stages) {
						for (const auto [read_address, read_size]: reader->runtime->resources->specialization_reads) {
							if (read_size == 0) continue;
							if (read_address > address) {
								size = std::min(size, read_address - address);
							} else if (address - read_address < read_size) {
								EXIT("scalar resource reads overlap a shader buffer write\n");
							}
						}
					}
				}
				//  PPSA15246
				const auto& graphics = m_context.GetGraphics();
				const auto  limit =
				    uint64_t {graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange} -
				    (graphics.StorageMinAlignment() - 1);
				size = Libs::LibKernel::Memory::TryClampRangeSize(
				    address, std::min({size, uint64_t {256} * 1024 * 1024, limit}));
				if (size == 0) {
					// Garbage descriptor whose base is not mapped (Wolverine level load: 0x8be5361e8be0).
					static uint32_t logged = 0;
					if (logged++ < 10u)
						std::fprintf(stderr, "[diag] buffer 0x%llx (sentinel size): base not mapped, bound as null (program 0x%016llx)\n",
						             static_cast<unsigned long long>(address), static_cast<unsigned long long>(program.shader_hash));
					{
						const auto& raw = snapshot.buffers[resource];
						std::fprintf(stderr, "[diag]   resource %u pc %u by_address %d written %d source %u, %zu bounds in the walk; V# words:",
						             resource, metadata.first_use_pc, metadata.by_address ? 1 : 0, metadata.written ? 1 : 0,
						             metadata.source, snapshot.window_bounds.size());
						for (uint32_t word = 0; word < raw.dword_count && word < 8u; ++word) std::fprintf(stderr, " %08x", static_cast<unsigned>(raw.dwords[word]));
						std::fprintf(stderr, "\n");
						ShaderRecompiler::IR::SrtWalkerDiagDumpWalk("sentinel buffer not mapped");
					{
						static uint32_t described = 0;
						if (const auto load = ShaderRecompiler::IR::SrtWalkerDiagFirstLoad(); load != 0u && described++ < 3u)
							cache.DiagStalePage(load);
					}
					}
					source = {};
					continue;
				}
			} else if (size >= (uint64_t {1} << 30u)) {
				//  PPSA18026
				// Finite descriptors can span sparse PRT holes; oversized pool windows are mapped
				// in pieces, so they end at their last committed range. A span across holes larger
				// than any host buffer can be (Wolverine level load: 90 GB) ends at the first hole.
				constexpr uint64_t MaximumSpan = uint64_t {8} << 30u;
				const auto         spanned     = Libs::LibKernel::Memory::TryClampRangeSize(address, size, true);
				if (spanned == 0) {
					// A garbage descriptor (base not mapped at all, e.g. 0x11cc8b601d + 8 GB in Wolverine's
					// sprint section): bound as null, like an unset one, instead of a fatal exit.
					static uint32_t logged = 0;
					if (logged++ < 10u)
						std::fprintf(stderr, "[diag] buffer 0x%llx size 0x%llx: base not mapped, bound as null (program 0x%016llx)\n",
						             static_cast<unsigned long long>(address), static_cast<unsigned long long>(size),
						             static_cast<unsigned long long>(program.shader_hash));
					{
						const auto& raw = snapshot.buffers[resource];
						std::fprintf(stderr, "[diag]   resource %u pc %u by_address %d written %d source %u, %zu bounds in the walk; V# words:",
						             resource, metadata.first_use_pc, metadata.by_address ? 1 : 0, metadata.written ? 1 : 0,
						             metadata.source, snapshot.window_bounds.size());
						for (uint32_t word = 0; word < raw.dword_count && word < 8u; ++word) std::fprintf(stderr, " %08x", static_cast<unsigned>(raw.dwords[word]));
						std::fprintf(stderr, "\n");
						ShaderRecompiler::IR::SrtWalkerDiagDumpWalk("buffer not mapped");
					{
						static uint32_t described = 0;
						if (const auto load = ShaderRecompiler::IR::SrtWalkerDiagFirstLoad(); load != 0u && described++ < 3u)
							cache.DiagStalePage(load);
					}
					}
					source = {};
					continue;
				}
				if (spanned <= MaximumSpan) {
					// Bound at the device's storage range (4 GB on RDNA3): a 5.8 GB span (Wolverine sprint
					// section, written by CS 0x3944fc78b5864fe9) exited "storage buffer range is unsupported".
					const auto& graphics = m_context.GetGraphics();
					const auto  limit =
					    uint64_t {graphics.GetPhysicalDeviceProperties().limits.maxStorageBufferRange} -
					    (graphics.StorageMinAlignment() - 1);
					size = std::min(spanned, limit);
				} else {
					size = Libs::LibKernel::Memory::ClampRangeSize(address, size, false);
					g_diag_span_program = program.shader_hash; // [diag] the dispatch reports its indirect args
					static uint32_t logged = 0;
					if (logged++ < 40u)
						std::fprintf(stderr, "[diag] buffer 0x%llx: descriptor span across holes 0x%llx too large, "
						             "contiguous 0x%llx bound (program 0x%016llx, buffer %u, written %d)\n",
						             static_cast<unsigned long long>(address), static_cast<unsigned long long>(spanned),
						             static_cast<unsigned long long>(size), static_cast<unsigned long long>(program.shader_hash),
						             resource, program.info.buffers[resource].written ? 1 : 0);
				}
			}
			source = {address, size, cache.FindBuffer(address, size)};
		}
	}
}

// [diag] Recent bindings, to find which shader had a stale-read address bound and how.
struct DiagBinding {
	uint64_t hash = 0, tick = 0, address = 0, size = 0;
	bool     written = false, tracked = false;
};
static std::array<DiagBinding, 16384> g_diag_bindings {};
static uint32_t                       g_diag_binding_next = 0;

void DiagBindingsNear(uint64_t address, uint64_t size) {
	uint32_t printed = 0;
	for (uint32_t i = 0; i < g_diag_bindings.size() && printed < 12u; ++i) {
		const auto& b = g_diag_bindings[(g_diag_binding_next - 1u - i) % g_diag_bindings.size()];
		if (b.hash == 0 && b.address == 0) break;
		if (b.address < address + size && address < b.address + b.size) {
			std::fprintf(stderr, "[diag]   bound by 0x%016llx tick %llu: 0x%llx+0x%llx %s%s\n", (unsigned long long)b.hash,
			             (unsigned long long)b.tick, (unsigned long long)b.address, (unsigned long long)b.size,
			             b.written ? "WRITTEN" : "read-only", b.tracked ? " tracked" : "");
			printed++;
		}
	}
	if (printed == 0) std::fprintf(stderr, "[diag]   no recent binding covers 0x%llx\n", (unsigned long long)address);
}

void RenderExecutor::RebindBuffers(PreparedBindings& prepared) {
	KYTY_PROFILER_FUNCTION();
	const auto& program  = prepared.runtime->module->info;
	const auto& snapshot = *prepared.runtime->resources;
	const auto& layout   = program.bindings;

	prepared.buffers.resize(layout.descriptor_counts[static_cast<size_t>(BindingKind::Buffers)]);
	std::fill(prepared.shader_data.begin() + layout.memory_offset_dword,
	          prepared.shader_data.end(), 0);
	auto pack_memory_offset = [&](uint32_t index, uint32_t offset) {
		const auto dword = layout.memory_offset_dword + index / 4u;
		const auto shift = (index % 4u) * 8u;
		prepared.shader_data[dword] |= offset << shift;
	};
	if (const auto clock = layout.clock_offset_dword; clock != ShaderRecompiler::IR::PushData::NoStart) {
		{
			// [diag] Programs that read the realtime clock (once each).
			static std::unordered_set<uint64_t> seen;
			if (seen.size() < 64u && seen.insert(program.shader_hash).second) {
				std::fprintf(stderr, "[diag] clock reader: program 0x%016llx stage %d\n",
				             static_cast<unsigned long long>(program.shader_hash), static_cast<int>(program.stage));
				std::fflush(stderr);
			}
		}
		const auto offset = static_cast<uint64_t>(Sync::ShaderClockOffset());
		prepared.shader_data[clock]      = static_cast<uint32_t>(offset);
		prepared.shader_data[clock + 1u] = static_cast<uint32_t>(offset >> 32u);
	}
	const auto track = layout.write_track_dword;
	if (track != ShaderRecompiler::IR::PushData::NoStart) {
		const auto bitmap = m_context.GetBufferCache().WriteTrackAddress();
		std::fill(prepared.shader_data.begin() + track, prepared.shader_data.begin() + layout.memory_offset_dword, 0);
		prepared.shader_data[track]      = static_cast<uint32_t>(bitmap);
		prepared.shader_data[track + 1u] = static_cast<uint32_t>(bitmap >> 32u);
	}
	// [diag] What binding one buffer costs: one call in 16 is timed ("[diag] buffer binding 2s").
	static uint32_t diag_sample = 0;
	const bool      diag_timed  = (++diag_sample & 15u) == 0u;
	const auto      diag_start  = diag_timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
	// Second host queue, overlap: what this stage's shader touches.
	OverlapNoteProgram(program.shader_hash);
	if (program.info.uses_dma) OverlapNoteAnywhere(false);
	if (program.has_address_writes) OverlapNoteAnywhere(true);
	for (const auto& resource: program.info.buffers) {
		const auto index = resource.descriptor_index;
		if (index == UINT32_MAX) continue;
		uint32_t   buffer_offset = 0;
		const auto& source       = prepared.buffer_sources[index];
		OverlapNoteBuffer(source.address, source.size, resource.written);
		// (A bound of a buffer written by address is bound like every other small written range: marked whole, at
		// once. As a tracked binding its pages would only count as GPU-written after the next bitmap scan, and
		// the walker's check of a page - the tracker's bit - sent the next shader's loads to stale guest memory:
		// garbage V#, GPU hang, title 2026-12-23.)
		const bool tracked = resource.written && resource.track_writes &&
		                     track != ShaderRecompiler::IR::PushData::NoStart &&
		                     m_context.GetBufferCache().WriteTrackAddress() != 0u &&
		                     m_context.GetBufferCache().WriteTrackActive(source.address, source.size);
		g_diag_marking_program = program.shader_hash;
		g_diag_bindings[g_diag_binding_next++ % g_diag_bindings.size()] = {
		    program.shader_hash, m_context.GetCommandScheduler().CurrentTick(), source.address, source.size,
		    resource.written, tracked};
		prepared.buffers[index] = NativeStorageBuffer(m_context, prepared.buffer_sources[index],
		                                              resource, buffer_offset, tracked);
		if (tracked) {
			// The binding's first byte: the shader adds its element offsets to this.
			const auto base = source.address - buffer_offset;
			prepared.shader_data[track + 2u + 2u * index] = static_cast<uint32_t>(base);
			prepared.shader_data[track + 3u + 2u * index] = static_cast<uint32_t>(base >> 32u);
		}
		if (resource.by_address && resource.written && track != ShaderRecompiler::IR::PushData::NoStart) {
			// The bound the shader holds its stores by address to (StoreIndirectBuffer); 0: none.
			// [diag] KYTY_WINDOW_NOCLAMP=1: the shader is not held to the bound (to tell a clamp fault from an effect of
			// the host binding the bound).
			static const bool noclamp = [] {
				const char* value = std::getenv("KYTY_WINDOW_NOCLAMP");
				return value != nullptr && value[0] == '1';
			}();
			const auto slot = source.bound && !noclamp ? source.address | ((source.size >> 12u) << 40u) : uint64_t {0};
			prepared.shader_data[track + 2u + 2u * index] = static_cast<uint32_t>(slot);
			prepared.shader_data[track + 3u + 2u * index] = static_cast<uint32_t>(slot >> 32u);
		}
		{
			// [diag] Buffer bindings of the program named by KYTY_DIAG_DUMP_HASH (first 64).
			static const uint64_t dump_hash = [] {
				const char* value = std::getenv("KYTY_DIAG_DUMP_HASH");
				return value != nullptr ? std::strtoull(value, nullptr, 16) : 0ull;
			}();
			static uint32_t logged = 0;
			if (dump_hash != 0u && program.shader_hash == dump_hash && logged++ < 64u)
				std::fprintf(stderr, "[diag] binding of 0x%016llx: buffer %u at 0x%llx size 0x%llx written %d stride %u\n",
				             static_cast<unsigned long long>(dump_hash), index, static_cast<unsigned long long>(source.address),
				             static_cast<unsigned long long>(source.size), resource.written ? 1 : 0, resource.packed_stride);
		}
		pack_memory_offset(index, buffer_offset);
		// Null bindings allow 0 bytes, not the shared null buffer's 16, so no store reaches it.
		prepared.shader_data[layout.MemorySizeDword() + index] =
		    static_cast<uint32_t>(prepared.buffer_sources[index].size + buffer_offset);
	}
	if (diag_timed) {
		static uint64_t calls = 0, buffers = 0, written = 0;
		static double   ns = 0;
		static int64_t  last = 0;
		ns += std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - diag_start).count();
		calls++;
		for (const auto& resource: program.info.buffers) {
			if (resource.descriptor_index == UINT32_MAX) continue;
			buffers++;
			written += resource.written ? 1 : 0;
		}
		if (const auto now = Common::CoarseNowNs(); now - last > 2'000'000'000ll) {
			if (last != 0 && buffers != 0)
				std::fprintf(stderr, "[diag] buffer binding 2s: %llu stages sampled (1 in 16), %.1f buffers per stage (%.1f written), "
				             "%.0f ns per buffer, ~%.0f ms in all\n",
				             (unsigned long long)calls, double(buffers) / double(calls), double(written) / double(calls),
				             ns / double(buffers), ns * 16.0 / 1e6);
			last  = now;
			calls = buffers = written = 0;
			ns = 0;
		}
	}
	if (layout.descriptor_counts[static_cast<size_t>(BindingKind::FlattenedSrt)] != 0) {
		prepared.flattened_srt = NativeUpload(m_context, snapshot.flattened_srt);
		// Flat DWORDs the walker left to the GPU. A program made for it reads them by address itself (ShaderInfo::
		// flat_by_address; ChainParallel, part 1): it gets the addresses. Otherwise they are copied into the
		// uploaded table here, between two barriers - and a compute program that keeps needing that is asked for
		// in the other form.
		bool       by_address = false;
		const auto fill       = layout.flat_fill_dword;
		const bool wanted     = (ChainParallel() & 1u) != 0u;
		if (fill != ShaderRecompiler::IR::PushData::NoStart) {
			std::fill_n(prepared.shader_data.begin() + fill, 2u * layout.flat_fill_slots, 0u);
			// (A slot past the table has no scalar read left in the program: nothing reads its DWORD.)
			by_address = wanted;
			{
				// [diag] Once per program: the table and the slots of this dispatch's fills.
				thread_local std::unordered_set<uint64_t> shown;
				if (shown.size() < 64u && shown.insert(program.shader_hash).second) {
					std::string slots;
					for (const auto& entry: snapshot.gpu_fills) slots += fmt::format(" {}", entry.first);
					std::fprintf(stderr, "[chainpar] shader 0x%016llx reads by address: table of %u slots at dword %u, fills at slots%s\n",
					             static_cast<unsigned long long>(program.shader_hash), layout.flat_fill_slots, fill, slots.c_str());
				}
			}
			if (by_address) {
				for (const auto& [index, address]: snapshot.gpu_fills) {
					if (index >= layout.flat_fill_slots) continue;
					// (As the copy: a DWORD outside mapped memory keeps the value the walk had.)
					if (!m_context.IsMapped(address, sizeof(uint32_t))) continue;
					prepared.shader_data[fill + 2u * index]      = static_cast<uint32_t>(address);
					prepared.shader_data[fill + 2u * index + 1u] = static_cast<uint32_t>(address >> 32u);
				}
			}
		} else if (wanted && !snapshot.gpu_fills.empty() && program.stage == ShaderType::Compute) {
			thread_local std::unordered_map<uint64_t, uint32_t> seen;
			if (seen.size() > 4096u) seen.clear();
			if (++seen[program.shader_hash] == 64u && ShaderRecompiler::IR::RequestFlatByAddress(program.shader_hash)) {
				std::fprintf(stderr, "[chainpar] shader 0x%016llx: its flat DWORDs left to the GPU are read by address from now on\n",
				             static_cast<unsigned long long>(program.shader_hash));
			}
		}
		if (!by_address) {
			m_context.GetBufferCache().CopyGpuDwords(snapshot.gpu_fills, prepared.flattened_srt.buffer,
			                                         prepared.flattened_srt.offset);
		}
	}
	if (layout.descriptor_counts[static_cast<size_t>(BindingKind::ShaderData)] != 0) {
		prepared.shader_data_buffer = NativeUpload(m_context, prepared.shader_data);
	}
}

void RenderExecutor::RebindImages(PreparedBindings& prepared) {
	KYTY_PROFILER_FUNCTION();
	const auto& program       = prepared.runtime->module->info;
	const auto& snapshot      = *prepared.runtime->resources;
	auto&       images        = prepared.images;
	auto&       texture_cache = m_context.GetTextureCache();
	// Acquire each view before a later overlapping descriptor can replace its image.
	for (uint32_t i = 0; i < program.info.images.size(); i++) {
		if (!images[i].image_id) continue;
		// A slot can also be gone (freed when another image replaced it in this draw's preparation).
		auto* old_image = texture_cache.m_slot_images.try_get(images[i].image_id);
		if (old_image == nullptr || !old_image->registered || old_image->binding.needs_rebind) {
			if (old_image != nullptr) old_image->binding = {};
			images[i] = ResolveTexture(program.info.images[i], snapshot.images[i]);
			BindImage(images[i].image_id,
			          images[i].desc.type == TextureCache::BindingType::Storage);
		}
		auto& binding = images[i];
		binding.mip_views.clear();
		const auto& resource = program.info.images[i];
		if (resource.mip_mode == ShaderRecompiler::IR::ImageMipMode::Dynamic) {
			EXIT_IF(resource.mip_count == 0u ||
			        resource.mip_count != binding.desc.view_info.level_count);
			binding.mip_views.reserve(resource.mip_count);
			for (uint32_t mip = 0; mip < resource.mip_count; mip++) {
				auto desc = binding.desc;
				desc.view_info.base_level += mip;
				desc.view_info.level_count = 1;
				// The shader selects the mip after applying the guest minimum LOD.
				desc.view_info.min_lod = 0;
				binding.mip_views.push_back(texture_cache.FindTexture(binding.image_id, desc));
			}
			binding.image_view = binding.mip_views.front();
		} else {
			binding.image_view = texture_cache.FindTexture(binding.image_id, binding.desc);
		}
	}
}

void RenderExecutor::PrepareGraphicsBindings(std::span<PreparedBindings* const> stages,
                                             DrawTargets&                       targets) {
	bool uses_dma        = false;
	bool uses_image_heap = false;
	FindBuffers(stages);
	for (auto* stage: stages) {
		uses_dma |= stage->runtime->module->info.info.uses_dma;
		uses_image_heap |= stage->runtime->module->info.info.uses_image_heap;
	}
	if (uses_dma) {
		m_context.PrepareBda();
	}
	if (uses_image_heap) {
		m_context.GetImageHeap().Rebind(*this);
	}
	for (auto* stage: stages) {
		RebindImages(*stage);
	}
	auto& cache = m_context.GetTextureCache();
	// Finding a target again can replace an image a binding of this draw holds (depth found again from
	// a color copy frees it), and binding that image again can replace a target: repeat until stable.
	for (uint32_t round = 0;; ++round) {
		for (auto& target: std::span {targets.colors, targets.color_count}) {
			EXIT_IF(!target.image_id);
			auto* old_image = cache.m_slot_images.try_get(target.image_id);
			if (old_image == nullptr || !old_image->registered || old_image->binding.needs_rebind) {
				if (old_image != nullptr) old_image->binding = {};
				target.desc.view_info.base_level = target.guest_mip_level;
				target.desc.view_info.base_layer = target.guest_array_layer;
				target.image_id = cache.FindImage(target.desc);
				BindRenderTarget(target.image_id);
			}
		}
		// A sampled view can grow the depth image into a larger one at the same address.
		if (auto& depth = targets.depth; depth.image_id) {
			auto* old_image = cache.m_slot_images.try_get(depth.image_id);
			if (old_image == nullptr || !old_image->registered || old_image->binding.needs_rebind) {
				if (old_image != nullptr) old_image->binding = {};
				depth.image_id = cache.FindImage(depth.desc);
				BindRenderTarget(depth.image_id);
			}
		}
		bool stale = false;
		for (auto* stage: stages) {
			for (const auto& binding: stage->images) {
				const auto* bound = cache.m_slot_images.try_get(binding.image_id);
				if (binding.image_id && (bound == nullptr || !bound->registered || bound->binding.needs_rebind)) {
					stale = true;
				}
			}
		}
		if (!stale) break;
		if (round >= 4u) EXIT("TextureCache: depth target rediscovery replaced a bound image\n");
		static uint32_t diag_logged = 0;
		if (diag_logged++ < 40u) {
			const auto describe = [](const TextureCache::ImageDesc& d) {
				return fmt::format("0x{:x}+0x{:x} {}x{}x{} layers {} levels {} guest fmt {} vk fmt {} type {} view {}..{}",
				                   d.info.data.address, d.info.data.size, d.info.extent.width, d.info.extent.height,
				                   d.info.extent.depth, d.info.resources.layers, d.info.resources.levels,
				                   static_cast<uint32_t>(d.info.guest_format), static_cast<uint32_t>(d.info.pixel_format),
				                   static_cast<uint32_t>(d.info.type), d.view_info.base_level, d.view_info.level_count);
			};
			std::string text = targets.depth.image_id ? "depth " + describe(targets.depth.desc) : std::string("no depth");
			for (uint32_t c = 0; c < targets.color_count; ++c) text += "; color " + describe(targets.colors[c].desc);
			for (auto* stage: stages) {
				for (const auto& binding: stage->images) {
					const auto* bound = cache.m_slot_images.try_get(binding.image_id);
					if (binding.image_id && (bound == nullptr || !bound->registered || bound->binding.needs_rebind))
						text += fmt::format("; replaced binding ({}) {}", binding.desc.type == TextureCache::BindingType::Storage ? "storage" : "texture",
						                    describe(binding.desc));
				}
			}
			std::fprintf(stderr, "[diag] target rediscovery replaced a bound image: binding it again (round %u): %s\n", round,
			             text.c_str());
		}
		for (auto* stage: stages) RebindImages(*stage);
	}
	// Discovery can read back PS5 metadata and submit the scheduler. Reserve draw buffers only
	// after image identities are final; attachment layout transitions follow buffer alias copies.
	for (auto* stage: stages) {
		RebindBuffers(*stage);
	}
}

void RenderExecutor::CommitBindings(CommandBuffer&                     buffer,
                                    vk::PipelineBindPoint              pipeline_bind_point,
                                    const PipelineCache::Pipeline&     pipeline,
                                    std::span<PreparedBindings* const> prepared_bindings) {
	const CommandBufferPlainScope overlap_scope; // binds of tracked ranges and images
	KYTY_PROFILER_FUNCTION();
	auto                           vk_buffer              = buffer.Handle();
	size_t                         image_descriptor_count = 0;
	ShaderRecompiler::IR::PushData push_data;
	bool                           has_push_data = false;
	for (const auto* prepared: prepared_bindings) {
		const auto& program = prepared->runtime->module->info;
		for (auto mask = program.bindings.descriptor_mask; mask != 0; mask &= mask - 1) {
			const auto index = std::countr_zero(mask);
			const auto count = program.bindings.descriptor_counts[index];
			if (index >= ShaderRecompiler::IR::FirstImageBinding &&
			    index <= static_cast<size_t>(BindingKind::Samplers)) {
				image_descriptor_count += count;
			}
		}
		EXIT_IF(!(pipeline.push_stages & NativeShaderStage(program.stage)));
	}
	if (pipeline.uses_image_heap) {
		m_context.GetImageHeap().Commit(buffer, pipeline_bind_point, pipeline.pipeline_layout);
	}
	m_descriptor_images.resize(image_descriptor_count);
	m_descriptor_writes.clear();
	size_t image_cursor = 0;
	std::array<vk::DescriptorBufferInfo, 2> address_buffers;

	for (auto* prepared: prepared_bindings) {
		const auto& program     = prepared->runtime->module->info;
		auto&       descriptors = *prepared;
		if (descriptors.gds.buffer != nullptr) {
			OverlapNoteShared("GDS");
			buffer.EndRendering();
			const auto barrier       = MakeGdsDependency(descriptors.gds.buffer);
			const auto shader_stages = ShaderPipelineStages(NativeShaderStage(program.stage));
			vk_buffer.pipelineBarrier(
			    vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eTransfer |
			        vk::PipelineStageFlagBits::eAllGraphics |
			        vk::PipelineStageFlagBits::eComputeShader,
			    shader_stages, vk::DependencyFlags {}, 0, nullptr, 1, &barrier, 0, nullptr);
		}

		for (uint32_t i = 0; i < program.info.images.size(); i++) {
			auto& binding = descriptors.images[i];
			if (!binding.image_id) continue;
			auto& image = m_context.GetTextureCache().GetImage(binding.image_id);
			const auto&                 view = binding.desc.view_info;
			const ImageSubresourceRange range {view.base_level, view.level_count, view.base_layer,
			                                   view.layer_count};
			const bool storage = binding.desc.type == TextureCache::BindingType::Storage;
			if (image.binding.is_target) {
				const auto layout = image.binding.attachment_layout;
				EXIT_IF(layout == vk::ImageLayout::eUndefined);
				if (image.info.IsDepth()) {
					const auto host_view =
					    std::ranges::find(image.views, binding.image_view, &CachedImageView::view);
					EXIT_IF(storage || host_view == image.views.end());
					const auto aspect = host_view->info.aspect;
					if (aspect & ~DepthReadableAspects(layout)) {
						EXIT("sampling a writable depth/stencil attachment aspect\n");
					}
				}
				image.Transit(layout,
				              image.binding.attachment_access | vk::AccessFlagBits2::eShaderRead |
				                  (image.binding.shader_write ? vk::AccessFlagBits2::eShaderWrite
				                                              : vk::AccessFlags2 {}),
				              {}, vk_buffer);
			} else if (image.binding.force_general && !image.info.IsDepth()) {
				const vk::AccessFlags2 storage_access = image.binding.shader_write
				                                            ? vk::AccessFlagBits2::eShaderWrite
				                                            : vk::AccessFlags2 {};
				image.Transit(vk::ImageLayout::eGeneral,
				              vk::AccessFlagBits2::eShaderRead | storage_access, {}, vk_buffer);
			} else if (storage) {
				image.Transit(vk::ImageLayout::eGeneral,
				              vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
				              range, vk_buffer);
			} else {
				image.Transit(image.ReadLayout(), vk::AccessFlagBits2::eShaderRead, range, vk_buffer);
			}
			binding.layout = image.backing.state.layout;
		}

		std::array<size_t, ShaderRecompiler::IR::ImageBindingCount> image_starts {};
		for (auto mask = program.bindings.descriptor_mask; mask != 0; mask &= mask - 1) {
			const auto index = std::countr_zero(mask);
			const auto kind = static_cast<BindingKind>(index);
			vk::WriteDescriptorSet write {};
			write.dstBinding = ShaderRecompiler::IR::NativeBinding(program.stage, kind);
			write.descriptorType = NativeDescriptorType(kind);
			write.descriptorCount = program.bindings.descriptor_counts[index];
			const auto image_start = image_cursor;
			if (ShaderRecompiler::IR::ImageBindingResourceClass(kind) !=
			    ShaderRecompiler::IR::ImageResourceClass::None) {
				image_starts[ShaderRecompiler::IR::ImageBindingIndex(kind)] = image_start;
				image_cursor += write.descriptorCount;
			} else {
				switch (kind) {
					case BindingKind::Buffers:
						write.pBufferInfo = descriptors.buffers.data();
						break;
					case BindingKind::BdaPagetable:
					case BindingKind::FaultBuffer: {
						auto& cache = m_context.GetBufferCache();
						const auto* bda_buffer = kind == BindingKind::BdaPagetable
						                             ? cache.GetBdaPageTableBuffer()
						                             : cache.GetFaultBuffer();
						auto& view = address_buffers[kind == BindingKind::FaultBuffer];
						view = {bda_buffer->Handle(), 0, bda_buffer->Size()};
						write.pBufferInfo = &view;
						break;
					}
					case BindingKind::FlattenedSrt:
					case BindingKind::ShaderData:
					case BindingKind::SharedMemory:
					case BindingKind::Gds: {
						const vk::DescriptorBufferInfo* view = &descriptors.gds;
						if (kind == BindingKind::FlattenedSrt) {
							view = &descriptors.flattened_srt;
						} else if (kind == BindingKind::ShaderData) {
							view = &descriptors.shader_data_buffer;
						} else if (kind == BindingKind::SharedMemory) {
							view = &descriptors.shared_memory;
						}
						EXIT_IF(view->buffer == nullptr);
						write.pBufferInfo = view;
						break;
					}
					case BindingKind::Samplers:
						for (const auto sampler: descriptors.samplers) {
							m_descriptor_images[image_cursor++] = {sampler, nullptr, vk::ImageLayout::eUndefined};
						}
						break;
					case BindingKind::Count: EXIT("invalid descriptor binding kind");
				}
			}
			if (image_cursor != image_start) {
				write.pImageInfo = m_descriptor_images.data() + image_start;
			}
			m_descriptor_writes.push_back(write);
		}
		for (uint32_t i = 0; i < program.info.images.size(); ++i) {
			const auto& resource = program.info.images[i];
			const auto& texture = descriptors.images[i];
			if (resource.heap) continue;
			const auto kind = *ShaderRecompiler::IR::DescriptorBindingForImage(resource);
			const auto start = image_starts[ShaderRecompiler::IR::ImageBindingIndex(kind)] +
			                   resource.descriptor_index;
			for (uint32_t mip = 0; mip < resource.mip_count; ++mip) {
				m_descriptor_images[start + mip] = MakeImageInfo(texture, mip);
			}
		}

		if (program.bindings.UsesPushData()) {
			std::ranges::copy(prepared->shader_data,
			                  push_data.dwords.begin() + program.bindings.push_data_start_dword);
			has_push_data = true;
		}
	}

	if (has_push_data) {
		vk_buffer.pushConstants(pipeline.pipeline_layout, pipeline.push_stages, 0,
		                        sizeof(push_data), push_data.dwords.data());
	}

	if (!m_descriptor_writes.empty()) {
		if (pipeline.uses_push_descriptors) {
			vk_buffer.pushDescriptorSetKHR(pipeline_bind_point, pipeline.pipeline_layout, 0,
			                               static_cast<uint32_t>(m_descriptor_writes.size()),
			                               m_descriptor_writes.data());
		} else {
			const auto set = m_context.GetDescriptorHeap().Commit(pipeline.descriptor_set_layout);
			for (auto& write: m_descriptor_writes) {
				write.dstSet = set;
			}
			m_context.GetGraphics().device.updateDescriptorSets(
			    static_cast<uint32_t>(m_descriptor_writes.size()), m_descriptor_writes.data(), 0,
			    nullptr);
			vk_buffer.bindDescriptorSets(pipeline_bind_point, pipeline.pipeline_layout, 0, 1, &set,
			                             0, nullptr);
		}
	}
}

} // namespace Libs::Graphics
