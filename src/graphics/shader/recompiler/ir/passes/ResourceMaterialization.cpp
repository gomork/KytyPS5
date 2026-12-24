#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "common/diagSwitch.h"

#include "common/assert.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/shader/recompiler/BufferFormat.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/Serialize.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/shaderBindings.h"

#include <filesystem>
#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <chrono>
#include <unordered_map>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <functional>
#include <numeric>
#include <optional>
#include <unordered_set>

namespace Libs::Graphics::ShaderRecompiler::IR {

uint64_t BufferBindingSize(const BufferResource& resource, const ShaderBufferResource& descriptor) {
	const auto size = descriptor.GetSize();
	// OOB_SELECT=2 tests only NumRecords != 0. A zero-stride vector access still spans its payload.
	if (!resource.scalar && size != 0u && descriptor.Stride() == 0u && descriptor.OutOfBounds() == 2u)
		return std::max(size, uint64_t {resource.max_byte_extent});
	return size;
}

namespace {

constexpr uint64_t AddressMask            = 0x0000ffffffffffffull;

// [diag] Rate limit for messages printed on every resource refresh: the first 20, then
// powers of two (they filled gigabytes of log per hour).
bool DiagShouldPrint(std::atomic<uint64_t>& counter) {
	const auto count = counter.fetch_add(1) + 1u;
	return count <= 20u || (count & (count - 1u)) == 0u;
}

bool SpecializationFail(std::string_view message) {
	static std::atomic<uint64_t> printed {0};
	if (DiagShouldPrint(printed))
		std::fprintf(stderr, "shader resource specialization failed: %.*s\n",
		             static_cast<int>(message.size()), message.data());
	return false;
}

Decoder::ImageDimension DescriptorDimension(const DescriptorValue&  descriptor,
                                            Decoder::ImageDimension requested) {
	const bool is_array = requested == Decoder::ImageDimension::Dim1DArray ||
	                      requested == Decoder::ImageDimension::Dim2DArray ||
	                      requested == Decoder::ImageDimension::Dim2DMsaaArray;
	switch (static_cast<Prospero::ImageType>((descriptor.dwords[3] >> 28u) & 0xfu)) {
		case Prospero::ImageType::kColor1D: return Decoder::ImageDimension::Dim1D;
		case Prospero::ImageType::kColor1DArray:
			if (is_array) {
				return Decoder::ImageDimension::Dim1DArray;
			}
			return Decoder::ImageDimension::Dim1D;
		case Prospero::ImageType::kColor3D: return Decoder::ImageDimension::Dim3D;
		case Prospero::ImageType::kCube: return Decoder::ImageDimension::Dim2DArray;
		case Prospero::ImageType::kColor2DArray:
			if (is_array) {
				return Decoder::ImageDimension::Dim2DArray;
			}
			return Decoder::ImageDimension::Dim2D;
		case Prospero::ImageType::kColor2DMsaaArray:
			if (is_array) {
				return Decoder::ImageDimension::Dim2DMsaaArray;
			}
			return Decoder::ImageDimension::Dim2DMsaa;
		case Prospero::ImageType::kColor2D: return Decoder::ImageDimension::Dim2D;
		case Prospero::ImageType::kColor2DMsaa: return Decoder::ImageDimension::Dim2DMsaa;
		default: return Decoder::ImageDimension::Unknown;
	}
}

bool NullImageDescriptor(const DescriptorValue& descriptor) {
	return descriptor.dwords[0] == 0 && (descriptor.dwords[1] & 0xffu) == 0;
}

bool NullBufferDescriptor(Value value) {
	const auto* handle = value.Resolve().TryInstruction();
	if (handle == nullptr || handle->GetOpcode() != ValueOpcode::GetBufferResource ||
	    handle->NumArgs() != 4u) return false;
	for (size_t index = 0; index < 4u; ++index)
		if (handle->Arg(index).Resolve() != Value(0u)) return false;
	return true;
}

bool ValidImageDescriptor(const DescriptorValue& descriptor, bool r128 = false) {
	const auto& words = descriptor.dwords;
	// Reject texture descriptors with nonzero reserved bits.
	if ((words[1] & 0x20000000u) != 0u || (words[2] & 0x70003000u) != 0u ||
	    (!r128 && ((words[4] & 0xe000e000u) != 0u || (words[5] & 0xf9000000u) != 0u ||
	               (words[6] & 0x00007b00u) != 0u))) {
		return false;
	}
	const auto type   = static_cast<Prospero::ImageType>((descriptor.dwords[3] >> 28u) & 0xfu);
	const auto format = static_cast<Prospero::BufferFormat>((descriptor.dwords[1] >> 20u) & 0x1ffu);
	if (type < Prospero::ImageType::kColor1D || format == Prospero::BufferFormat::kInvalid ||
	    format > Prospero::BufferFormat::kBc7Srgb) {
		return false;
	}
	if (r128 && type != Prospero::ImageType::kColor1D && type != Prospero::ImageType::kColor2D &&
	    type != Prospero::ImageType::kColor2DMsaa) {
		return false;
	}
	if (!IsValidImageSwizzle(words[3] & 0xfffu)) return false;
	const bool array = type == Prospero::ImageType::kColor1DArray ||
	                   type == Prospero::ImageType::kColor2DArray ||
	                   type == Prospero::ImageType::kColor2DMsaaArray ||
	                   type == Prospero::ImageType::kCube;
	if (array && ((words[4] >> 16u) & 0x1fffu) > (words[4] & 0x1fffu)) {
		return false;
	}
	const auto base_level = (words[3] >> 12u) & 0xfu;
	const auto last_level = (words[3] >> 16u) & 0xfu;
	if (type == Prospero::ImageType::kColor2DMsaa ||
	    type == Prospero::ImageType::kColor2DMsaaArray) {
		const auto max_mip    = (descriptor.dwords[5] >> 4u) & 0xfu;
		return base_level == 0 && last_level >= 1 && last_level <= 3 &&
		       (r128 || max_mip == last_level);
	}
	return base_level <= last_level;
}

uint32_t DescriptorImageSwizzle(const DescriptorValue& descriptor) {
	return descriptor.dwords[3] & 0xfffu;
}

// Reads the format's channels in order, a missing Y or Z as 0 and a missing W as 1.
uint32_t FormatFillSwizzle(Prospero::BufferFormat format) {
	switch (Format::GetFormatInfo(format).component_count) {
		case 1: return DstSel(4, 0, 0, 1);
		case 2: return DstSel(4, 5, 0, 1);
		case 3: return DstSel(4, 5, 6, 1);
		default: return ShaderImageIdentitySwizzle;
	}
}

Prospero::BufferFormat ImageConversionFormat(Prospero::BufferFormat format) {
	return Prospero::RemapTextureFormat(format) != format ? format
	                                                      : Prospero::BufferFormat::kInvalid;
}

bool ValidatePackedUnormSampling(const ResourcePlan& program, const ResourceSnapshot& snapshot,
                                 uint32_t image_index) {
	ShaderTextureResource texture;
	std::copy_n(snapshot.images[image_index].dwords.begin(), std::size(texture.fields),
	            texture.fields);
	if (texture.Type() != Prospero::ImageType::kColor2D ||
	    texture.BaseLevel() != texture.LastLevel() || texture.MinLod() != 0u ||
	    texture.CornerSample()) {
		return SpecializationFail("packed UNorm sampling requires a centered, single-mip 2D image");
	}
	for (const auto& pair: program.info.sampled_pairs) {
		if (pair.image != image_index) continue;
		if (pair.sampler >= snapshot.samplers.size() ||
		    program.descriptor_sources[program.info.samplers[pair.sampler].source].indirect_descriptor) {
			return SpecializationFail("packed UNorm sampling requires a direct sampler");
		}
		ShaderSamplerResource sampler;
		std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), std::size(sampler.fields),
		            sampler.fields);
		const auto linear = static_cast<uint32_t>(Prospero::SamplerFilter::kBilinear);
		const auto clamp = static_cast<uint32_t>(Prospero::SamplerClampMode::kClampLastTexel);
		if (sampler.XyMagFilter() != linear || sampler.XyMinFilter() != linear ||
		    sampler.ClampX() != clamp || sampler.ClampY() != clamp ||
		    sampler.ForceUnormCoords() || sampler.MaxAnisoRatio() != 0u ||
		    sampler.FilterMode() != 0u || sampler.MinLod() != 0u || sampler.ForceSrgb() ||
		    sampler.TruncCoord() || (sampler.fields[0] & (1u << 19u)) != 0u) { // MC_COORD_TRUNC
			return SpecializationFail(fmt::format(
			    "packed UNorm image {} requires normalized bilinear clamp sampling (sampler {})",
			    image_index, pair.sampler));
		}
	}
	return true;
}

enum class SamplerClass : uint8_t { Float, Integer };

SamplerClass ClassifySampler(const ImageResource& image) {
	return image.numeric_class == Prospero::TextureNumericClass::Uint ||
	               image.numeric_class == Prospero::TextureNumericClass::Sint
	           ? SamplerClass::Integer : SamplerClass::Float;
}

bool DescriptorIsCube(const DescriptorValue& descriptor) {
	return static_cast<Prospero::ImageType>((descriptor.dwords[3] >> 28u) & 0xfu) ==
	       Prospero::ImageType::kCube;
}

uint32_t ImageMipCount(const ImageResource& image, const DescriptorValue& descriptor) {
	if (image.mip_mode != ImageMipMode::Dynamic || NullImageDescriptor(descriptor)) {
		return 1;
	}
	const auto base = (descriptor.dwords[3] >> 12u) & 0xfu;
	const auto last = (descriptor.dwords[3] >> 16u) & 0xfu;
	return last - base + 1u;
}

bool DecodeBufferDescriptor(const DescriptorValue& descriptor, ShaderBufferResource& result) {
	if (descriptor.dword_count != std::size(result.fields)) {
		return false;
	}
	std::copy_n(descriptor.dwords.begin(), std::size(result.fields), result.fields);
	return true;
}

const DescriptorSource* Source(const ResourcePlan& program, uint32_t source) {
	if (source >= program.descriptor_sources.size()) {
		return nullptr;
	}
	return &program.descriptor_sources[source];
}

bool ReadTable(uint64_t base, uint64_t size, uint64_t offset,
               const SrtRuntime& runtime, std::span<uint32_t> words) {
	const auto count = std::min<uint64_t>(words.size(), offset < size ? (size - offset) / 4u : 0u);
	std::ranges::fill(words.subspan(count), 0u);
	if (count == 0u) {
		return true;
	}
	if (base > AddressMask || offset > AddressMask - base) {
		return false;
	}
	const auto address = base + offset;
	const auto prefix = words.first(count);
	return prefix.size_bytes() - 1u <= AddressMask - address &&
	       runtime.read_specialization_memory != nullptr &&
	       runtime.read_specialization_memory(runtime.userdata, address, prefix);
}

bool ReadScalarTable(uint64_t base, uint64_t size, uint64_t offset,
                     const SrtRuntime& runtime, std::span<uint32_t> words) {
	return ReadTable(base & AddressMask & ~uint64_t {3}, size, offset & ~uint64_t {3}, runtime, words);
}

bool BufferWriteOverlaps(const BufferResource& resource, const DescriptorValue& value,
                         std::span<const std::pair<uint64_t, uint64_t>> reads) {
	ShaderBufferResource descriptor;
	if (!DecodeBufferDescriptor(value, descriptor)) return true;
	const auto begin = descriptor.Base48();
	const auto size = BufferBindingSize(resource, descriptor);
	return begin != 0u && size != 0u && std::ranges::any_of(reads, [&](const auto& read) {
		return read.second != 0u && read.first < begin + size && begin < read.first + read.second;
	});
}

bool NormalizeIndirectBuffer(DescriptorValue& value, bool indexed, const BufferResource& resource) {
	ShaderBufferResource descriptor;
	if (!DecodeBufferDescriptor(value, descriptor)) return false;
	const bool formatted_read = resource.formatted && resource.read && !resource.written;
	if (descriptor.Type() != 0u || descriptor.Format() == Prospero::BufferFormat::kInvalid ||
	    (!formatted_read && (descriptor.Base48() == 0u || descriptor.GetSize() == 0u))) {
		value.dwords.fill(0u);
		return true;
	}
	if (descriptor.SwizzleEnabled() || descriptor.AddTid() ||
	    descriptor.OutOfBounds() != (indexed ? 0u : 3u)) {
		return SpecializationFail(fmt::format(
		    "indirect buffers require exact linear index or byte bounds: "
		    "descriptor={:08x},{:08x},{:08x},{:08x} swizzle={} add_tid={} oob={} "
		    "indexed={} formatted={} read={} written={} max_extent={}",
		    value.dwords[0], value.dwords[1], value.dwords[2], value.dwords[3],
		    descriptor.SwizzleEnabled(), descriptor.AddTid(), descriptor.OutOfBounds(), indexed,
		    resource.formatted, resource.read, resource.written, resource.max_byte_extent));
	}
	if (resource.formatted) {
		const auto format = Format::GetFormatInfo(descriptor.Format());
		if (!indexed || format.type == Format::ComponentType::Unknown)
			return SpecializationFail("indirect formatted buffers require a supported indexed format");
		if (!formatted_read) {
			const bool scalar = resource.max_byte_extent == 4u &&
			    (descriptor.Format() == Prospero::BufferFormat::k32UInt ||
			     descriptor.Format() == Prospero::BufferFormat::k8SInt);
			const bool rgba16 = resource.max_byte_extent == 16u &&
			    descriptor.Format() == Prospero::BufferFormat::k16_16_16_16Float;
			// Constant channels do not address memory in a single-component store.
			const auto swizzle = descriptor.DstSelXYZW();
			const bool identity = rgba16 ? swizzle == DstSel(4, 5, 6, 7)
			                             : (swizzle & ~DstSel(0, 1, 1, 1)) == DstSel(4);
			if ((!scalar && !rgba16) || descriptor.Stride() != format.byte_size || !identity)
				return SpecializationFail("indirect formatted stores require tight identity SInt8, UInt32 or RGBA16Float records");
		}
		if (formatted_read &&
		    (descriptor.Base48() == 0u || descriptor.Stride() == 0u || descriptor.NumRecords() == 0u)) {
			// Every index is out of bounds. Preserve the format and swizzle constants.
			value.dwords[1] &= ~(0x3fffu << 16u);
			value.dwords[2] = 0u;
			return true;
		}
		const auto alignment = std::min(4u, format.byte_size);
		if (descriptor.Stride() < format.byte_size ||
		    (descriptor.Stride() & (alignment - 1u)) != 0u ||
		    (descriptor.Base48() & (alignment - 1u)) != 0u)
			return SpecializationFail("indirect formatted buffers require aligned full-format records");
	} else if ((!indexed && descriptor.Stride() != 1u) ||
	           (indexed && resource.max_byte_extent != 1u &&
	            (descriptor.Stride() < resource.max_byte_extent || (descriptor.Stride() & 3u) != 0u))) {
		return SpecializationFail("indirect buffer stores require byte addressing or aligned records covering the write");
	}
	return true;
}

bool IsBoundedDescriptorTable(const ResourcePlan& program,
                              const DescriptorSource::IndirectDescriptor& indirect) {
	const auto* table = Source(program, indirect.table_source);
	return indirect.sources.empty() && (!indirect.selector || indirect.table_scalar) &&
	       (indirect.key_count.IsEmpty() || indirect.table_maximum) && indirect.workgroup_axis == UINT32_MAX &&
	       table != nullptr && (table->dword_count == 4u || indirect.table_scalar);
}

bool CanReadIndexedSelector(const ShaderBufferResource& material, uint32_t offset) {
	if (material.Type() != 0u || material.SwizzleEnabled() || material.AddTid() ||
	    material.OutOfBounds() != 0u) return false;
	if (material.Format() == Prospero::BufferFormat::kInvalid || material.NumRecords() == 0u ||
	    offset >= material.Stride()) return true;
	return material.Base48() != 0u &&
	       ((material.Base48() | material.Stride() | offset) & 3u) == 0u &&
	       material.NumRecords() <= MaxIndirectDescriptorProbes &&
	       uint64_t {material.NumRecords() - 1u} * material.Stride() + offset + 4u <=
	           uint64_t {UINT32_MAX} + 1u;
}

bool EvaluateIndirectCount(const ResourcePlan& program, const DescriptorSource::IndirectDescriptor& indirect,
                           const SrtRuntime& runtime, uint32_t& count) {
	count = UINT32_MAX;
	if (indirect.workgroup_axis != UINT32_MAX) {
		if (runtime.workgroup_counts.size() != 3u || indirect.workgroup_axis >= 3u) return false;
		count = std::ranges::find(runtime.workgroup_counts, 0u) != runtime.workgroup_counts.end()
		    ? 0u : runtime.workgroup_counts[indirect.workgroup_axis];
		if (indirect.key_count.IsEmpty()) return true;
	}
	uint32_t bound;
	if (!WalkedValue(program, indirect.key_count, bound)) return false;
	count = indirect.signed_count && std::bit_cast<int32_t>(bound) < 0 ? 0u : std::min(count, bound);
	return true;
}

// [diag] Selector fallbacks taken on this thread; the pipeline cache reports the shader.
thread_local uint32_t g_diag_selector_fallbacks = 0;

// Counts MaterializeResources calls, so data read once per pass can be shared by its resources.
thread_local uint64_t g_materialize_pass = 0;

// The running MaterializeResources' captured reads, or null when it does not capture them.
thread_local std::vector<std::pair<uint64_t, uint64_t>>* t_capture_ranges = nullptr;

std::optional<ShaderBufferResource> FindBufferedTableVsharp(
    std::span<const uint64_t> pointers, const DescriptorSource::IndirectDescriptor::PointerTable& p,
    const SrtRuntime& runtime, std::vector<std::pair<uint64_t, uint64_t>>& ranges);

// The V# that a linked table-call function's rows lead to: rows of the call table whose target
// is the function hold a pointer D, and the V# is read at D + buffer_offset. The most common V#
// wins (they normally agree); nullopt when no row of the function has a readable one.
std::optional<ShaderBufferResource> BufferedTableVsharp(uint64_t table_base, uint64_t table_size,
                                                        uint32_t row_stride, uint32_t pointer_offset,
                                                        const DescriptorSource::IndirectDescriptor::PointerTable& p,
                                                        const SrtRuntime& runtime) {
	// The call table and the V#s its rows lead to are shared by the passes of one split dispatch
	// (call_table_generation), otherwise by the resources of one pass. Reuse replays the ranges
	// the reads captured, so each pass's specialization reads are what reading would record.
	struct Lookup {
		uint64_t                                   function = 0;
		uint32_t                                   row_stride = 0, pointer_offset = 0, target_offset = 0,
		                                           buffer_offset = 0;
		std::optional<ShaderBufferResource>        result;
		std::vector<std::pair<uint64_t, uint64_t>> ranges;
		uint64_t                                   recorded_pass = 0;
	};
	struct TableCache {
		bool                  shared = false;
		uint64_t              scope = 0, base = 0, size = 0, recorded_pass = 0;
		std::vector<uint32_t> words;
		bool                  valid = false;
		std::vector<Lookup>   lookups;
		// Per row layout: the distinct (target function, nonzero pointer) pairs, sorted, so each
		// function's pointers are one sorted run.
		struct Index {
			uint32_t row_stride = 0, target_offset = 0, pointer_offset = 0;
			std::vector<std::pair<uint64_t, uint64_t>> pairs;
		};
		std::vector<Index> indexes;
	};
	// [diag] Reads of the call table and index builds, per 2 s.
	struct DiagIndex {
		uint64_t reads = 0, builds = 0, pairs = 0, rows = 0, lookups = 0;
		double   read_ms = 0.0, build_ms = 0.0, lookup_ms = 0.0;
		std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
	};
	thread_local DiagIndex diag;
	const bool             diag_on = Common::DiagTimingOn();
	const auto diag_ms = [](std::chrono::steady_clock::time_point since) {
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
	};
	if (diag_on) {
		if (const auto now = std::chrono::steady_clock::now(); now - diag.last > std::chrono::seconds(2)) {
			if (diag.reads != 0u)
				std::fprintf(stderr, "[diag] call table V# index 2s: %llu table reads %.1f ms, %llu index builds %.1f ms "
				             "(%llu rows with a pointer, %llu distinct pairs), %llu V# searches %.1f ms\n",
				             (unsigned long long)diag.reads, diag.read_ms, (unsigned long long)diag.builds, diag.build_ms,
				             (unsigned long long)diag.rows, (unsigned long long)diag.pairs,
				             (unsigned long long)diag.lookups, diag.lookup_ms);
			diag      = {};
			diag.last = now;
		}
	}
	thread_local TableCache cache;
	const bool shared = runtime.call_table_generation != 0u;
	const auto scope  = shared ? runtime.call_table_generation : g_materialize_pass;
	if (cache.shared != shared || cache.scope != scope || cache.base != table_base || cache.size != table_size) {
		// The words keep their storage: a split dispatch reads Wolverine's 5.76 MB table here, and a
		// fresh vector each time is a VirtualAlloc, 1400 page faults and a VirtualFree. The read
		// overwrites every word (a failed read leaves the cache invalid).
		const auto diag_read = std::chrono::steady_clock::now();
		cache.shared        = shared;
		cache.scope         = scope;
		cache.base          = table_base;
		cache.size          = table_size;
		cache.recorded_pass = g_materialize_pass;
		cache.lookups.clear();
		cache.indexes.clear();
		cache.words.resize(table_size / sizeof(uint32_t));
		cache.valid = ReadScalarTable(table_base, table_size, 0u, runtime, cache.words);
		if (diag_on) {
			diag.reads++;
			diag.read_ms += diag_ms(diag_read);
		}
	} else if (cache.recorded_pass != g_materialize_pass) {
		cache.recorded_pass = g_materialize_pass;
		if (cache.valid && t_capture_ranges != nullptr && !cache.words.empty())
			t_capture_ranges->emplace_back(table_base & AddressMask & ~uint64_t {3},
			                               cache.words.size() * sizeof(uint32_t));
	}
	if (!cache.valid || row_stride == 0u || (row_stride & 3u) != 0u) return std::nullopt;
	for (auto& lookup: cache.lookups) {
		if (lookup.function != p.function_address || lookup.row_stride != row_stride ||
		    lookup.pointer_offset != pointer_offset || lookup.target_offset != p.target_offset ||
		    lookup.buffer_offset != p.buffer_offset) continue;
		if (lookup.recorded_pass != g_materialize_pass) {
			lookup.recorded_pass = g_materialize_pass;
			if (t_capture_ranges != nullptr)
				t_capture_ranges->insert(t_capture_ranges->end(), lookup.ranges.begin(), lookup.ranges.end());
		}
		return lookup.result;
	}
	auto& lookup = cache.lookups.emplace_back(Lookup {.function = p.function_address, .row_stride = row_stride,
	    .pointer_offset = pointer_offset, .target_offset = p.target_offset, .buffer_offset = p.buffer_offset,
	    .recorded_pass = g_materialize_pass});
	auto index = std::ranges::find_if(cache.indexes, [&](const auto& candidate) {
		return candidate.row_stride == row_stride && candidate.target_offset == p.target_offset &&
		       candidate.pointer_offset == pointer_offset;
	});
	if (index == cache.indexes.end()) {
		const auto diag_build = std::chrono::steady_clock::now();
		auto& built = cache.indexes.emplace_back();
		built.row_stride     = row_stride;
		built.target_offset  = p.target_offset;
		built.pointer_offset = pointer_offset;
		// Tens of thousands of rows repeat a few pairs, so the rows go through an open-addressed set
		// (a pointer of 0 marks a free slot) and only the distinct pairs are kept and sorted. A list
		// per function of every row's pointer, sorted afterwards, cost half a ms per dispatch.
		thread_local std::vector<std::pair<uint64_t, uint64_t>> set;
		if (set.empty()) set.resize(size_t {1} << 13u);
		else std::ranges::fill(set, std::pair<uint64_t, uint64_t> {});
		const auto insert = [&](uint64_t target, uint64_t d) {
			const auto mask = set.size() - 1u;
			auto       hash = (target * 0x9E3779B97F4A7C15ull) ^ (d * 0xC2B2AE3D27D4EB4Full);
			for (size_t slot = (hash ^ (hash >> 29u)) & mask;; slot = (slot + 1u) & mask) {
				auto& entry = set[slot];
				if (entry.second == 0u) {
					entry = {target, d};
					return true;
				}
				if (entry.first == target && entry.second == d) return false;
			}
		};
		const auto row_words = row_stride / sizeof(uint32_t);
		const auto last      = std::max(p.target_offset, pointer_offset) / 4u + 1u;
		uint64_t   last_target = 0, last_d = 0, diag_rows = 0;
		for (size_t row = 0; (row + 1u) * row_words <= cache.words.size(); ++row) {
			if (row * row_words + last >= cache.words.size()) break;
			const auto* words = cache.words.data() + row * row_words;
			const auto d = (uint64_t {words[pointer_offset / 4u + 1u]} << 32u) | words[pointer_offset / 4u];
			if (d == 0u) continue;
			const auto target = ((uint64_t {words[p.target_offset / 4u + 1u]} << 32u) | words[p.target_offset / 4u]) &
			                    ~uint64_t {3};
			++diag_rows;
			if (d == last_d && target == last_target) continue;
			last_d      = d;
			last_target = target;
			if (!insert(target, d)) continue;
			built.pairs.emplace_back(target, d);
			if (built.pairs.size() * 2u > set.size()) {
				set.assign(set.size() * 2u, {});
				for (const auto& [known_target, known_d]: built.pairs) insert(known_target, known_d);
			}
		}
		std::ranges::sort(built.pairs);
		index = std::prev(cache.indexes.end());
		if (diag_on) {
			diag.builds++;
			diag.build_ms += diag_ms(diag_build);
			diag.rows += diag_rows;
			diag.pairs += built.pairs.size();
		}
	}
	// The function's pointers: its run of the sorted pairs.
	const auto diag_search = std::chrono::steady_clock::now();
	const auto run = std::ranges::equal_range(index->pairs, p.function_address, {}, &std::pair<uint64_t, uint64_t>::first);
	thread_local std::vector<uint64_t> pointers;
	pointers.clear();
	for (const auto& [target, d]: run) pointers.push_back(d);
	lookup.result = FindBufferedTableVsharp(pointers, p, runtime, lookup.ranges);
	if (diag_on) {
		diag.lookups++;
		diag.lookup_ms += diag_ms(diag_search);
	}
	return lookup.result;
}

// BufferedTableVsharp's search over the call table's words; ranges receives the V# reads.
std::optional<ShaderBufferResource> FindBufferedTableVsharp(
    std::span<const uint64_t> pointers, const DescriptorSource::IndirectDescriptor::PointerTable& p,
    const SrtRuntime& source, std::vector<std::pair<uint64_t, uint64_t>>& ranges) {
	struct Recorder {
		const SrtRuntime*                           inner;
		std::vector<std::pair<uint64_t, uint64_t>>* ranges;
		static bool Read(void* userdata, uint64_t address, std::span<uint32_t> values) {
			auto& self = *static_cast<Recorder*>(userdata);
			if (!self.inner->read_specialization_memory(self.inner->userdata, address, values)) return false;
			self.ranges->emplace_back(address, values.size_bytes());
			return true;
		}
	} recorder {&source, &ranges};
	auto runtime = source;
	runtime.userdata = &recorder;
	runtime.read_specialization_memory = source.read_specialization_memory != nullptr ? Recorder::Read : nullptr;
	std::vector<std::pair<uint64_t, uint64_t>> found; // (base, size) per readable V#
	for (const auto d: pointers) {
		std::array<uint32_t, 4> v {};
		if (!ReadScalarTable(d, UINT64_MAX, p.buffer_offset, runtime, v)) continue;
		ShaderBufferResource b;
		std::copy_n(v.begin(), 4u, b.fields);
		if (b.Base48() != 0u) found.emplace_back(b.Base48(), b.GetSize());
	}
	if (found.empty()) return std::nullopt;
	std::ranges::sort(found);
	std::pair<uint64_t, uint64_t> best = found.front();
	size_t best_count = 0, distinct = 0;
	for (size_t i = 0; i < found.size();) {
		size_t j = i;
		while (j < found.size() && found[j] == found[i]) ++j;
		++distinct;
		if (j - i > best_count) {
			best_count = j - i;
			best       = found[i];
		}
		i = j;
	}
	if (distinct > 1u) {
		static std::atomic<uint32_t> reports {0};
		if (reports.fetch_add(1) < 8u)
			std::fprintf(stderr,
			             "[diag] buffered table: function 0x%llx k=%u has %zu different V#s; using 0x%llx (%llu bytes)\n",
			             static_cast<unsigned long long>(p.function_address), p.buffer_offset, distinct,
			             static_cast<unsigned long long>(best.first), static_cast<unsigned long long>(best.second));
	}
	// Re-read the chosen V# whole (its other fields) from the first pointer that has it.
	for (const auto d: pointers) {
		std::array<uint32_t, 4> v {};
		if (!ReadScalarTable(d, UINT64_MAX, p.buffer_offset, runtime, v)) continue;
		ShaderBufferResource b;
		std::copy_n(v.begin(), 4u, b.fields);
		if (b.Base48() == best.first && b.GetSize() == best.second) return b;
	}
	return std::nullopt;
}

// [diag] Reports which ResolveSelectorKeys check rejected the selector.
bool SelectorFail(int line) {
	return SpecializationFail(fmt::format("[diag] ResolveSelectorKeys rejected at ResourceMaterialization.cpp:{}", line));
}

bool ResolveSelectorKeys(const ResourcePlan& program, const DescriptorSource::IndirectDescriptor& indirect,
                         const DescriptorValue& material_value, const SrtRuntime& runtime,
                         std::vector<uint32_t>& keys) {
	const auto* selector = &*indirect.selector;
	keys.clear();
	const auto read_selector = [&](uint64_t base, uint64_t size, uint64_t offset,
	                               std::span<uint32_t> words) {
		return selector->global ? ReadTable(base, size, offset, runtime, words)
		                        : ReadScalarTable(base, size, offset, runtime, words);
	};
	const auto read_keys = [&](uint64_t base, uint64_t size, uint64_t first,
	                           uint64_t step, uint64_t count) {
		keys.resize(count);
		if (count == 0u) return true;
		if (step == 4u) {
			return read_selector(base, size, first, keys);
		}
		if (step < 4u) return SelectorFail(__LINE__);
		for (uint64_t copied = 0; copied < count;) {
			const auto offset = first + copied * step;
			// Scalar reads align each strided offset independently.
			const auto bias = selector->global ? 0u : offset & 3u;
			const auto length = std::min(count - copied,
			    1u + (uint64_t {MaxIndirectDescriptorProbes - 1u} * 4u - bias) / step);
			keys.resize(count + (bias + (length - 1u) * step) / 4u + 1u);
			const auto batch = std::span(keys).subspan(count);
			if (!read_selector(base, size, offset, batch)) {
				keys.resize(count);
				return SelectorFail(__LINE__);
			}
			for (uint64_t index = 0; index < length; ++index)
				keys[copied + index] = batch[(bias + index * step) / 4u];
			copied += length;
		}
		keys.resize(count);
		return true;
	};
	// Reads the key of each record whose rank is set.
	const auto read_ranks = [&](uint64_t base, uint64_t size, uint64_t first, uint64_t step,
	                            uint32_t ranks) {
		keys.reserve(std::popcount(ranks));
		for (; ranks != 0u; ranks &= ranks - 1u) {
			const auto offset = first + std::countr_zero(ranks) * step;
			uint32_t key = 0;
			if (offset > UINT32_MAX || !read_selector(base, size, offset, {&key, 1})) return SelectorFail(__LINE__);
			keys.push_back(key);
		}
		return true;
	};
	if (selector->rows) {
		const auto& rows = *selector->rows;
		DescriptorValue count_value;
		ShaderBufferResource counts, material;
		if (!WalkedDescriptor(program, rows.source, count_value) ||
		    !DecodeBufferDescriptor(count_value, counts) ||
		    !DecodeBufferDescriptor(material_value, material) || selector->stride != 4u ||
		    selector->offset != 0u || rows.stride == 0u || (rows.stride & 3u) != 0u ||
		    counts.GetSize() / 4u > MaxIndirectDescriptorProbes) return SelectorFail(__LINE__);
		std::vector<uint32_t> lengths(counts.GetSize() / 4u);
		if (!ReadScalarTable(counts.Base48(), counts.GetSize(), 0u, runtime, lengths)) return SelectorFail(__LINE__);
		uint32_t total = 0;
		for (size_t row = 0; row < lengths.size(); ++row) {
			const auto length = lengths[row];
			if (length > MaxIndirectDescriptorProbes - total ||
			    (length != 0u && uint64_t {row} * rows.stride + uint64_t {length} * 4u >
			                         UINT32_MAX + 1ull)) return SelectorFail(__LINE__);
			total += length;
		}
		keys.reserve(total);
		std::vector<uint32_t> batch;
		for (size_t row = 0; row < lengths.size();) {
			if (lengths[row] == 0u) { ++row; continue; }
			const auto first = uint64_t {row} * rows.stride / 4u;
			auto end = first + lengths[row];
			size_t next = row + 1u;
			for (; next < lengths.size(); ++next) {
				if (lengths[next] == 0u) continue;
				const auto candidate_end =
				    std::max(end, uint64_t {next} * rows.stride / 4u + lengths[next]);
				if (candidate_end - first > MaxIndirectDescriptorProbes) break;
				end = candidate_end;
			}
			// Coalesce small gaps, but interpret only selected prefixes. The specialization
			// reader captures the entire fetched span for writable-alias rejection.
			batch.resize(end - first);
			if (!ReadScalarTable(material.Base48(), material.GetSize(), first * 4u, runtime, batch))
				return SelectorFail(__LINE__);
			for (; row < next; ++row) {
				if (lengths[row] == 0u) continue;
				const auto begin = batch.begin() + (uint64_t {row} * rows.stride / 4u - first);
				keys.insert(keys.end(), begin, begin + lengths[row]);
			}
		}
	} else if (selector->bitset) {
		ShaderBufferResource material;
		std::array<uint32_t, 8> storage {};
		const auto record_words = std::min<size_t>(selector->stride / 4u, storage.size());
		const auto masks = std::span(storage).first(record_words);
		uint32_t first = 0, count = 0;
		if (!DecodeBufferDescriptor(material_value, material) ||
		    !WalkedValue(program, indirect.selector_first, first) ||
		    !EvaluateIndirectCount(program, indirect, runtime, count) || count != masks.size() * 32u ||
		    selector->stride != masks.size_bytes() || selector->offset != 0u ||
		    material.Type() != 0u || material.Stride() != selector->stride ||
		    material.SwizzleEnabled() || material.AddTid() || material.OutOfBounds() != 0u ||
		    (material.Base48() & 3u) != 0u) return SelectorFail(__LINE__);
		if (material.Format() != Prospero::BufferFormat::kInvalid) {
			const auto words = material.GetSize() / sizeof(uint32_t);
			// Bitmap storage can grow with resolution while its candidate domain stays at 32 keys
			// per record word. Bound scratch memory, preserving each coherent read's capture.
			for (uint64_t first_word = 0; first_word < words; first_word += keys.size()) {
				keys.resize(std::min<uint64_t>(words - first_word, MaxIndirectDescriptorProbes));
				if (!ReadScalarTable(material.Base48(), material.GetSize(), first_word * 4u,
				                     runtime, keys)) return SelectorFail(__LINE__);
				for (size_t word = 0; word < keys.size(); ++word) masks[word % masks.size()] |= keys[word];
				if (std::ranges::all_of(masks, [](uint32_t mask) { return mask == UINT32_MAX; })) break;
			}
			keys.clear();
			for (uint32_t word = 0; word < masks.size(); ++word) {
				auto mask = masks[word];
				while (mask != 0u) {
					const auto rank = word * 32u + std::countr_zero(mask);
					keys.push_back(first + count - 1u - rank);
					mask &= mask - 1u;
				}
			}
		}
	} else if (!selector->byte_ranges.empty()) {
		if (material_value.dword_count != 2u) return SelectorFail(__LINE__);
		const auto base = (uint64_t {material_value.dwords[1]} << 32u) | material_value.dwords[0];
		std::array<bool, 256> selected {};
		for (const auto [offset, size]: selector->byte_ranges) {
			if (size > MaxIndirectDescriptorProbes || ((offset | size) & 3u) != 0u) return SelectorFail(__LINE__);
			keys.resize(size / 4u);
			if (!ReadScalarTable(base, UINT64_MAX, offset, runtime, keys)) return SelectorFail(__LINE__);
			for (const auto word: keys)
				for (uint32_t shift = 0; shift < 32u; shift += 8u)
					selected[(word >> shift) & 255u] = true;
		}
		keys.clear();
		for (uint32_t key = 0; key < selected.size(); ++key)
			if (selected[key]) keys.push_back(key);
	} else if (!indirect.selector_first.IsEmpty()) {
		ShaderBufferResource material;
		uint64_t             base = 0, size = UINT64_MAX;
		uint32_t             first = 0, count = 0;
		if (material_value.dword_count == 2u) {
			if (selector->stride == 0u) return SelectorFail(__LINE__);
			base = (uint64_t {material_value.dwords[1]} << 32u) | material_value.dwords[0];
		} else {
			if (!DecodeBufferDescriptor(material_value, material)) return SelectorFail(__LINE__);
			base = material.Base48();
			size = material.GetSize();
		}
		if (!WalkedValue(program, indirect.selector_first, first) ||
		    !EvaluateIndirectCount(program, indirect, runtime, count) || count > MaxIndirectDescriptorProbes)
			return SelectorFail(__LINE__);
		// SMEM uses its instruction's byte stride; V# stride only supplies its bounds.
		const auto step = selector->stride != 0u ? selector->stride : material.Stride();
		if (selector->stride == 0u &&
		    (material.Type() != 0u || material.SwizzleEnabled() || material.AddTid() ||
		     material.OutOfBounds() != 0u || uint64_t {selector->offset} + 4u > step ||
		     uint64_t {first} + count > material.NumRecords())) return SelectorFail(__LINE__);
		const auto last = count != 0u ? uint64_t {first} + count - 1u : 0u;
		if (last > UINT32_MAX) return SelectorFail(__LINE__);
		// Out-of-bounds scalar reads return zero.
		const auto end = count != 0u ? last * step + selector->offset + 4u : 0u;
		if (end > uint64_t {UINT32_MAX} + 1u) return SelectorFail(__LINE__);
		const auto start = uint64_t {first} * step + selector->offset;
		if (selector->ranks) {
			// A scan selects the ranks some word of its mask's address class sets.
			const auto& mask = *selector->ranks;
			DescriptorValue mask_value;
			ShaderBufferResource masks;
			if (count > 32u || !WalkedDescriptor(program, mask.source, mask_value) ||
			    !DecodeBufferDescriptor(mask_value, masks)) return SelectorFail(__LINE__);
			// Each chunk holds whole strides of the power-of-two class, or one of its words.
			const auto words = mask.stride / 4u;
			const auto chunk =
			    words <= MaxIndirectDescriptorProbes ? MaxIndirectDescriptorProbes : 1u;
			uint32_t ranks = 0;
			for (auto at = uint64_t {mask.offset}; at + 4u <= masks.GetSize();
			     at += uint64_t {std::max(chunk, words)} * 4u) {
				keys.resize(std::min<uint64_t>((masks.GetSize() - at) / 4u, chunk));
				if (!ReadScalarTable(masks.Base48(), masks.GetSize(), at, runtime, keys))
					return SelectorFail(__LINE__);
				for (size_t word = 0; word < keys.size(); word += words) ranks |= keys[word];
			}
			keys.clear();
			if (count < 32u) ranks &= (1u << count) - 1u;
			if (!read_ranks(base, size, start, step, ranks)) return SelectorFail(__LINE__);
		} else if (!read_keys(base, size, start, step, count)) {
			return SelectorFail(__LINE__);
		}
	} else if (!indirect.selector_mask.IsEmpty()) {
		uint32_t mask = 0;
		uint32_t count = 0;
		if (material_value.dword_count != 2u ||
		    !WalkedValue(program, indirect.selector_mask, mask) ||
		    !EvaluateIndirectCount(program, indirect, runtime, count) || count == 0u || count > 32u) {
			return SelectorFail(__LINE__);
		}
		if (count < 32u) mask &= (1u << count) - 1u;
		const auto material_base =
		    (static_cast<uint64_t>(material_value.dwords[1]) << 32u) | material_value.dwords[0];
		if (!read_ranks(material_base, UINT64_MAX, selector->offset, selector->stride, mask))
			return SelectorFail(__LINE__);
	} else if (selector->stride == 0u) {
		ShaderBufferResource material;
		if (!DecodeBufferDescriptor(material_value, material) ||
		    !CanReadIndexedSelector(material, selector->offset)) return SelectorFail(__LINE__);
		const auto records = material.NumRecords();
		if (material.Format() != Prospero::BufferFormat::kInvalid && records > selector->first_record &&
		    selector->offset < material.Stride() &&
		    !read_keys(material.Base48(), material.GetSize(),
		               uint64_t {selector->first_record} * material.Stride() + selector->offset,
		               uint64_t {selector->record_step} * material.Stride(),
		               (records - selector->first_record - 1u) / selector->record_step + 1u)) return SelectorFail(__LINE__);
		keys.push_back(0u); // Every out-of-bounds indexed load returns zero.
	} else {
		ShaderBufferResource material;
		if (!DecodeBufferDescriptor(material_value, material) || selector->stride < 4u ||
		    !std::has_single_bit(selector->stride) || (selector->offset & 3u) != 0u)
			return SelectorFail(__LINE__);
		// Empty selector bounds denote the complete U32 congruence class. SMEM
		// adds its aligned immediate after the dynamic offset, without U32 wrap.
		const auto domain_count = (uint64_t {1} << 32u) / selector->stride;
		const auto available = material.GetSize() > selector->offset
		    ? material.GetSize() - selector->offset : 0u;
		const auto count = std::min(domain_count,
		    available < 4u ? 0u : (available - 4u) / selector->stride + 1u);
		if (count > MaxIndirectDescriptorProbes ||
		    !read_keys(material.Base48(), material.GetSize(), selector->offset, selector->stride, count)) return SelectorFail(__LINE__);
		if (count < domain_count) keys.push_back(0u); // An out-of-bounds scalar read returns zero.
	}
	if (selector->byte_ranges.empty()) {
		for (auto& key: keys) {
			auto field = (key >> selector->bit_offset) & selector->bit_mask;
			if (field > selector->zero_above) field = 0u;
			key = std::min(field, selector->maximum);
		}
		if (selector->excluded) std::erase(keys, *selector->excluded);
		std::ranges::sort(keys);
		keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	}
	return true;
}

// The resident image heap is a sampled-image array: sampled images, and image loads that never
// write (a fetch from a sampled view reads the same texels, also of formats no storage view can
// take, such as block compression). KYTY_HEAP_IMAGE_LOADS=0 keeps loads out (old behavior).
[[nodiscard]] bool HeapReadable(const ImageResource& image) {
	static const bool loads = [] {
		const char* value = std::getenv("KYTY_HEAP_IMAGE_LOADS");
		return value == nullptr || value[0] != '0';
	}();
	if (image.resource_class == ImageResourceClass::Sampled) return true;
	return loads && image.resource_class == ImageResourceClass::Storage && !image.written && !image.atomic &&
	       !image.atomic64 && image.unfiltered_access_only;
}

// [diag] Time inside MaterializeIndirectDescriptor (accumulated by kind, see DiagMaterializeLinked).
thread_local double   g_diag_indirect_ms    = 0.0;
thread_local uint64_t g_diag_indirect_calls = 0;
thread_local uint32_t g_diag_resource_pc    = 0;          // first use of the resource being materialized
thread_local uint32_t g_diag_caller_end     = UINT32_MAX; // split passes: end of the caller's code
thread_local double   g_diag_indirect_caller_ms = 0.0;
thread_local bool     g_diag_indirect_dense = false; // the call took the buffered dense-table branch
thread_local double   g_diag_dense_ms = 0.0, g_diag_dense_caller_ms = 0.0;
thread_local uint64_t g_diag_dense_calls = 0, g_diag_dense_caller_calls = 0;
thread_local uint64_t g_diag_indirect_caller_calls = 0;
// [diag] Which branch each call took (by materialize kind), and the first slow calls of linked programs.
thread_local uint32_t g_diag_materialize_linked = 0; // 1 split pass, 2 other linked program
thread_local uint32_t t_diag_path = 0;
struct DiagPathStat {
	uint64_t calls = 0;
	double   ms    = 0.0;
};
thread_local std::array<std::array<DiagPathStat, 12>, 5> t_diag_paths {};

// Dense descriptor tables (a V#'s buffer of samplers or image T#s indexed at run time) are enumerated
// for every pass of a split material dispatch, which all bind the caller's same tables: about 80
// identical enumerations per dispatch, most of a pass's materialization. The result depends only on
// the table's words and how candidates are normalized, so it is kept per table and replayed while
// the words read now equal the remembered ones (validated by content, also across dispatches).
// KYTY_DENSE_MEMO=0 turns it off.
namespace {
struct DenseMemoKey {
	uint64_t base = 0, size = 0;
	uint32_t offset = 0, stride = 0, children = 0, read_dwords = 0, dword_count = 0, normalize = 0;
	bool     operator==(const DenseMemoKey&) const = default;
};
struct DenseMemoKeyHash {
	size_t operator()(const DenseMemoKey& k) const {
		uint64_t h = 0xcbf29ce484222325ull;
		for (const uint64_t v: {k.base, k.size, uint64_t {k.offset}, uint64_t {k.stride}, uint64_t {k.children},
		                        uint64_t {k.read_dwords}, uint64_t {k.dword_count}, uint64_t {k.normalize}})
			h = (h ^ v) * 0x100000001b3ull;
		return static_cast<size_t>(h);
	}
};
struct DenseMemo {
	std::vector<uint32_t>        span;       // the table words the candidates came from
	std::vector<DescriptorValue> candidates; // interned children, in ordinal order
	std::vector<uint32_t>        mapping;    // the mapping words after its length word
};
thread_local std::unordered_map<DenseMemoKey, DenseMemo, DenseMemoKeyHash> t_dense_memo;

// Keyed sampler tables (a selector's or a bounded table's keys pick descriptors from a table): their
// slots are read in one span instead of one guarded read per key, and the result is replayed while
// the span's words, the keys and the root equal the remembered ones. Draws materialize ~2M keys per
// 2 s this way in Wolverine's sprint section.
struct KeyedMemoKey {
	uint64_t base = 0, size = 0, first = 0;
	uint32_t span_words = 0, stride = 0, offset = 0, immediate = 0, read_dwords = 0, flags = 0;
	uint64_t keys_hash = 0;
	bool     operator==(const KeyedMemoKey&) const = default;
};
struct KeyedMemoKeyHash {
	size_t operator()(const KeyedMemoKey& k) const {
		uint64_t h = 0xcbf29ce484222325ull;
		for (const uint64_t v: {k.base, k.size, k.first, uint64_t {k.span_words}, uint64_t {k.stride},
		                        uint64_t {k.offset}, uint64_t {k.immediate}, uint64_t {k.read_dwords},
		                        uint64_t {k.flags}, k.keys_hash})
			h = (h ^ v) * 0x100000001b3ull;
		return static_cast<size_t>(h);
	}
};
struct KeyedMemo {
	std::vector<uint32_t>        span;
	std::vector<uint32_t>        keys;
	DescriptorValue              root_before;
	DescriptorValue              root_after;
	std::vector<DescriptorValue> candidates; // interned children, in ordinal order
	std::vector<uint32_t>        mapping;    // the mapping's key/ordinal pairs
	// Sampler heap: the pairs hold sampler groups and a default group follows them; false when
	// every key selects the root's own sampler (no mapping is kept then).
	bool                         heap_mapped = false;
};
// Dense sampler tables (every row of a bounded table) on the sampler heap: the rows are read in one
// span, and their groups replayed while the span's words are unchanged.
struct DenseSamplerKey {
	uint64_t base = 0, size = 0, first = 0, step = 0, count = 0;
	bool     operator==(const DenseSamplerKey&) const = default;
};
struct DenseSamplerKeyHash {
	size_t operator()(const DenseSamplerKey& k) const {
		uint64_t h = 0xcbf29ce484222325ull;
		for (const uint64_t v: {k.base, k.size, k.first, k.step, k.count}) h = (h ^ v) * 0x100000001b3ull;
		return static_cast<size_t>(h);
	}
};
struct DenseSamplerMemo {
	std::vector<uint32_t> span;
	std::vector<uint32_t> groups; // one per row; empty when every row is the null descriptor
};
thread_local std::unordered_map<DenseSamplerKey, DenseSamplerMemo, DenseSamplerKeyHash> t_dense_sampler_memo;
thread_local uint64_t t_sampler_heap_keyed = 0, t_sampler_heap_dense = 0, t_sampler_heap_refused = 0;

// Table-selected samplers through the sampler heap (IR::SamplerResource::heap). KYTY_SAMPLER_HEAP=0
// or the file C:/Dev/kyty_samplerheap_off binds candidate samplers per stage instead (other shader
// code: switching recompiles the shaders that select samplers).
bool SamplerHeapEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SAMPLER_HEAP");
		return value == nullptr || value[0] != '0';
	}();
	static std::atomic<int64_t> checked {0};
	static std::atomic<bool>    off {false};
	const auto now = Common::CoarseNowNs();
	if (auto last = checked.load(std::memory_order_relaxed);
	    now - last > 2'000'000'000ll && checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
		std::error_code ec;
		off.store(std::filesystem::exists("C:/Dev/kyty_samplerheap_off", ec), std::memory_order_relaxed);
	}
	return enabled && !off.load(std::memory_order_relaxed);
}
thread_local std::unordered_map<KeyedMemoKey, KeyedMemo, KeyedMemoKeyHash> t_keyed_memo;
thread_local uint64_t t_keyed_hits = 0, t_keyed_misses = 0, t_keyed_slow = 0;
thread_local uint64_t t_dense_memo_hits = 0, t_dense_memo_misses = 0;

bool DenseMemoEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DENSE_MEMO");
		return value == nullptr || value[0] != '0';
	}();
	// [diag] Run-time A/B: the file C:/Dev/kyty_densememo_off turns it off.
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_densememo_off");
	}
	return enabled && !off;
}
} // namespace

template <typename Specialization, typename Normalize>
bool MaterializeIndirectDescriptor(const ResourcePlan&                         program,
                                   uint32_t source_index,
                                   uint32_t resource_index, uint32_t dword_count, uint32_t read_dwords,
                                   const SrtRuntime& runtime, ResourceSnapshot& snapshot,
                                   std::vector<DescriptorValue>& descriptors,
                                   std::vector<Specialization>&  specializations,
                                   Normalize&& normalize, bool* validate_buffer_keys = nullptr) {
	// [diag] Sampler tables by path shape: bit 0 selector, 1 byte keys, 2 pointer table, 3 buffered
	// pointer, 4 explicit sources, 5 indexed pointer; calls and time per shape, every 2 s.
	struct DiagShape {
		uint32_t shape = 0;
		bool     on    = false;
		std::chrono::steady_clock::time_point start;
		double   resolve_ms = 0.0, loop_ms = 0.0;
		uint64_t keys       = 0;
		~DiagShape() {
			if (!on) return;
			thread_local std::array<std::pair<uint64_t, double>, 64> shapes {};
			thread_local double   resolve_total = 0.0, loop_total = 0.0;
			thread_local uint64_t keys_total    = 0;
			resolve_total += resolve_ms;
			loop_total += loop_ms;
			keys_total += keys;
			thread_local auto last = std::chrono::steady_clock::now();
			const auto now = std::chrono::steady_clock::now();
			shapes[shape].first++;
			shapes[shape].second += std::chrono::duration<double, std::milli>(now - start).count();
			if (now - last > std::chrono::seconds(2)) {
				std::string text;
				for (uint32_t i = 0; i < 64u; ++i)
					if (shapes[i].first != 0u) text += fmt::format(" [{:#x}: {} in {:.1f} ms]", i, shapes[i].first, shapes[i].second);
				std::fprintf(stderr, "[diag] sampler table shapes 2s:%s; selector resolve %.1f ms, key loop %.1f ms, %llu keys; "
				             "keyed memo %llu hits, %llu misses, %llu per-key; sampler heap: %llu keyed, %llu dense, %llu refused\n",
				             text.c_str(), resolve_total, loop_total, (unsigned long long)keys_total,
				             (unsigned long long)t_keyed_hits, (unsigned long long)t_keyed_misses,
				             (unsigned long long)t_keyed_slow, (unsigned long long)t_sampler_heap_keyed,
				             (unsigned long long)t_sampler_heap_dense, (unsigned long long)t_sampler_heap_refused);
				t_sampler_heap_keyed = t_sampler_heap_dense = t_sampler_heap_refused = 0;
				t_keyed_hits = t_keyed_misses = t_keyed_slow = 0;
				resolve_total = loop_total = 0.0;
				keys_total    = 0;
				shapes = {};
				last   = now;
			}
		}
	} diag_shape;
	if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Sampler>) {
		const auto& ind = *program.descriptor_sources[source_index].indirect_descriptor;
		diag_shape.on    = Common::DiagTimingOn();
		diag_shape.start = std::chrono::steady_clock::now();
		diag_shape.shape = (ind.selector ? 1u : 0u) | (IsBoundedDescriptorTable(program, ind) ? 2u : 0u) |
		                   (ind.pointer_table ? 4u : 0u) | (ind.pointer_table && ind.pointer_table->buffered ? 8u : 0u) |
		                   (!ind.sources.empty() ? 16u : 0u) | (ind.pointer_table && ind.pointer_table->indexed ? 32u : 0u);
	}
	struct DiagIndirect {
		bool on = Common::DiagTimingOn();
		std::chrono::steady_clock::time_point start = on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
		const uint64_t* base = nullptr;
		const uint64_t* size = nullptr;
		uint32_t        resource = 0, dwords = 0;
		~DiagIndirect() {
			if (!on) {
				t_diag_path = 0;
				return;
			}
			const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			auto& stat = t_diag_paths[std::min(g_diag_materialize_linked, 4u)][std::min(t_diag_path, 11u)];
			stat.calls++;
			stat.ms += ms;
			if (g_diag_materialize_linked == 2u && ms > 0.15) {
				static std::atomic<uint32_t> printed {0};
				if (printed.fetch_add(1) < 60u)
					std::fprintf(stderr, "[diag] slow indirect (other linked): %s %u path %u, %.2f ms, table 0x%llx size %llu, pc %u\n",
					             dwords == 8u ? "image" : dwords == 4u ? "buffer or sampler" : "other", resource, t_diag_path, ms,
					             static_cast<unsigned long long>(base != nullptr ? *base : 0u),
					             static_cast<unsigned long long>(size != nullptr ? *size : 0u), g_diag_resource_pc);
			}
			t_diag_path = 0;
			g_diag_indirect_ms += ms;
			g_diag_indirect_calls++;
			const bool caller = g_diag_resource_pc < g_diag_caller_end;
			if (caller) {
				g_diag_indirect_caller_ms += ms;
				g_diag_indirect_caller_calls++;
			}
			if (g_diag_indirect_dense) {
				g_diag_dense_ms += ms;
				g_diag_dense_calls++;
				if (caller) g_diag_dense_caller_ms += ms, g_diag_dense_caller_calls++;
			}
			g_diag_indirect_dense = false;
		}
	} diag_indirect;
	const auto& indirect = *program.descriptor_sources[source_index].indirect_descriptor;
	const auto  descriptor_bytes = read_dwords * sizeof(uint32_t);
	const auto& sources = indirect.sources;
	const auto* selector = indirect.selector ? &*indirect.selector : nullptr;
	const bool byte_keys = IsBoundedDescriptorTable(program, indirect);
	const bool buffer_selector = validate_buffer_keys != nullptr && byte_keys && selector != nullptr;
	const bool absolute_offsets = byte_keys && !buffer_selector;
	auto* selector_keys = selector != nullptr
	    ? &program.selector_keys[program.selector_groups[source_index]] : nullptr;
	auto& keys = selector_keys != nullptr ? selector_keys->values : program.material_keys;
	auto& byte_offsets = program.material_keys;
	const auto children_begin = descriptors.size();
	const auto root_resource = specializations[resource_index];
	// Candidates are interned through a hash map: tables reach tens of thousands of rows and
	// thousands of distinct descriptors, where a linear search per row dominated draw preparation.
	struct InternHash {
		size_t operator()(const DescriptorValue& value) const {
			uint64_t hash = 0xcbf29ce484222325ull ^ value.dword_count;
			for (uint32_t i = 0; i < value.dword_count; ++i) hash = (hash ^ value.dwords[i]) * 0x100000001b3ull;
			return static_cast<size_t>(hash);
		}
	};
	// Built on first use: MSVC's unordered_map allocates when constructed, and most resources never
	// intern a candidate (idea from the PaN1C27 fork, 8e758777).
	std::optional<std::unordered_map<DescriptorValue, uint32_t, InternHash>> interned;
	size_t                                                                   indexed = children_begin;
	const auto intern_candidate = [&](const DescriptorValue& candidate) {
		if (candidate == descriptors[resource_index]) return 0u;
		if (!interned) interned.emplace();
		// Other paths append children directly: index what they added (the first copy wins).
		for (; indexed < descriptors.size(); ++indexed)
			interned->try_emplace(descriptors[indexed], static_cast<uint32_t>(indexed - children_begin + 1u));
		const auto [found, inserted] =
		    interned->try_emplace(candidate, static_cast<uint32_t>(descriptors.size() - children_begin + 1u));
		if (inserted) {
			descriptors.push_back(candidate);
			++indexed;
			auto child = root_resource;
			child.indirect_root = resource_index;
			specializations.push_back(child);
		}
		return found->second;
	};
	uint64_t table_base = 0;
	uint64_t table_size = UINT64_MAX; // Scalar addresses have no buffer descriptor bounds.
	diag_indirect.base     = &table_base;
	diag_indirect.size     = &table_size;
	diag_indirect.resource = resource_index;
	diag_indirect.dwords   = dword_count;
	DescriptorValue table_value;
	ShaderBufferResource table;
	const auto failed = [&](std::string_view reason, std::string_view details = {}) {
		const auto* pointer = indirect.pointer_table ? &*indirect.pointer_table : nullptr;
		return SpecializationFail(fmt::format(
		    "indirect {} resource={} source={} table_source={} words={:08x},{:08x},{:08x},{:08x} "
		    "base={:#x} size={} type={} runtime_stride={} records={} swizzle={} addtid={} oob={} "
		    "maximum={} offset={} immediate={} record_bytes={} child_count={} child_stride={} "
		    "child_offset={} indexed_pointer={} candidates={} {}",
		    reason, resource_index, source_index, indirect.table_source,
		    table_value.dwords[0], table_value.dwords[1], table_value.dwords[2], table_value.dwords[3],
		    table_base, table_size, table.Type(), table.Stride(), table.NumRecords(),
		    table.SwizzleEnabled(), table.AddTid(), table.OutOfBounds(),
		    indirect.table_maximum ? fmt::format("{}", *indirect.table_maximum) : "none",
		    indirect.table_offset, indirect.table_immediate, indirect.table_record_bytes,
		    pointer != nullptr ? pointer->count : 1u, pointer != nullptr ? pointer->stride : 0u,
		    pointer != nullptr ? pointer->offset : 0u, pointer != nullptr && pointer->indexed,
		    descriptors.size(), details));
	};
	const auto read_failed = [&](std::string_view reason, uint32_t row, uint32_t child,
	                             uint64_t base, uint64_t offset, size_t bytes) {
		return failed(reason, fmt::format("row={} child={} read_base={:#x} read_offset={:#x} "
		                                 "read_address={:#x} requested_bytes={}", row, child, base, offset,
		    (base & AddressMask & ~uint64_t {3}) + (offset & ~uint64_t {3}), bytes));
	};
	const auto normalization_failed = [&](uint64_t offset, uint32_t key, uint64_t step,
	                                      std::string_view key_kind) {
		return failed("candidate", fmt::format("candidate_offset={:#x} {}={} stride={} step={}",
		    offset & ~uint64_t {3}, key_kind, key, indirect.table_stride, step));
	};
	if (sources.empty()) {
		if (selector == nullptr) keys.clear();
		DescriptorValue material_value;
		if (selector != nullptr && (byte_keys || !selector_keys->resolved) &&
		    !WalkedDescriptor(program, selector->source, material_value))
			return failed("[diag] selector source not walked",
			              fmt::format("selector_source={}", selector->source));
		if (!WalkedDescriptor(program, indirect.table_source, table_value))
			return failed("[diag] table source not walked");
		if (table_value.dword_count == 2u) {
			table_base = (static_cast<uint64_t>(table_value.dwords[1]) << 32u) | table_value.dwords[0];
			// A bounded address table's heap spans the slots of keys 0 through its maximum.
			if (byte_keys) {
				table_base += uint64_t {indirect.table_offset} + (indirect.table_immediate & ~3u);
				table_size = (uint64_t {*indirect.table_maximum} + 1u) * indirect.table_stride;
			}
		} else if (DecodeBufferDescriptor(table_value, table)) {
			table_base = table.Base48();
			table_size = table.GetSize();
		} else {
			return failed("[diag] table descriptor not an address or buffer",
			              fmt::format("table_dword_count={}", table_value.dword_count));
		}
		if (byte_keys && table_size > UINT32_MAX) return failed("table geometry");
		if (indirect.pointer_table && indirect.pointer_table->buffered) {
			// Buffered pointer: this function's rows lead to one V#, its descriptor table. The key
			// is the descriptor's byte offset in it: a fixed offset is one descriptor, a GPU-chosen
			// index makes the V#'s buffer a table (resident in the image heap where possible).
			const auto& p = *indirect.pointer_table;
			// [diag] One line per buffered resource: its V#, the mode it took and the time spent.
			struct DiagReport {
				uint32_t    resource = 0, dword_count = 0;
				uint64_t    base = 0, size = 0, entries = 0;
				const char* mode = "no V#";
				double      heap_ms = 0.0;
				size_t      kinds   = 0;
				std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
				~DiagReport() {
					static std::atomic<uint32_t> printed {0};
					const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
					if (printed.fetch_add(1) < 400u || ms > 50.0) {
						std::fprintf(stderr,
						             "[diag] buffered %s %u: V# 0x%llx size %llu, %s, %llu entries, %zu kinds, %.1f ms "
						             "(heap acquire %.1f ms)\n",
						             dword_count == 8u ? "image" : "sampler", resource,
						             static_cast<unsigned long long>(base), static_cast<unsigned long long>(size), mode,
						             static_cast<unsigned long long>(entries), kinds, ms, heap_ms);
						std::fflush(stderr);
					}
				}
			} diag {.resource = resource_index, .dword_count = dword_count};
			descriptors[resource_index] = {.dword_count = dword_count};
			t_diag_path = 1;
			const auto vsharp = BufferedTableVsharp(table_base, table_size, indirect.table_stride,
			                                        indirect.table_immediate, p, runtime);
			if (!vsharp) return true;
			const auto base = vsharp->Base48();
			const auto size = vsharp->GetSize();
			diag.base = base;
			diag.size = size;
			diag.mode = "single";
			diag.entries = 1;
			if (p.stride == 0u) {
				DescriptorValue candidate {.dword_count = dword_count};
				if (uint64_t {p.offset} + descriptor_bytes <= size &&
				    ReadScalarTable(base, size, p.offset, runtime, std::span(candidate.dwords).first(read_dwords)) &&
				    normalize(candidate))
					descriptors[resource_index] = candidate;
				return true;
			}
			const uint64_t count = size >= uint64_t {p.offset} + descriptor_bytes
			                           ? (size - p.offset - descriptor_bytes) / p.stride + 1u
			                           : 0u;
			diag.entries = count;
			diag.mode    = "dense";
			g_diag_indirect_dense = true;
			t_diag_path = 4;
			if (count == 0u) return true;
			if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Image>) {
				const auto&   image = program.info.images[resource_index];
				ImageHeapView view;
				const auto    heap_start = std::chrono::steady_clock::now();
				const bool    acquired =
				    dword_count == 8u && runtime.image_heap != nullptr &&
				    HeapReadable(image) && image.mip_mode != ImageMipMode::Dynamic &&
				    runtime.image_heap->Acquire({base, size, p.stride, p.offset, count, &image}, view);
				diag.heap_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - heap_start).count();
				if (acquired) {
					diag.mode  = "heap";
					t_diag_path = 2;
					diag.kinds = view.kinds.size();
					snapshot.specialization_reads.emplace_back(base, size);
					if (view.kinds.empty()) return true;
					auto root = root_resource;
					root.indirect_root           = resource_index;
					root.indirect_mapping_offset = static_cast<uint32_t>(snapshot.flattened_srt.size());
					root.heap                    = true;
					specializations[resource_index] = root;
					snapshot.flattened_srt.insert(snapshot.flattened_srt.end(),
					    {view.slot_count, static_cast<uint32_t>(view.slots), static_cast<uint32_t>(view.slots >> 32u),
					     static_cast<uint32_t>(view.feedback), static_cast<uint32_t>(view.feedback >> 32u)});
					for (const auto& kind: view.kinds) {
						descriptors.push_back(kind);
						specializations.push_back(root);
					}
					return true;
				}
			}
			// A dense mapping indexed by the key's dword (key >> 2), as for bounded tables.
			const auto children = std::min<uint64_t>(count, MaxIndirectDescriptorProbes);
			const auto words    = (uint64_t {p.offset} + (children - 1u) * p.stride) / sizeof(uint32_t) + 1u;
			const auto mapping_offset = snapshot.flattened_srt.size();
			snapshot.flattened_srt.resize(mapping_offset + 1u + words, 0u);
			snapshot.flattened_srt[mapping_offset] = static_cast<uint32_t>(words);
			// The slots are read in one piece (one recorded range) and interned through a hash map:
			// tables reach tens of thousands of slots, and per-slot reads and a linear search made
			// this the largest cost of a material dispatch. Unreadable spans fall back to per-slot
			// reads, which skip only the slots they cannot read.
			const auto first_offset = uint64_t {p.offset} & ~uint64_t {3};
			const auto span_words =
			    ((uint64_t {p.offset} + (children - 1u) * p.stride) & ~uint64_t {3}) / sizeof(uint32_t) -
			    first_offset / sizeof(uint32_t) + read_dwords;
			thread_local std::vector<uint32_t> span;
			span.assign(span_words, 0u);
			const bool bulk = ReadScalarTable(base, size, first_offset, runtime, span);
			if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Sampler>) {
				// Sampler heap: each slot's mapping word is its sampler group, and the root has no
				// candidates. Without it a table of N slots brought bit_ceil(N) padded candidates into
				// the stage (64, 128 ... 65536 samplers per pass), and the shader changed with N's
				// power of two. The root stays the null sampler (group 0), also for unreadable slots.
				if (bulk && SamplerHeapEnabled() && runtime.image_heap != nullptr &&
				    resource_index < program.info.samplers.size() && !program.info.samplers[resource_index].gather_lod) {
					const DenseMemoKey heap_key {base, size, p.offset, p.stride, static_cast<uint32_t>(children), read_dwords,
					                             dword_count, 1u | 64u};
					bool mapped = false;
					if (DenseMemoEnabled()) {
						if (const auto found = t_dense_memo.find(heap_key);
						    found != t_dense_memo.end() && found->second.span == span) {
							std::copy(found->second.mapping.begin(), found->second.mapping.end(),
							          snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u));
							mapped = true;
							t_dense_memo_hits++;
						}
					}
					if (!mapped) {
						bool refused = false;
						for (uint64_t child = 0; child < children && !refused; ++child) {
							const auto      offset = uint64_t {p.offset} + child * p.stride;
							const auto      first  = ((offset & ~uint64_t {3}) - first_offset) / sizeof(uint32_t);
							DescriptorValue candidate {.dword_count = dword_count};
							std::copy_n(span.begin() + static_cast<ptrdiff_t>(first), read_dwords, candidate.dwords.begin());
							if (!normalize(candidate) || candidate == descriptors[resource_index]) continue;
							uint32_t group = 0;
							if (!runtime.image_heap->SamplerGroup(candidate, group)) refused = true;
							else snapshot.flattened_srt[mapping_offset + 1u + offset / sizeof(uint32_t)] = group;
						}
						if (refused) {
							// The heap is full: this table keeps candidates (below).
							++t_sampler_heap_refused;
							std::fill(snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u),
							          snapshot.flattened_srt.end(), 0u);
						} else {
							mapped = true;
							if (DenseMemoEnabled()) {
								if (t_dense_memo.size() >= 1024u) t_dense_memo.clear();
								auto& memo = t_dense_memo[heap_key];
								memo.span  = span;
								memo.candidates.clear();
								memo.mapping.assign(snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u),
								                    snapshot.flattened_srt.end());
								t_dense_memo_misses++;
							}
						}
					}
					if (mapped) {
						++t_sampler_heap_dense;
						auto& root                      = specializations[resource_index];
						root.indirect_root              = resource_index;
						root.indirect_mapping_offset    = static_cast<uint32_t>(mapping_offset);
						root.indirect_search_iterations = 0u;
						root.heap                       = true;
						return true;
					}
				}
			}
			// Samplers are taken as read; image candidates are normalized from the image's own fields.
			constexpr bool memo_kind = std::is_same_v<Specialization, ResourceSpecialization::Sampler> ||
			                           std::is_same_v<Specialization, ResourceSpecialization::Image>;
			uint32_t normalize_signature = 1u;
			if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Image>) {
				const auto& image   = program.info.images[resource_index];
				normalize_signature = 2u | (image.r128 ? 4u : 0u) | (image.sample_access_only ? 8u : 0u) |
				                      (image.depth_compare ? 16u : 0u) | (byte_keys ? 32u : 0u) |
				                      (static_cast<uint32_t>(image.dimension) << 8u);
			}
			const bool memo_on = memo_kind && bulk && DenseMemoEnabled();
			const DenseMemoKey memo_key {base, size, p.offset, p.stride, static_cast<uint32_t>(children), read_dwords,
			                             dword_count, normalize_signature};
			bool replayed = false;
			if (memo_on) {
				if (const auto found = t_dense_memo.find(memo_key); found != t_dense_memo.end() && found->second.span == span) {
					const auto& memo = found->second;
					std::copy(memo.mapping.begin(), memo.mapping.end(),
					          snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u));
					for (const auto& candidate: memo.candidates) {
						descriptors.push_back(candidate);
						auto child          = root_resource;
						child.indirect_root = resource_index;
						specializations.push_back(child);
					}
					replayed = true;
					t_diag_path = 3;
					t_dense_memo_hits++;
				}
			}
			struct CandidateHash {
				size_t operator()(const DescriptorValue& value) const {
					uint64_t hash = 0xcbf29ce484222325ull ^ value.dword_count;
					for (uint32_t i = 0; i < value.dword_count; ++i) hash = (hash ^ value.dwords[i]) * 0x100000001b3ull;
					return static_cast<size_t>(hash);
				}
			};
			std::unordered_map<DescriptorValue, uint32_t, CandidateHash> ordinals;
			for (auto i = children_begin; i < descriptors.size(); ++i)
				ordinals.emplace(descriptors[i], static_cast<uint32_t>(i - children_begin + 1u));
			const auto intern = [&](const DescriptorValue& candidate) {
				if (candidate == descriptors[resource_index]) return 0u;
				const auto [found, inserted] =
				    ordinals.try_emplace(candidate, static_cast<uint32_t>(descriptors.size() - children_begin + 1u));
				if (inserted) {
					descriptors.push_back(candidate);
					auto child          = root_resource;
					child.indirect_root = resource_index;
					specializations.push_back(child);
				}
				return found->second;
			};
			for (uint64_t child = 0; !replayed && child < children; ++child) {
				const auto      offset = uint64_t {p.offset} + child * p.stride;
				DescriptorValue candidate {.dword_count = dword_count};
				if (bulk) {
					const auto first = ((offset & ~uint64_t {3}) - first_offset) / sizeof(uint32_t);
					std::copy_n(span.begin() + static_cast<ptrdiff_t>(first), read_dwords, candidate.dwords.begin());
				} else if (!ReadScalarTable(base, size, offset, runtime, std::span(candidate.dwords).first(read_dwords))) {
					continue;
				}
				if (!normalize(candidate)) continue;
				const auto ordinal = intern(candidate);
				if (ordinal != 0u) snapshot.flattened_srt[mapping_offset + 1u + offset / sizeof(uint32_t)] = ordinal;
			}
			if (memo_on && !replayed) {
				if (t_dense_memo.size() >= 1024u) t_dense_memo.clear();
				auto& memo = t_dense_memo[memo_key];
				memo.span  = span;
				memo.candidates.assign(descriptors.begin() + static_cast<ptrdiff_t>(children_begin), descriptors.end());
				memo.mapping.assign(snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u),
				                    snapshot.flattened_srt.end());
				t_dense_memo_misses++;
			}
			if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Sampler>) {
				// A sampler table's distinct samplers change as the game loads materials, and each
				// count would specialize (and compile) the program again. The candidates are runtime
				// data, so pad them to the table's slot count rounded up to a power of two (tables
				// grow too): the program then changes only when a table crosses one. Padding repeats
				// the root sampler.
				const auto capacity = std::bit_ceil(static_cast<uint64_t>(children));
				while (descriptors.size() - children_begin < capacity) {
					descriptors.push_back(descriptors[resource_index]);
					auto child          = root_resource;
					child.indirect_root = resource_index;
					specializations.push_back(child);
				}
			}
			if (descriptors.size() == children_begin) {
				snapshot.flattened_srt.resize(mapping_offset);
			} else {
				auto& root = specializations[resource_index];
				root.indirect_root              = resource_index;
				root.indirect_mapping_offset    = static_cast<uint32_t>(mapping_offset);
				root.indirect_search_iterations = 0u;
			}
			return true;
		}
		bool use_selector = selector != nullptr;
		if (absolute_offsets && selector != nullptr) {
			ShaderBufferResource material;
			if (!DecodeBufferDescriptor(material_value, material))
				return failed("[diag] selector material descriptor not a buffer",
				              fmt::format("material={:08x},{:08x},{:08x},{:08x} dword_count={}",
				                          material_value.dwords[0], material_value.dwords[1],
				                          material_value.dwords[2], material_value.dwords[3],
				                          material_value.dword_count));
			use_selector = CanReadIndexedSelector(material, selector->offset);
			if (use_selector && material.Format() != Prospero::BufferFormat::kInvalid &&
			    material.NumRecords() != 0u && selector->offset < material.Stride()) {
				const auto begin = material.Base48() + selector->offset;
				const std::array reads {std::pair {begin, uint64_t {material.NumRecords() - 1u} * material.Stride() + 4u}};
				for (uint32_t i = 0; i < program.info.buffers.size(); ++i) {
					const auto& buffer = program.info.buffers[i];
					if (!buffer.written) continue;
					if (program.descriptor_sources[buffer.source].indirect_descriptor ||
					    BufferWriteOverlaps(buffer, snapshot.buffers[i], reads)) {
						use_selector = false;
						break;
					}
				}
			}
		}
		const auto* pointer = indirect.pointer_table ? &*indirect.pointer_table : nullptr;
		const bool indexed_pointer = pointer != nullptr && pointer->indexed;
		const auto child_count = pointer != nullptr ? pointer->count : 1u;
		const bool affine = indirect.table_stride != 0u || indexed_pointer;
		const bool image_heap = dword_count == 8u && pointer == nullptr;
		uint64_t step = 0u, first = 0u, count = 0u;
		if (byte_keys && (!use_selector || buffer_selector)) {
			if (!indirect.table_scalar && table.Format() == Prospero::BufferFormat::kInvalid) {
				descriptors[resource_index] = {.dword_count = dword_count};
				t_diag_path = 8;
				return true;
			}
			if (indirect.table_record_bytes != 0u &&
			     (table.Type() != 0u || table.SwizzleEnabled() || table.AddTid() ||
			      table.OutOfBounds() != 0u || (table_base & 3u) != 0u ||
			      (table.Stride() & 3u) != 0u || table.Stride() < indirect.table_record_bytes))
				return failed("table geometry");
			uint64_t domain = indirect.table_maximum ? uint64_t {*indirect.table_maximum} + 1u
			                                       : uint64_t {1} << 32u;
			if (!indirect.key_count.IsEmpty()) {
				uint32_t key_count = 0u;
				if (!EvaluateIndirectCount(program, indirect, runtime, key_count))
					return failed("[diag] bounded table key count not evaluated");
				domain = std::min(domain, uint64_t {key_count});
			}
			if (indexed_pointer &&
			    (!indirect.table_maximum || table.Type() != 0u || table.SwizzleEnabled() || table.AddTid() ||
			     table.OutOfBounds() != 0u || (table_base & 3u) != 0u || (table.Stride() & 3u) != 0u ||
			     uint64_t {indirect.table_immediate} + 8u > table.Stride() ||
			     domain > table.NumRecords()))
				return failed("indexed pointer geometry", fmt::format("rows={}", domain));
			step = indexed_pointer ? table.Stride()
			    : indirect.table_maximum ? indirect.table_stride
			    : affine ? std::max(uint64_t {1} << std::countr_zero(indirect.table_stride), uint64_t {4})
			             : 4u;
			if (table_value.dword_count != 2u)
				first = ((indirect.table_maximum ? indirect.table_offset : indirect.table_offset % step) &
				         ~uint64_t {3}) + (indirect.table_immediate & ~3u);
			if (!indirect.table_maximum) domain /= step;
			count = table_size >= first + 4u
			    ? std::min((table_size - first - 4u) / step + 1u, domain)
			    : 0u;
			const bool too_many = count * child_count > MaxIndirectDescriptorProbes;
			// Keep a bounded buffer's complete GPU-selectable table whenever it fits.
			use_selector = buffer_selector && too_many;
			if (use_selector) *validate_buffer_keys = true;
			else if (child_count == 0u || (!image_heap && too_many))
				return failed("candidate count", fmt::format("rows={} limit={}", count, MaxIndirectDescriptorProbes));
		}
		if (byte_keys && !use_selector) {
			descriptors[resource_index] = {.dword_count = dword_count};
			t_diag_path = 7;
			if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Image>) {
				const auto& image = program.info.images[resource_index];
				// A resident heap maps slot words instead of materializing its entries.
				ImageHeapView view;
				const bool heap_eligible = image_heap && runtime.image_heap != nullptr && HeapReadable(image) &&
				                           image.mip_mode != ImageMipMode::Dynamic;
				const bool heap_acquired =
				    heap_eligible &&
				    runtime.image_heap->Acquire({table_base, table_size, step, first, count, &image}, view);
				if (!heap_acquired && count > 1024u) {
					static std::atomic<uint32_t> printed {0};
					if (printed.fetch_add(1) < 20u)
						std::fprintf(stderr,
						             "[diag] heap refused resource %u (%llu rows): eligible=%d (image_heap=%d heap=%d "
						             "class=%d written=%d atomic=%d unfiltered=%d mip=%d) acquire=%d base 0x%llx size %llu "
						             "step %llu first %llu\n",
						             resource_index, static_cast<unsigned long long>(count), heap_eligible ? 1 : 0,
						             image_heap ? 1 : 0, runtime.image_heap != nullptr ? 1 : 0,
						             static_cast<int>(image.resource_class), image.written ? 1 : 0, image.atomic ? 1 : 0,
						             image.unfiltered_access_only ? 1 : 0, static_cast<int>(image.mip_mode), 0,
						             static_cast<unsigned long long>(table_base), static_cast<unsigned long long>(table_size),
						             static_cast<unsigned long long>(step), static_cast<unsigned long long>(first));
				}
				// A written table of thousands of entries (a shader that stores into GPU-selected entries of
				// the game's whole texture table): specializing every candidate makes a new program whenever
				// the table streams (a ~1 s pipeline build each time), and binding them all costs GBs. Its
				// stores are dropped: the resource stays one null image. KYTY_TABLE_WRITE_SPECIALIZE=1 keeps
				// specializing them (old behavior).
				static const bool specialize_writes = [] {
					const char* value = std::getenv("KYTY_TABLE_WRITE_SPECIALIZE");
					return value != nullptr && value[0] == '1';
				}();
				if (!heap_acquired && !specialize_writes && image.written && count > 1024u) {
					t_diag_path = 6;
					static std::atomic<uint32_t> logged {0};
					if (logged.fetch_add(1) < 8u)
						std::fprintf(stderr, "[diag] written table resource %u (%llu rows): stores dropped (null image)\n",
						             resource_index, static_cast<unsigned long long>(count));
					return true;
				}
				if (heap_acquired) {
					t_diag_path = 5;
					snapshot.specialization_reads.emplace_back(table_base, table_size);
					if (view.kinds.empty()) return true;
					auto root = root_resource;
					root.indirect_root = resource_index;
					root.indirect_mapping_offset = static_cast<uint32_t>(snapshot.flattened_srt.size());
					root.heap = true;
					specializations[resource_index] = root;
					snapshot.flattened_srt.insert(snapshot.flattened_srt.end(),
					    {view.slot_count, static_cast<uint32_t>(view.slots), static_cast<uint32_t>(view.slots >> 32u),
					     static_cast<uint32_t>(view.feedback), static_cast<uint32_t>(view.feedback >> 32u)});
					for (const auto& kind: view.kinds) {
						descriptors.push_back(kind);
						specializations.push_back(root);
					}
					return true;
				}
			}
			if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Sampler>) {
				// Sampler heap: each row's mapping word is its sampler group; no candidates.
				const auto row_step  = affine ? step : uint64_t {4};
				const auto row_first = affine ? first : uint64_t {0};
				const auto span_bytes = count != 0u ? (count - 1u) * row_step + descriptor_bytes : uint64_t {0};
				if (pointer == nullptr && count != 0u && span_bytes <= 1024u * 1024u && (row_step & 3u) == 0u &&
				    (row_first & 3u) == 0u && SamplerHeapEnabled() && runtime.image_heap != nullptr &&
				    resource_index < program.info.samplers.size() && !program.info.samplers[resource_index].gather_lod) {
					thread_local std::vector<uint32_t> span;
					span.assign(span_bytes / 4u, 0u);
					const auto captured_before = t_capture_ranges != nullptr ? t_capture_ranges->size() : 0u;
					if (ReadScalarTable(table_base, table_size, row_first, runtime, span)) {
						// Record the reads the per-row loop would have: one range per readable row.
						if (t_capture_ranges != nullptr && t_capture_ranges->size() == captured_before + 1u) {
							t_capture_ranges->pop_back();
							const auto base = table_base & AddressMask & ~uint64_t {3};
							for (uint64_t word = 0; word < count; ++word) {
								const auto offset = row_first + word * row_step;
								const auto words  = offset < table_size
								                        ? std::min<uint64_t>(read_dwords, (table_size - offset) / 4u)
								                        : uint64_t {0};
								if (words != 0u) t_capture_ranges->emplace_back(base + offset, words * 4u);
							}
						}
						const DenseSamplerKey memo_key {table_base, table_size, row_first, row_step, count};
						auto                  found = t_dense_sampler_memo.find(memo_key);
						bool                  usable = found != t_dense_sampler_memo.end() && found->second.span == span;
						if (!usable) {
							std::vector<uint32_t> groups(count, 0u);
							bool                  any = false, refused = false;
							for (uint64_t word = 0; word < count && !refused; ++word) {
								DescriptorValue candidate {.dword_count = dword_count};
								const auto      first_word = word * row_step / 4u;
								std::copy_n(span.begin() + static_cast<ptrdiff_t>(first_word),
								            std::min<size_t>(read_dwords, span.size() - first_word), candidate.dwords.begin());
								if (!normalize(candidate))
									return normalization_failed(row_first + word * row_step, static_cast<uint32_t>(word), step,
									                            indirect.table_maximum ? "key" : "probe");
								if (candidate == descriptors[resource_index]) continue; // the null root: group 0
								uint32_t group = 0;
								if (!runtime.image_heap->SamplerGroup(candidate, group)) refused = true;
								groups[word] = group;
								any |= group != 0u;
							}
							if (refused) {
								++t_sampler_heap_refused;
							} else {
								if (t_dense_sampler_memo.size() >= 4096u) t_dense_sampler_memo.clear();
								auto& memo = t_dense_sampler_memo[memo_key];
								memo.span  = span;
								if (any) memo.groups = std::move(groups);
								else memo.groups.clear();
								found  = t_dense_sampler_memo.find(memo_key);
								usable = true;
							}
						}
						if (usable) {
							++t_sampler_heap_dense;
							const auto& groups = found->second.groups;
							if (!groups.empty()) {
								const auto mapping_offset = snapshot.flattened_srt.size();
								snapshot.flattened_srt.push_back(static_cast<uint32_t>(groups.size()));
								snapshot.flattened_srt.insert(snapshot.flattened_srt.end(), groups.begin(), groups.end());
								auto& root                      = specializations[resource_index];
								root.indirect_root              = resource_index;
								root.indirect_mapping_offset    = static_cast<uint32_t>(mapping_offset);
								root.indirect_search_iterations = 0u;
								root.heap                       = true;
							}
							return true;
						}
					}
				}
			}
			// Affine SMEM offsets wrap in U32 before adding the aligned immediate.
			// Image heaps retain one bulk snapshot and their absolute byte-offset mapping.
			auto& heap_words = program.material_keys;
			if (image_heap) {
				heap_words.resize(table_size / 4u);
				if (!ReadScalarTable(table_base, table_size, 0u, runtime, heap_words))
					return read_failed("image heap read", 0u, 0u, table_base, 0u, heap_words.size() * sizeof(uint32_t));
			}
			const auto mapping_offset = snapshot.flattened_srt.size();
			snapshot.flattened_srt.resize(mapping_offset + 2u, 0u);
			for (uint32_t word = 0; word < count; ++word) {
				const auto table_offset = affine ? first + word * step : uint64_t {word} * 4u;
				uint64_t pointer_base = 0u;
				if (pointer != nullptr) {
					std::array<uint32_t, 2> address {};
					if (!ReadScalarTable(table_base, table_size, table_offset, runtime, address))
						return read_failed("parent pointer read", word, 0u, table_base, table_offset, sizeof(address));
					pointer_base = (uint64_t {address[1]} << 32u) | address[0];
				}
				// [[D + k] + child * stride + c]: each row's V# is read once; a row without a
				// pointer, or a child past the V#'s buffer, leaves a null descriptor.
				// Rows of a large table that are not filled in yet can hold pointers to memory that
				// cannot be read; their candidates stay null instead of failing the program.
				ShaderBufferResource buffer;
				if (pointer != nullptr && pointer->buffered && pointer_base != 0u) {
					std::array<uint32_t, 4> vsharp {};
					if (ReadScalarTable(pointer_base, UINT64_MAX, pointer->buffer_offset, runtime, vsharp))
						std::copy_n(vsharp.begin(), 4u, buffer.fields);
				}
				for (uint32_t child = 0; child < child_count; ++child) {
					DescriptorValue candidate {.dword_count = dword_count};
					if (pointer != nullptr && pointer->buffered) {
						const auto read_offset = uint64_t {child} * pointer->stride + pointer->offset;
						if (buffer.Base48() != 0u && read_offset + descriptor_bytes <= buffer.GetSize() &&
						    !ReadScalarTable(buffer.Base48(), buffer.GetSize(), read_offset, runtime,
						                     std::span(candidate.dwords).first(read_dwords)))
							candidate.dwords.fill(0u);
					} else if (pointer != nullptr) {
						if (!ReadScalarTable(pointer_base, UINT64_MAX,
						        uint64_t {child} * pointer->stride + pointer->offset, runtime,
						        std::span(candidate.dwords).first(read_dwords)))
							return read_failed("child descriptor read", word, child, pointer_base,
							    uint64_t {child} * pointer->stride + pointer->offset, descriptor_bytes);
					} else if (!image_heap) {
						if (!ReadScalarTable(table_base, table_size, table_offset, runtime,
						                     std::span(candidate.dwords).first(read_dwords)))
							return read_failed("[diag] bounded table entry read", word, child, table_base,
							                   table_offset, descriptor_bytes);
					} else {
						const auto table_word = table_offset / 4u;
						std::copy_n(heap_words.begin() + table_word,
						            std::min<size_t>(read_dwords, heap_words.size() - table_word),
						            candidate.dwords.begin());
					}
					if (!normalize(candidate))
						return normalization_failed(table_offset, word, step,
						                            indirect.table_maximum ? "key" : "probe");
					const auto ordinal = intern_candidate(candidate);
					if (ordinal == 0u) continue;
					const auto mapping_word = image_heap ? table_offset / 4u : word * child_count + child;
					snapshot.flattened_srt.resize(mapping_offset + 2u + mapping_word, 0u);
					snapshot.flattened_srt[mapping_offset + 1u + mapping_word] = ordinal;
				}
			}

			if (descriptors.size() == children_begin) {
				snapshot.flattened_srt.resize(mapping_offset);
			} else {
				snapshot.flattened_srt[mapping_offset] =
				    static_cast<uint32_t>(snapshot.flattened_srt.size() - mapping_offset - 1u);
				auto& root = specializations[resource_index];
				root.indirect_root = resource_index;
				root.indirect_mapping_offset = static_cast<uint32_t>(mapping_offset);
				root.indirect_search_iterations = 0u;
			}
			return true;
		}
		if (selector == nullptr) {
			uint32_t key_count = 0;
			uint32_t first_key = 0;
			if (!EvaluateIndirectCount(program, indirect, runtime, key_count))
				return failed("[diag] key count not evaluated (no selector)");
			if (!indirect.selector_first.IsEmpty() && !WalkedValue(program, indirect.selector_first, first_key))
				return failed("[diag] first key not walked (no selector)");
			if (indirect.table_stride == 0u || key_count > MaxIndirectDescriptorProbes ||
			    (indirect.selector_first.IsEmpty() && key_count != 0u &&
			         uint64_t {indirect.table_offset} + indirect.table_immediate +
			         uint64_t {key_count - 1u} * indirect.table_stride + descriptor_bytes >
			             UINT32_MAX + 1ull)) {
				return failed("[diag] key range rejected (no selector)",
				              fmt::format("table_stride={} key_count={} first_key={} limit={}",
				                          indirect.table_stride, key_count, first_key,
				                          MaxIndirectDescriptorProbes));
			}
			keys.resize(key_count);
			std::iota(keys.begin(), keys.end(), first_key);
			if (!keys.empty() && keys.back() < keys.front())
				std::rotate(keys.begin(), keys.begin() + (UINT32_MAX - first_key + 1ull), keys.end());
			if (indirect.workgroup_shift != 0u) {
				for (auto& key: keys)
					key = static_cast<uint32_t>(uint64_t {key} * indirect.workgroup_multiplier >>
					                            indirect.workgroup_shift);
				keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
			}
		} else {
			if (!indirect.selector_mask.IsEmpty() && table_value.dword_count != 2u)
				return failed("[diag] masked selector needs an address table",
				              fmt::format("table_dword_count={}", table_value.dword_count));
			if (!selector_keys->resolved) {
				// [fallback] A selector too large to scan still picks from a bounded table, so
				// take every table entry as a candidate. Left unresolved: the keys depend on this
				// table's geometry, and other tables of the selector group resolve their own.
				const auto first_entry = uint64_t {indirect.table_offset & ~3u} + (indirect.table_immediate & ~3u);
				const bool bounded_table = table_value.dword_count == 4u && table_size != UINT64_MAX &&
				                           indirect.table_stride != 0u &&
				                           table_size >= first_entry + descriptor_bytes;
				const auto table_entries = bounded_table
				    ? (table_size - first_entry - descriptor_bytes) / indirect.table_stride + 1u : 0u;
				const auto diag_resolve = std::chrono::steady_clock::now();
				const bool diag_resolved = ResolveSelectorKeys(program, indirect, material_value, runtime, keys);
				diag_shape.resolve_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - diag_resolve).count();
				if (diag_resolved) {
					selector_keys->resolved = true;
				} else if (bounded_table && table_entries <= MaxIndirectDescriptorProbes) {
					// [diag] KYTY_DIAG_FALLBACK_SINGLE=1 keeps only entry 0, to test whether the
					// many-way selection is what hangs the GPU. Textures will be wrong with it on.
					static const bool single_candidate = [] {
						const char* value = std::getenv("KYTY_DIAG_FALLBACK_SINGLE");
						return value != nullptr && value[0] == '1';
					}();
					const auto fallback_entries = single_candidate ? uint64_t {1} : table_entries;
					keys.resize(fallback_entries);
					std::iota(keys.begin(), keys.end(), 0u);
					++g_diag_selector_fallbacks;
					static std::atomic<uint64_t> printed_fallbacks {0};
					if (DiagShouldPrint(printed_fallbacks))
					std::fprintf(stderr,
					             "[diag] selector fallback%s: resource=%u source=%u uses %u of %u entries of its "
					             "table (stride %u, %llu bytes)\n",
					             single_candidate ? " (single)" : "", resource_index, source_index,
					             static_cast<uint32_t>(fallback_entries), static_cast<uint32_t>(table_entries),
					             indirect.table_stride, static_cast<unsigned long long>(table_size));
				} else {
					return failed("[diag] selector keys not resolved",
					              fmt::format("selector_source={} selector_stride={} selector_offset={} "
					                          "selector_maximum={} bitset={} global={} rows={} byte_ranges={} "
					                          "ranks={} has_first={} has_mask={} has_key_count={} "
					                          "material={:08x},{:08x},{:08x},{:08x} material_dwords={}",
					                          selector->source, selector->stride, selector->offset,
					                          selector->maximum, selector->bitset, selector->global,
					                          selector->rows.has_value(), selector->byte_ranges.size(),
					                          selector->ranks.has_value(), !indirect.selector_first.IsEmpty(),
					                          !indirect.selector_mask.IsEmpty(), !indirect.key_count.IsEmpty(),
					                          material_value.dwords[0], material_value.dwords[1],
					                          material_value.dwords[2], material_value.dwords[3],
					                          material_value.dword_count));
				}
			}
		}
		if (absolute_offsets) {
			// Keep cached selector values independent of each destination table's
			// U32 arithmetic, and use the same byte keys as the full-heap GPU path.
			byte_offsets.clear();
			byte_offsets.reserve(keys.size());
			for (const auto key: keys) {
				const auto offset = uint64_t {(key * indirect.table_stride + indirect.table_offset) & ~3u} +
				                    (indirect.table_immediate & ~3u);
				byte_offsets.push_back(offset <= UINT32_MAX ? static_cast<uint32_t>(offset) : UINT32_MAX);
			}
			std::ranges::sort(byte_offsets);
			byte_offsets.erase(std::unique(byte_offsets.begin(), byte_offsets.end()), byte_offsets.end());
		}
	}

	t_diag_path = 9;
	const auto mapping_offset = snapshot.flattened_srt.size();
	const auto selected_keys = absolute_offsets ? std::span<const uint32_t>(byte_offsets)
	                                           : std::span<const uint32_t>(keys);
	const auto key_count = sources.empty() ? selected_keys.size() : sources.size();
	snapshot.flattened_srt.resize(mapping_offset + 1u + key_count * 2u);
	snapshot.flattened_srt[mapping_offset] = static_cast<uint32_t>(key_count);
	const auto diag_loop = std::chrono::steady_clock::now();
	struct DiagLoop {
		DiagShape& shape;
		std::chrono::steady_clock::time_point start;
		~DiagLoop() { shape.loop_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
	} diag_loop_scope {diag_shape, diag_loop};
	diag_shape.keys += key_count;
	// Samplers keyed into a table: one span read, and a replay while it is unchanged (see KeyedMemo).
	bool keyed_done = false;
	if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Sampler>) {
		if (sources.empty() && key_count >= 2u && DenseMemoEnabled() && descriptors.size() == children_begin) {
			const auto offset_of = [&](uint32_t key) {
				return absolute_offsets ? uint64_t {key}
				                        : uint64_t {(key * indirect.table_stride + indirect.table_offset) & ~3u} +
				                              (indirect.table_immediate & ~3u);
			};
			uint64_t low = UINT64_MAX, high = 0;
			for (uint32_t entry = 0; entry < key_count; ++entry) {
				const auto key = selected_keys[entry];
				if (absolute_offsets && key == UINT32_MAX) continue;
				const auto offset = offset_of(key);
				low  = std::min(low, offset);
				high = std::max(high, offset);
			}
			const auto span_bytes = low <= high ? high - low + descriptor_bytes : 0u;
			thread_local std::vector<uint32_t> span;
			if (span_bytes != 0u && span_bytes <= 256u * 1024u) {
				span.assign(span_bytes / 4u, 0u);
				const auto captured_before = t_capture_ranges != nullptr ? t_capture_ranges->size() : 0u;
				if (ReadScalarTable(table_base, table_size, low, runtime, span)) {
					// Record the reads the per-key loop would have: one range per readable key.
					if (t_capture_ranges != nullptr && t_capture_ranges->size() == captured_before + 1u) {
						t_capture_ranges->pop_back();
						const auto base = table_base & AddressMask & ~uint64_t {3};
						for (uint32_t entry = 0; entry < key_count; ++entry) {
							const auto key = selected_keys[entry];
							if (absolute_offsets && key == UINT32_MAX) continue;
							const auto offset = offset_of(key);
							const auto words  = offset < table_size
							                        ? std::min<uint64_t>(read_dwords, (table_size - offset) / 4u)
							                        : uint64_t {0};
							if (words != 0u) t_capture_ranges->emplace_back(base + offset, words * 4u);
						}
					}
					uint64_t keys_hash = 0xcbf29ce484222325ull;
					for (uint32_t entry = 0; entry < key_count; ++entry)
						keys_hash = (keys_hash ^ selected_keys[entry]) * 0x100000001b3ull;
					// Sampler heap: the pairs hold each key's sampler group, a default group follows
					// them, and no candidates are bound. The heap can refuse a group when it is full:
					// the table is then materialized with candidates (second round).
					bool use_heap = SamplerHeapEnabled() && runtime.image_heap != nullptr &&
					                resource_index < program.info.samplers.size() &&
					                !program.info.samplers[resource_index].gather_lod;
					bool heap_mapped = false;
					for (;;) {
					const KeyedMemoKey memo_key {table_base, table_size, low, static_cast<uint32_t>(span.size()),
					                             indirect.table_stride, indirect.table_offset, indirect.table_immediate,
					                             read_dwords,
					                             (absolute_offsets ? 1u : 0u) | (byte_keys ? 2u : 0u) |
					                                 (buffer_selector ? 4u : 0u) | (use_heap ? 8u : 0u) | (dword_count << 8u),
					                             keys_hash};
					const auto found = t_keyed_memo.find(memo_key);
					if (found != t_keyed_memo.end() && found->second.span == span &&
					    found->second.root_before == descriptors[resource_index] &&
					    std::ranges::equal(found->second.keys, selected_keys)) {
						const auto& memo = found->second;
						descriptors[resource_index] = memo.root_after;
						for (const auto& candidate: memo.candidates) {
							descriptors.push_back(candidate);
							auto child          = root_resource;
							child.indirect_root = resource_index;
							specializations.push_back(child);
						}
						snapshot.flattened_srt.resize(mapping_offset + 1u + memo.mapping.size());
						std::copy(memo.mapping.begin(), memo.mapping.end(),
						          snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u));
						heap_mapped = memo.heap_mapped;
						++t_keyed_hits;
					} else if (use_heap) {
						const auto root_before = descriptors[resource_index];
						snapshot.flattened_srt.resize(mapping_offset + 2u + key_count * 2u);
						uint32_t default_group = 0;
						bool     varied = false, refused = false;
						for (uint32_t entry = 0; entry < key_count; ++entry) {
							const auto      key = selected_keys[entry];
							DescriptorValue candidate;
							candidate.dword_count = dword_count;
							if (!(absolute_offsets && key == UINT32_MAX)) {
								const auto first = (offset_of(key) - low) / 4u;
								std::copy_n(span.begin() + static_cast<ptrdiff_t>(first), read_dwords, candidate.dwords.begin());
							}
							if (!normalize(candidate))
								return normalization_failed(offset_of(key), key, indirect.table_stride, "key");
							uint32_t group = 0;
							if (!runtime.image_heap->SamplerGroup(candidate, group)) {
								refused = true;
								break;
							}
							// As without the heap: the first key's sampler is the root's own (keys the
							// mapping does not list select it); a bounded table's root stays null.
							if (entry == 0 && !byte_keys) {
								descriptors[resource_index] = candidate;
								default_group               = group;
							}
							varied |= group != default_group;
							snapshot.flattened_srt[mapping_offset + 1u + entry * 2u] = buffer_selector ? key * 4u : key;
							snapshot.flattened_srt[mapping_offset + 2u + entry * 2u] = group;
						}
						if (refused) {
							++t_sampler_heap_refused;
							descriptors[resource_index] = root_before;
							snapshot.flattened_srt.resize(mapping_offset + 1u + key_count * 2u);
							use_heap = false;
							continue;
						}
						snapshot.flattened_srt[mapping_offset + 1u + key_count * 2u] = default_group;
						heap_mapped = varied;
						if (t_keyed_memo.size() >= 4096u) t_keyed_memo.clear();
						auto& memo       = t_keyed_memo[memo_key];
						memo.span        = span;
						memo.keys.assign(selected_keys.begin(), selected_keys.end());
						memo.root_before = root_before;
						memo.root_after  = descriptors[resource_index];
						memo.candidates.clear();
						memo.mapping.assign(snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u),
						                    snapshot.flattened_srt.end());
						memo.heap_mapped = heap_mapped;
						++t_keyed_misses;
					} else {
						const auto root_before = descriptors[resource_index];
						for (uint32_t entry = 0; entry < key_count; ++entry) {
							const auto      key = selected_keys[entry];
							DescriptorValue candidate;
							candidate.dword_count = dword_count;
							if (!(absolute_offsets && key == UINT32_MAX)) {
								const auto first = (offset_of(key) - low) / 4u;
								std::copy_n(span.begin() + static_cast<ptrdiff_t>(first), read_dwords, candidate.dwords.begin());
							}
							if (!normalize(candidate))
								return normalization_failed(offset_of(key), key, indirect.table_stride, "key");
							uint32_t ordinal = 0;
							if (entry == 0 && !byte_keys) {
								descriptors[resource_index] = candidate;
							} else {
								ordinal = intern_candidate(candidate);
							}
							snapshot.flattened_srt[mapping_offset + 1u + entry * 2u] = buffer_selector ? key * 4u : key;
							snapshot.flattened_srt[mapping_offset + 2u + entry * 2u] = ordinal;
						}
						if (t_keyed_memo.size() >= 4096u) t_keyed_memo.clear();
						auto& memo       = t_keyed_memo[memo_key];
						memo.span        = span;
						memo.keys.assign(selected_keys.begin(), selected_keys.end());
						memo.root_before = root_before;
						memo.root_after  = descriptors[resource_index];
						memo.candidates.assign(descriptors.begin() + static_cast<ptrdiff_t>(children_begin), descriptors.end());
						memo.mapping.assign(snapshot.flattened_srt.begin() + static_cast<ptrdiff_t>(mapping_offset + 1u),
						                    snapshot.flattened_srt.begin() +
						                        static_cast<ptrdiff_t>(mapping_offset + 1u + key_count * 2u));
						memo.heap_mapped = false;
						++t_keyed_misses;
					}
					break;
					}
					keyed_done = true;
					if (use_heap) {
						++t_sampler_heap_keyed;
						if (heap_mapped) {
							auto& root                      = specializations[resource_index];
							root.indirect_root              = resource_index;
							root.indirect_mapping_offset    = static_cast<uint32_t>(mapping_offset);
							root.indirect_search_iterations = std::bit_width(key_count);
							root.heap                       = true;
						} else {
							snapshot.flattened_srt.resize(mapping_offset);
						}
						return true;
					}
				}
			}
			if (!keyed_done) ++t_keyed_slow;
		}
	}
	for (uint32_t entry = 0; !keyed_done && entry < key_count; ++entry) {
		const auto key = sources.empty() ? selected_keys[entry] : entry;
		uint64_t table_offset = 0;
		DescriptorValue candidate;
		candidate.dword_count = dword_count;
		if (sources.empty()) {
			table_offset = absolute_offsets ? key
			    : uint64_t {(key * indirect.table_stride + indirect.table_offset) & ~3u} +
			          (indirect.table_immediate & ~3u);
			if (!(absolute_offsets && key == UINT32_MAX) &&
			    !ReadScalarTable(table_base, table_size, table_offset, runtime,
			                     std::span(candidate.dwords).first(read_dwords))) {
				return read_failed("table descriptor read", key, 0u, table_base, table_offset, descriptor_bytes);
			}
		} else if (!WalkedDescriptor(program, sources[entry], candidate)) {
			return failed("[diag] listed source not walked",
			              fmt::format("entry={} source={}", entry, sources[entry]));
		}
		if (!normalize(candidate))
			return normalization_failed(table_offset, key, indirect.table_stride, "key");
		uint32_t ordinal = 0;
		if (entry == 0 && !byte_keys) {
			descriptors[resource_index] = candidate;
		} else {
			ordinal = intern_candidate(candidate);
		}
		// Bounded buffer selections use a DWORD offset in both dense and sparse mappings.
		snapshot.flattened_srt[mapping_offset + 1u + entry * 2u] = buffer_selector ? key * 4u : key;
		snapshot.flattened_srt[mapping_offset + 2u + entry * 2u] = ordinal;
	}
	if (descriptors.size() == children_begin) {
		snapshot.flattened_srt.resize(mapping_offset);
	} else {
		auto& root                      = specializations[resource_index];
		root.indirect_root              = resource_index;
		root.indirect_mapping_offset = static_cast<uint32_t>(mapping_offset);
		root.indirect_search_iterations = std::bit_width(key_count);
	}
	return true;
}

} // namespace

uint32_t DiagSelectorFallbackCount() {
	return g_diag_selector_fallbacks;
}

struct SamplerPlan {
	struct Binding {
		uint32_t     source;
		SamplerClass type;
	};
	std::vector<std::array<uint32_t, 2>> mapping;
	std::vector<Binding>                bindings;
};

template <typename T, typename Keep>
void CompactImages(std::vector<T>& images, Keep&& keep) {
	size_t count = 0;
	for (size_t index = 0; index < images.size(); ++index) {
		if (!keep(index)) continue;
		if (count != index) images[count] = std::move(images[index]);
		++count;
	}
	images.resize(count);
}

struct ImageRemap {
	explicit ImageRemap(const ResourceSpecialization& specialization)
	    : indices(specialization.images.size()),
	      source_count(static_cast<uint32_t>(specialization.images.size())) {
		for (uint32_t index = 0; index < source_count; index++) {
			indices[index] = specialization.images[index].fmask ? UINT32_MAX : count++;
		}
	}

	uint32_t operator[](uint32_t index) const {
		EXIT_IF(index >= source_count);
		return indices[index];
	}

	template <typename T>
	void Apply(std::vector<T>& images) const {
		EXIT_IF(images.size() != source_count);
		if (count == source_count) {
			return;
		}
		CompactImages(images, [&](size_t index) { return indices[index] != UINT32_MAX; });
	}

private:
	std::vector<uint32_t> indices;
	uint32_t                                    source_count;
	uint32_t                                    count = 0;
};

static bool BuildResourceSpecialization(const ResourcePlan& program, ResourceSnapshot& snapshot,
                                        ResourceSpecialization& specialization) {
	for (uint32_t i = 0; i < specialization.images.size(); i++) {
		const auto& descriptor = snapshot.images[i];
		auto&       image      = specialization.images[i];
		const auto  base_index = i < program.info.images.size() ? i : image.indirect_root;
		if (base_index >= program.info.images.size()) {
			return SpecializationFail(fmt::format("image resource {} has an invalid root", i));
		}
		const auto& base = program.info.images[base_index];
		if (base.resource_class == ImageResourceClass::None ||
		    (base.atomic && base.resource_class != ImageResourceClass::Storage)) {
			return SpecializationFail(fmt::format("image resource {} has an invalid class", i));
		}
		image.mip_count = ImageMipCount(base, descriptor);
		// A null T# reads zero; it keeps the dimension and cube its instructions declare.
		if (NullImageDescriptor(descriptor)) {
			image.numeric_class = base.atomic ? Prospero::TextureNumericClass::Uint
			                                  : Prospero::TextureNumericClass::Float;
			continue;
		}
		const auto descriptor_dimension = DescriptorDimension(descriptor, base.dimension);
		if (descriptor_dimension == Decoder::ImageDimension::Unknown) {
			return SpecializationFail(fmt::format(
			    "image descriptor {} has unsupported type {}: {:08x},{:08x},{:08x},{:08x},"
			    "{:08x},{:08x},{:08x},{:08x}",
			    i, (descriptor.dwords[3] >> 28u) & 0xfu, descriptor.dwords[0], descriptor.dwords[1],
			    descriptor.dwords[2], descriptor.dwords[3], descriptor.dwords[4],
			    descriptor.dwords[5], descriptor.dwords[6], descriptor.dwords[7]));
		}
		image.dimension = descriptor_dimension;
		image.cube      = DescriptorIsCube(descriptor);
		const auto format =
		    static_cast<Prospero::BufferFormat>((descriptor.dwords[1] >> 20u) & 0x1ffu);
		if (base.atomic && !IsSupportedAtomicImageFormat(format, base.atomic64) &&
		    !DropsAtomicUpdates(base, format)) {
			return SpecializationFail(
			    fmt::format("atomic image descriptor {} uses unsupported format {}", i,
			                static_cast<uint32_t>(format)));
		}
		const bool storage      = base.resource_class == ImageResourceClass::Storage;
		image.fmask             = Prospero::IsFmaskTextureFormat(format);
		if (image.fmask) {
			if (storage || base.depth_compare ||
			    image.indirect_root != ImageResource::NoIndirectImage ||
			    std::ranges::any_of(program.info.sampled_pairs,
			                        [&](const auto& pair) { return pair.image == i; })) {
				return SpecializationFail("FMASK requires a direct image load");
			}
		}
		// See ReadsDepthBits; raw loads only, since filtering would blend the codes.
		const bool depth_bits =
		    !storage && base.unfiltered_access_only && format == Prospero::BufferFormat::k16UInt &&
		    static_cast<Prospero::TileMode>((descriptor.dwords[3] >> 20u) & 0x1fu) ==
		        Prospero::TileMode::kDepth;
		image.conversion_format = depth_bits ? format : ImageConversionFormat(format);
		// SKIP_DEGAMMA (S# bit 31) reads sRGB texels as stored.
		image.skip_degamma = Prospero::IsSrgbFormat(format) &&
		    std::ranges::any_of(program.info.sampled_pairs, [&](const auto& pair) {
			    return pair.image == base_index && pair.sampler < snapshot.samplers.size() &&
			           (snapshot.samplers[pair.sampler].dwords[0] >> 31u) != 0u;
		    });
		// The shader decodes direct 8 and 8_8 sRGB textures where the device has no sRGB view.
		if (!storage && !base.depth_compare && !image.skip_degamma &&
		    image.indirect_root == ImageResource::NoIndirectImage &&
		    (format == Prospero::BufferFormat::k8Srgb || format == Prospero::BufferFormat::k8_8Srgb)) {
			image.srgb_decode = format;
		}
		const auto raw_sint_format = RawSignedStorageFormat(base, format);
		const bool raw_sint_storage = raw_sint_format != Prospero::BufferFormat::kInvalid;
		if (raw_sint_format == Prospero::BufferFormat::k16UInt) image.conversion_format = format;
		// An unconverted storage view applies its swizzle only to stores, which drop the channels
		// its format lacks, so a swizzle that only fills those is the identity. Indirect table
		// candidates keep theirs: a table with filtered accesses requires equal swizzles.
		const auto swizzle = DescriptorImageSwizzle(descriptor);
		if (image.conversion_format != Prospero::BufferFormat::kInvalid ||
		    (storage && (image.indirect_root != ImageResource::NoIndirectImage ||
		                 swizzle != FormatFillSwizzle(format)))) {
			image.shader_swizzle = swizzle;
		}
		image.numeric_class = Prospero::SampledTextureNumericClass(
		    depth_bits ? Prospero::BufferFormat::k16UNorm : Prospero::RemapTextureFormat(format));
		if (!storage && format == Prospero::BufferFormat::k11_11_10UNorm) {
			if (image.indirect_root != ImageResource::NoIndirectImage) {
				return SpecializationFail("packed UNorm sampling requires a direct image");
			}
			if (std::ranges::any_of(program.info.sampled_pairs,
			                       [&](const auto& pair) { return pair.image == i; }) &&
			    !ValidatePackedUnormSampling(program, snapshot, i)) return false;
		}
		if (storage) {
			if (raw_sint_storage || base.atomic) {
				image.numeric_class = Prospero::TextureNumericClass::Uint;
			} else if (image.numeric_class == Prospero::TextureNumericClass::Sint ||
			           image.numeric_class == Prospero::TextureNumericClass::Unsupported) {
				return SpecializationFail(
				    fmt::format("storage image descriptor {} uses unsupported format {}", i,
				                static_cast<uint32_t>(format)));
			}
		} else if (image.numeric_class == Prospero::TextureNumericClass::Unsupported ||
		           (base.depth_compare &&
		            image.numeric_class != Prospero::TextureNumericClass::Float)) {
			auto message = fmt::format(
			    "sampled image descriptor {} uses unsupported format {}: root={} source={} "
			    "first_use_pc={:#x} r128={} words={:08x},{:08x},{:08x},{:08x},"
			    "{:08x},{:08x},{:08x},{:08x}",
			    i, static_cast<uint32_t>(format), base_index, base.source, base.first_use_pc,
			    base.r128, descriptor.dwords[0], descriptor.dwords[1], descriptor.dwords[2],
			    descriptor.dwords[3], descriptor.dwords[4], descriptor.dwords[5],
			    descriptor.dwords[6], descriptor.dwords[7]);
			const auto* source = Source(program, base.source);
			if (i >= program.info.images.size() && source != nullptr &&
			    source->indirect_descriptor &&
			    IsBoundedDescriptorTable(program, *source->indirect_descriptor) &&
			    specialization.images[base_index].indirect_search_iterations == 0u &&
			    !source->indirect_descriptor->pointer_table) {
				const auto& indirect = *source->indirect_descriptor;
				const size_t mapping = specialization.images[base_index].indirect_mapping_offset;
				const auto& flat = snapshot.flattened_srt;
				if (mapping < flat.size() && flat[mapping] <= flat.size() - mapping - 1u) {
					uint32_t ordinal = 0;
					for (size_t child = program.info.images.size(); child <= i; ++child)
						ordinal += specialization.images[child].indirect_root == base_index;
					uint32_t matches = 0;
					uint64_t first_offset = 0;
					for (uint32_t probe = 0; probe < flat[mapping]; ++probe) {
						if (flat[mapping + 1u + probe] != ordinal) continue;
						if (matches++ == 0u) first_offset = uint64_t {probe} * 4u;
					}
					message += fmt::format(" table_source={} ordinal={} dense_matches={} "
					                       "first_candidate_offset={:#x}",
					                       indirect.table_source, ordinal, matches, first_offset);
				}
			}
			return SpecializationFail(message);
		}
	}
	for (uint32_t root_index = 0; root_index < specialization.images.size(); root_index++) {
		auto& root = specialization.images[root_index];
		if (root.indirect_root != root_index) {
			continue;
		}
		const auto key_count = root.indirect_mapping_offset < snapshot.flattened_srt.size()
		                           ? snapshot.flattened_srt[root.indirect_mapping_offset]
		                           : 0u;
		// A heap maps its slot count, slot address and feedback address; tables map each key.
		size_t mapping_words = 5u;
		if (!root.heap)
			mapping_words = 1u + size_t {key_count} * (root.indirect_search_iterations == 0u ? 1u : 2u);
		if (key_count == 0u ||
		    root.indirect_mapping_offset + mapping_words > snapshot.flattened_srt.size()) {
			return SpecializationFail("indirect image specialization has an invalid key mapping");
		}
		uint32_t exemplar       = ImageResource::NoIndirectImage;
		uint32_t resource_count = 0;
		for (uint32_t resource = 0; resource < specialization.images.size(); resource++) {
			if (specialization.images[resource].indirect_root != root_index) {
				continue;
			}
			resource_count++;
			if (exemplar == ImageResource::NoIndirectImage &&
			    !NullImageDescriptor(snapshot.images[resource])) {
				exemplar = resource;
			}
		}
		if (resource_count < 2u || exemplar == ImageResource::NoIndirectImage) {
			return SpecializationFail("indirect image specialization has no typed candidate");
		}
		const auto& image_class = specialization.images[exemplar];
		const auto& base = program.info.images[root_index];
		const bool storage_swizzle = base.unfiltered_access_only &&
		    base.resource_class == ImageResourceClass::Storage;
		const auto is_2d = [](Decoder::ImageDimension dimension) {
			return dimension == Decoder::ImageDimension::Dim2D ||
			       dimension == Decoder::ImageDimension::Dim2DArray;
		};
		const auto is_1d_or_2d = [](Decoder::ImageDimension dimension) {
			return dimension == Decoder::ImageDimension::Dim1D ||
			       dimension == Decoder::ImageDimension::Dim2D;
		};
		// The descriptor's type selects the address layout. A 2D or 3D candidate reads the leading
		// coordinates of an equal or larger dimension, but an array with more than one slice reads
		// the next as its slice. Derivative, LOD, clamp and mip operands shift with the dimension.
		const auto leading = [&](Decoder::ImageDimension dimension, const DescriptorValue& value) {
			const bool sliced =
			    static_cast<Prospero::ImageType>((value.dwords[3] >> 28u) & 0xfu) ==
			        Prospero::ImageType::kColor2DArray &&
			    (value.dwords[4] & 0x1fffu) != ((value.dwords[4] >> 16u) & 0x1fffu);
			return !sliced &&
			       (dimension == Decoder::ImageDimension::Dim2D || dimension == base.dimension);
		};
		const bool leading_coordinates = (base.dimension == Decoder::ImageDimension::Dim2D ||
		                                  base.dimension == Decoder::ImageDimension::Dim3D) &&
		    leading(image_class.dimension, snapshot.images[exemplar]) &&
		    std::ranges::none_of(program.memory_info, [&](const MemoryInfo& memory) {
			    return memory.kind == ResourceKind::Image && memory.resource == root_index &&
			           (memory.image_has_mip || (memory.image_sample_flags &
			               (Decoder::ImageSampleFlagLod | Decoder::ImageSampleFlagDerivative |
			                Decoder::ImageSampleFlagLodClamp)) != 0u);
		    });
		for (uint32_t candidate = 0; candidate < specialization.images.size(); candidate++) {
			auto& image = specialization.images[candidate];
			if (image.indirect_root != root_index) {
				continue;
			}
			if (NullImageDescriptor(snapshot.images[candidate])) {
				image.numeric_class     = image_class.numeric_class;
				image.dimension         = image_class.dimension;
				image.mip_count         = image_class.mip_count;
				image.conversion_format = image_class.conversion_format;
				image.shader_swizzle    = image_class.shader_swizzle;
				image.cube              = image_class.cube;
			}
			const bool same_coordinates = image.dimension == image_class.dimension &&
			                              image.cube == image_class.cube;
			const bool unfiltered_coordinates = base.unfiltered_access_only &&
			    base.dimension == Decoder::ImageDimension::Dim2D &&
			    !image.cube && !image_class.cube && is_1d_or_2d(image.dimension) &&
			    is_1d_or_2d(image_class.dimension);
			const bool prefix_coordinates =
			    leading_coordinates && leading(image.dimension, snapshot.images[candidate]);
			if ((!same_coordinates && !(is_2d(image.dimension) && is_2d(image_class.dimension)) &&
			     !unfiltered_coordinates && !prefix_coordinates) ||
			    image.conversion_format != image_class.conversion_format ||
			    (!storage_swizzle && image.shader_swizzle != image_class.shader_swizzle)) {
				return SpecializationFail(
				    fmt::format("indirect image table at pc 0x{:08x} has incompatible candidates",
				                program.info.images[root_index].first_use_pc));
			}
		}
	}
	CompactImages(snapshot.images, [&](size_t index) { return !specialization.images[index].fmask; });
	return true;
}

bool BuildSamplerPlan(const ShaderInfo& base, SamplerPlan& plan) {
	plan.mapping.resize(base.samplers.size());
	plan.bindings.resize(base.samplers.size());
	std::vector<uint8_t> usage(base.samplers.size());
	for (const auto& pair: base.sampled_pairs) {
		if (pair.image >= base.images.size() || pair.sampler >= base.samplers.size()) {
			return false;
		}
		usage[pair.sampler] |= 1u << static_cast<uint32_t>(ClassifySampler(base.images[pair.image]));
		for (const auto candidate: base.images[pair.image].indirect_resources) {
			if (candidate >= base.images.size()) return false;
			usage[pair.sampler] |= 1u << static_cast<uint32_t>(ClassifySampler(base.images[candidate]));
		}
		for (const auto candidate: base.samplers[pair.sampler].indirect_resources) {
			if (candidate >= base.samplers.size()) return false;
			usage[candidate] |= usage[pair.sampler];
		}
	}
	for (uint32_t index = 0; index < base.samplers.size(); index++) {
		auto& mapping = plan.mapping[index];
		mapping.fill(UINT32_MAX);
		const auto classes = usage[index] == 0u ? 1u : usage[index];
		bool       first   = true;
		for (uint32_t type = 0; type < mapping.size(); type++) {
			if ((classes & (1u << type)) == 0u) continue;
			const auto target = first ? index : static_cast<uint32_t>(plan.bindings.size());
			if (!first) plan.bindings.emplace_back();
			mapping[type]         = target;
			plan.bindings[target] = {index, static_cast<SamplerClass>(type)};
			first                = false;
		}
	}
	return true;
}

template <typename Predicate>
static std::vector<ResourceBlock> ResourceControlFlow(const Program& program, const Predicate& predicate) {
	// Address writes can change the values control flow reads.
	if (program.has_address_writes) {
		return {};
	}
	std::unordered_map<const Block*, uint32_t> indices;
	for (uint32_t i = 0; i < program.blocks.size(); i++) {
		if (!indices.emplace(program.blocks[i], i).second) {
			return {};
		}
	}
	std::vector<ResourceBlock> blocks(program.blocks.size());
	for (uint32_t i = 0; i < blocks.size(); i++) {
		auto&                 block      = blocks[i];
		const auto&             info       = *program.blocks[i];
		const auto&           terminator = info.terminator;
		const std::array        targets {terminator.true_block, terminator.false_block};
		std::span<Block* const> successors;
		switch (terminator.kind) {
			case CFG::TerminatorKind::Branch: successors = std::span(targets).first(1); break;
			case CFG::TerminatorKind::ConditionalBranch:
				successors      = targets;
				block.condition = info.Condition();
				break;
			case CFG::TerminatorKind::IndirectBranch: successors = info.ImmSuccessors(); break;
			case CFG::TerminatorKind::Return: break;
			default: return {};
		}
		for (const auto successor: successors) {
			const auto found = indices.find(successor);
			if (found == indices.end()) {
				return {};
			}
			block.successors.push_back(found->second);
		}
		for (const auto& inst: *program.blocks[i]) {
			const auto op     = inst.GetOpcode();
			if (op == ValueOpcode::ReadConst) {
				block.srt_reads.push_back(inst.Arg(1).Resolve().U32());
				continue;
			}
			const auto buffer = BufferAccessOf(op);
			const auto image  = ImageOpcodeInfoOf(op);
			if (buffer == BufferAccess::None && image.access == ImageAccess::None) {
				continue;
			}
			const auto& memory = program.memory_info.at(inst.Flags<MemoryFlags>().index);
			if (memory.planning_only || (memory.kind == ResourceKind::IndirectBuffer && !memory.window)) {
				continue;
			}
			if (buffer != BufferAccess::None) {
				block.sources.push_back(program.info.buffers.at(memory.resource).source);
			} else {
				block.sources.push_back(program.info.images.at(memory.resource).source);
				block.images.push_back(memory.resource);
				if (image.needs_sampler) {
					block.sources.push_back(program.info.samplers.at(memory.sampler).source);
				}
			}
		}
		for (auto* list: {&block.sources, &block.images}) {
			std::ranges::sort(*list);
			list->erase(std::unique(list->begin(), list->end()), list->end());
		}
	}
	for (auto& block: blocks) block.condition = predicate(block.condition);
	if (std::ranges::none_of(
	        blocks, [](const ResourceBlock& block) { return !block.condition.IsEmpty(); })) {
		return {};
	}
	return blocks;
}

// ResolveComputeBufferFill proves complete workgroups and matching requested extents, so every
// dispatch-bound predicate accepted here is true for every invocation covered by the fill.
static bool IsFullDispatchPredicate(Value value, uint32_t depth = 0) {
	value = value.Resolve();
	if (value == Value(true)) return true;
	const auto* inst = value.TryInstruction();
	if (inst == nullptr || depth > 32) return false;
	if (inst->GetOpcode() == ValueOpcode::LogicalAnd) {
		return IsFullDispatchPredicate(inst->Arg(0), depth + 1) &&
		       IsFullDispatchPredicate(inst->Arg(1), depth + 1);
	}
	if (inst->GetOpcode() != ValueOpcode::ULessThan32) return false;
	const auto* global = inst->Arg(0).Resolve().TryInstruction();
	const auto* extent = inst->Arg(1).Resolve().TryInstruction();
	if (global == nullptr || global->GetOpcode() != ValueOpcode::GetBuiltin ||
	    global->Arg(0).Resolve() != Value(static_cast<uint32_t>(StageInputKind::GlobalInvocationId)) ||
	    extent == nullptr || extent->GetOpcode() != ValueOpcode::GetDispatchThreadExtent)
		return false;
	const auto axis = global->Arg(1).Resolve();
	return axis.IsImmediate() && axis.U32() < 3 && extent->Arg(0).Resolve() == axis;
}

static std::optional<std::array<uint64_t, 3>> FillIndex(Value value, uint32_t axis, Value guard) {
	return AffineIndex<3>(value, [&](Value at) { return ResolveActiveU32(at, guard); },
	    [&](Value at) -> std::optional<size_t> {
		    const auto* inst = at.TryInstruction();
		    if (inst == nullptr || inst->GetOpcode() != ValueOpcode::GetBuiltin ||
		        inst->Arg(1) != Value(axis)) return {};
		    if (inst->Arg(0) == Value(static_cast<uint32_t>(StageInputKind::LocalInvocationId))) return 1u;
		    if (inst->Arg(0) == Value(static_cast<uint32_t>(StageInputKind::WorkgroupId))) return 2u;
		    return {};
	    });
}

static UniformFillPlan AnalyzeUniformFill(const Program& program) {
	if (program.stage != ShaderType::Compute || program.blocks.empty() ||
	    !program.info.samplers.empty()) {
		return {};
	}
	std::unordered_set<const Block*> visited;
	const auto*                      block = program.blocks.front();
	const Inst*                      store = nullptr;
	for (;;) {
		if (block == nullptr || !visited.insert(block).second) return {};
		for (const auto& inst: *block) {
			if (AddressOpcodeInfoOf(inst.GetOpcode()).access != AddressAccess::None) return {};
			if (!inst.MayHaveSideEffects()) continue;
			if (store != nullptr || (BufferAccessOf(inst.GetOpcode()) != BufferAccess::Write &&
			                         inst.GetOpcode() != ValueOpcode::ImageWrite))
				return {};
			store = &inst;
		}
		const auto& term = block->terminator;
		if (term.kind == CFG::TerminatorKind::Return) break;
		if (term.kind != CFG::TerminatorKind::Branch) return {};
		block = term.true_block;
	}
	if (store == nullptr || visited.size() != program.blocks.size()) return {};
	for (const auto& buffer: program.info.buffers) {
		if (buffer.read && (!buffer.scalar || buffer.written)) return {};
	}
	const auto& memory = program.memory_info.at(store->Flags<MemoryFlags>().index);
	UniformFillPlan result;
	result.fill.resource = memory.resource;
	Value data;
	Value guard(true);
	if (store->GetOpcode() == ValueOpcode::ImageWrite) {
		if (program.info.images.size() != 1 || memory.dmask != 1 || memory.data_bits != 32 ||
		    memory.image_has_mip || memory.image_sample_flags != 0 || memory.image_r128 ||
		    memory.image_dimension != Decoder::ImageDimension::Dim2DArray ||
		    store->Arg(3).Resolve() != Value(true)) return {};
		const auto& image = program.info.images[memory.resource];
		if (image.read || image.atomic || image.mip_mode != ImageMipMode::None) return {};
		const auto* address = store->Arg(1).ResolveInstruction();
		if (address == nullptr || address->GetOpcode() != ValueOpcode::MakeImageAddress) return {};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const auto index = FillIndex(address->Arg(axis), axis, guard);
			if (!index || (*index)[0] != 0) return {};
			if (axis < 2) {
				if ((*index)[1] != 1 || (*index)[2] == 0) return {};
			} else if ((*index)[1] != 0 || (*index)[2] != 1) {
				return {};
			}
			result.fill.group_stride[axis] = static_cast<uint32_t>((*index)[2]);
		}
		const auto* values = store->Arg(2).ResolveInstruction();
		if (values == nullptr || values->GetOpcode() != ValueOpcode::CompositeConstructU32x4)
			return {};
		result.fill.kind  = UniformFillKind::Image;
		result.fill.words = 1;
		data = values->Arg(0);
	} else {
		if (!program.info.images.empty()) return {};
		const auto           op = store->GetOpcode();
		constexpr std::array stores {ValueOpcode::StoreBufferU32, ValueOpcode::StoreBufferU32x2,
		                             ValueOpcode::StoreBufferU32x3, ValueOpcode::StoreBufferU32x4};
		const auto           store_op = std::ranges::find(stores, op);
		if (store_op == stores.end() || store->Arg(2).Resolve() != Value(0u) ||
		    store->Arg(3).Resolve() != Value(0u))
			return {};
		guard = store->Arg(5).Resolve();
		if (!IsFullDispatchPredicate(guard)) return {};
		if (!memory.formatted || memory.typed || !memory.idxen || memory.offen || memory.offset != 0 ||
		    memory.data_bits != 32 ||
		    memory.data_dwords != static_cast<uint32_t>(store_op - stores.begin() + 1))
			return {};
		const auto address = FillIndex(store->Arg(1), 0, guard);
		if (!address || (*address)[0] != 0 || (*address)[1] != 1 || (*address)[2] == 0) return {};
		result.fill.kind = UniformFillKind::Buffer;
		result.fill.group_stride[0] = static_cast<uint32_t>((*address)[2]);
		result.fill.words = memory.data_dwords;
		data = store->Arg(4);
	}
	data = ResolveActiveU32(data, guard);
	const auto*          vector = data.TryInstruction();
	constexpr std::array composites {ValueOpcode::CompositeConstructU32x2,
	                                 ValueOpcode::CompositeConstructU32x3,
	                                 ValueOpcode::CompositeConstructU32x4};
	if (result.fill.words > 1 &&
	    (vector == nullptr || vector->GetOpcode() != composites[result.fill.words - 2]))
		return {};
	for (uint32_t i = 0; i < result.fill.words; ++i) {
		const auto word = ResolveActiveU32(result.fill.words == 1 ? data : vector->Arg(i), guard);
		if (word.GetType() != Type::U32 ||
		    !ValidateRuntimeValue(program, word, RuntimeValueType::Integer))
			return {};
		result.values[i] = word;
	}
	return result;
}

// State an extracted or loaded plan derives from its fields: one key set per selector group, which
// extraction numbers densely in order of first use (false when they are not), and the walker.
static bool DerivePlanState(ResourcePlan& plan) {
	for (const auto group: plan.selector_groups) {
		if (group == plan.selector_keys.size()) plan.selector_keys.emplace_back();
		if (group != UINT32_MAX && group >= plan.selector_keys.size()) return false;
	}
	if (plan.srt_plan_complete && plan.resource_tracking_complete) CompileSrtWalker(plan);
	// Buffers read only by scalar loads: those address by byte offset, so stride, format, swizzle and
	// bounds mode do not change the code, and with null bindings reading 0 neither does emptiness.
	// Their layout is canonical then; empty and real tables share one module.
	plan.scalar_only_buffers.assign(plan.info.buffers.size(), 0u);
	std::vector<uint8_t> other(plan.info.buffers.size(), 0u);
	for (const auto& memory: plan.memory_info) {
		if (memory.resource >= plan.scalar_only_buffers.size()) continue;
		if (memory.kind == ResourceKind::ScalarBuffer) plan.scalar_only_buffers[memory.resource] = 1u;
		else if (memory.kind == ResourceKind::Buffer || memory.kind == ResourceKind::IndirectBuffer)
			other[memory.resource] = 1u;
	}
	for (size_t k = 0; k < plan.scalar_only_buffers.size(); ++k) {
		const auto& resource = plan.info.buffers[k];
		plan.scalar_only_buffers[k] = plan.scalar_only_buffers[k] != 0u && other[k] == 0u && resource.scalar &&
		                              resource.indirect_root == BufferResource::NoIndirectBuffer &&
		                              resource.indirect_resources.empty();
	}
	// Sections with direct descriptors only (see ResourcePlan::direct_sections).
	const auto direct = [&](uint32_t source) {
		return source < plan.descriptor_sources.size() && !plan.descriptor_sources[source].indirect_descriptor.has_value();
	};
	plan.direct_sections = 0;
	if (std::ranges::all_of(plan.info.buffers, [&](const auto& r) { return direct(r.source); })) plan.direct_sections |= 1u;
	if (std::ranges::all_of(plan.info.images, [&](const auto& r) { return direct(r.source); })) plan.direct_sections |= 2u;
	if (std::ranges::all_of(plan.info.samplers, [&](const auto& r) {
		    // (A sampler chosen among sources evaluates its first source.)
		    if (r.source >= plan.descriptor_sources.size()) return false;
		    const auto& indirect = plan.descriptor_sources[r.source].indirect_descriptor;
		    return !indirect.has_value() || !indirect->sources.empty();
	    })) plan.direct_sections |= 4u;
	return true;
}

ResourcePlan ExtractResourcePlan(const Program& program) {
	ResourcePlan plan;
	plan.stage                      = program.stage;
	plan.shader_hash                = program.shader_hash;
	plan.user_data_base             = program.user_data_base;
	plan.user_data_count            = program.user_data_count;
	plan.info                       = program.info;
	plan.memory_info                = program.memory_info;
	plan.source_reads               = program.source_reads;
	plan.srt_plan_complete          = program.srt_plan_complete;
	plan.resource_tracking_complete = program.resource_tracking_complete;

	std::unordered_map<const Inst*, Inst*> cloned;
	std::unordered_map<const Inst*, Value> forwarded; // The clone of an operation that has none.
	std::function<Value(Value)>            Clone = [&](Value value) -> Value {
		value              = value.Resolve();
		const auto* source = value.TryInstruction();
		if (source == nullptr) {
			return value;
		}
		if (source->GetOpcode() == ValueOpcode::ReadConst) {
			const auto slot = source->Arg(1).Resolve();
			EXIT_IF(!slot.IsImmediate() || slot.GetType() != Type::U32 ||
			        slot.U32() >= program.srt_reads.size());
			return Clone(program.srt_reads[slot.U32()].value);
		}
		if (const auto found = cloned.find(source); found != cloned.end()) {
			return Value(found->second);
		}
		if (const auto found = forwarded.find(source); found != forwarded.end()) {
			return found->second;
		}
		if (source->GetOpcode() == ValueOpcode::ReadFirstLane &&
		    ValidateRuntimeValue(program, source->Arg(0))) {
			// Uniform values need no new EXEC context; preserve their shared evaluation memo.
			return forwarded[source] = Clone(source->Arg(0));
		}
		if (source->GetOpcode() == ValueOpcode::Phi) {
			const auto invariant = ResolveInvariantPhi(program, value);
			if (!invariant.IsEmpty() && invariant != value) {
				return forwarded[source] = Clone(invariant);
			}
		}
		if (source->GetOpcode() == ValueOpcode::LoadBufferU32) plan.capture_specialization_reads = true;
		auto& target =
		    plan.value_storage.emplace_back(source->GetOpcode(), source->Flags<uint64_t>());
		if (source->GetOpcode() == ValueOpcode::LoadAddressU32 ||
		    source->GetOpcode() == ValueOpcode::ReadConstBuffer ||
		    source->GetOpcode() == ValueOpcode::LoadBufferU32) {
			target.SetFlags(MemoryFlags {.index = source->Flags<MemoryFlags>().index});
		}
		cloned.emplace(source, &target);
		if (source->GetOpcode() == ValueOpcode::Phi) {
			for (size_t index = 0; index < source->NumArgs(); index++) {
				target.AddPhiOperand(nullptr, Clone(source->Arg(index)));
			}
		} else {
			for (size_t index = 0; index < source->NumArgs(); index++) {
				target.SetArg(index, Clone(source->Arg(index)));
			}
		}
		return Value(&target);
	};

	bool capture_indirect_reads = false;
	plan.descriptor_sources.reserve(program.descriptor_sources.size());
	for (const auto& source: program.descriptor_sources) {
		auto& target          = plan.descriptor_sources.emplace_back();
		target.dword_count    = source.dword_count;
		target.indirect_descriptor = source.indirect_descriptor;
		if (target.indirect_descriptor.has_value()) {
			capture_indirect_reads = true;
			target.indirect_descriptor->key_count = Clone(target.indirect_descriptor->key_count);
			target.indirect_descriptor->selector_first =
			    Clone(target.indirect_descriptor->selector_first);
			target.indirect_descriptor->selector_mask =
			    Clone(target.indirect_descriptor->selector_mask);
		}
		for (uint32_t dword = 0; dword < source.dword_count; dword++) {
			target.dwords[dword] = Clone(source.dwords[dword]);
		}
	}
	// Destination tables share keys when their complete selector domains agree.
	// Resolve those domains lazily at dispatch time, without repeated guest reads.
	std::vector<uint32_t> group_sources; // The first source of each group.
	plan.selector_groups.resize(plan.descriptor_sources.size(), UINT32_MAX);
	for (uint32_t source = 0; source < plan.descriptor_sources.size(); ++source) {
		const auto& descriptor = program.descriptor_sources[source].indirect_descriptor;
		if (!descriptor || !descriptor->selector) continue;
		const auto& a = *descriptor;
		uint32_t group = 0;
		for (; group < group_sources.size(); ++group) {
			const auto& b = *program.descriptor_sources[group_sources[group]].indirect_descriptor;
			if (EquivalentSelectorDomain(program, a, b)) break;
		}
		if (group == group_sources.size()) group_sources.push_back(source);
		plan.selector_groups[source] = group;
	}
	plan.srt_reads.reserve(program.srt_reads.size());
	for (const auto& read: program.srt_reads) {
		plan.srt_reads.push_back({Clone(read.value), read.flat_offset});
	}
	// Retain integer control expressions with opaque varying leaves. Their identities
	// matter when an EXEC factor also guards a selected value; never clone float work.
	bool capture_control_reads = false;
	bool uniform_control = false;
	const auto control_value_count = plan.value_storage.size();
	struct ControlValue {
		Value value;
		bool complete = false;
	};
	std::unordered_map<const Inst*, ControlValue> predicates;
	std::unordered_map<const Block*, uint32_t> block_indices;
	for (uint32_t index = 0; index < program.blocks.size(); ++index) {
		block_indices.emplace(program.blocks[index], index);
	}
	std::function<Value(Value)> ClonePredicate = [&](Value value) -> Value {
		value = value.Resolve();
		if (value.IsEmpty()) return {};
		const auto* inst = value.TryInstruction();
		if (inst == nullptr) {
			uniform_control |= value.GetType() == Type::U1;
			return ValidateRuntimeValue(program, value, RuntimeValueType::Integer) ? value : Value {};
		}
		const auto [found, inserted] = predicates.try_emplace(inst);
		auto& entry = found->second;
		auto& result = entry.value;
		const auto opaque = [&]() -> Value {
			if (value.GetType() != Type::U1 && value.GetType() != Type::U32) return {};
			return result = Value(&plan.value_storage.emplace_back(
			    value.GetType() == Type::U1 ? ValueOpcode::UndefU1 : ValueOpcode::UndefU32));
		};
		// A recursive projection remains opaque, including unstructured loop Phis.
		if (!inserted) return entry.complete || !result.IsEmpty() ? result : opaque();
		const auto finish = [&](Value projected) {
			entry.complete = true;
			return result = projected;
		};
		if (ValidateRuntimeValue(program, value, RuntimeValueType::Integer)) {
			uniform_control = true;
			capture_control_reads = capture_control_reads ||
			    !ValidateRuntimeValue(program, value, RuntimeValueType::ImmutableInteger);
			return finish(Clone(value));
		}
		const auto op = inst->GetOpcode();
		if (op == ValueOpcode::ConditionRef) return finish(ClonePredicate(inst->Arg(0)));
		if (op == ValueOpcode::Phi) {
			if (inst->Parent() == nullptr || inst->Parent()->terminator.loop_header ||
			    inst->NumPhiBlocks() != inst->NumArgs() || inst->NumArgs() == 0u ||
			    (value.GetType() != Type::U1 && value.GetType() != Type::U32)) return finish(opaque());
			std::vector<uint32_t> predecessors;
			for (size_t index = 0; index < inst->NumArgs(); ++index) {
				const auto predecessor = block_indices.find(inst->PhiBlock(index));
				if (predecessor == block_indices.end()) return finish(opaque());
				predecessors.push_back(predecessor->second);
			}
			auto& node = plan.value_storage.emplace_back(op, inst->Flags<uint64_t>());
			plan.control_phi_predecessors.emplace(&node, std::move(predecessors));
			for (size_t index = 0; index < inst->NumArgs(); ++index)
				node.AddPhiOperand(nullptr, ClonePredicate(inst->Arg(index)));
			return finish(Value(&node));
		}
		if (op != ValueOpcode::LogicalAnd && op != ValueOpcode::LogicalOr &&
		    op != ValueOpcode::LogicalNot && op != ValueOpcode::IEqual32 &&
		    op != ValueOpcode::INotEqual32 && op != ValueOpcode::ULessThan32 &&
		    op != ValueOpcode::ULessThanEqual32 &&
		    op != ValueOpcode::SelectU1 && op != ValueOpcode::SelectU32) return finish(opaque());
		auto& node = plan.value_storage.emplace_back(op);
		for (size_t index = 0; index < inst->NumArgs(); ++index)
			node.SetArg(index, ClonePredicate(inst->Arg(index)));
		return finish(Value(&node));
	};
	plan.control_flow = ResourceControlFlow(program, ClonePredicate);
	if (!uniform_control) {
		plan.control_flow.clear();
		plan.control_phi_predecessors.clear();
		auto first = std::next(plan.value_storage.begin(), control_value_count);
		for (auto it = first; it != plan.value_storage.end(); ++it) it->Invalidate();
		plan.value_storage.erase(first, plan.value_storage.end());
	}
	plan.uniform_fill = program.uniform_fill.fill.kind != UniformFillKind::None
	    ? program.uniform_fill : AnalyzeUniformFill(program);
	for (auto& value: plan.uniform_fill.values) value = Clone(value);
	plan.uniform_fill.pattern_size = Clone(plan.uniform_fill.pattern_size);
	plan.uniform_fill.element_count = Clone(plan.uniform_fill.element_count);
	plan.capture_specialization_reads |=
	    capture_indirect_reads || capture_control_reads || !plan.source_reads.empty();
	if (capture_indirect_reads || !plan.source_reads.empty())
		plan.resource_tracking_complete &= !program.has_address_writes;
	DerivePlanState(plan);
	return plan;
}

// [diag] Section times of MaterializeResources for linked programs (set by the pipeline cache).
bool DiagReaderWanted(uint64_t hash) {
	static const auto wanted = [] {
		std::array<uint64_t, 8> list {};
		const char*             value = std::getenv("KYTY_DIAG_READER");
		for (size_t i = 0; value != nullptr && *value != 0 && i < list.size(); ++i) {
			char* end = nullptr;
			list[i]   = std::strtoull(value, &end, 16);
			if (end == nullptr || *end != ',') break;
			value = end + 1;
		}
		return list;
	}();
	if (hash == 0u) return false;
	for (const auto entry: wanted)
		if (entry == hash) return true;
	return false;
}
uint32_t DiagMaterializeKind() {
	return g_diag_materialize_linked;
}
void DiagMaterializeLinked(uint32_t kind, uint32_t caller_end) {
	g_diag_materialize_linked = kind;
	g_diag_caller_end         = caller_end;
}
namespace {
struct DiagMat {
	uint64_t calls = 0, buffers = 0, images = 0, indirect_images = 0, samplers = 0, indirect_calls = 0, indirect_caller_calls = 0;
	double   indirect_ms = 0.0, indirect_caller_ms = 0.0, reads_ms = 0.0, walker_ms = 0.0;
	uint64_t read_entries = 0;
	std::array<double, 6> ms {}; // setup+walk, buffers, images, samplers, build, total
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
thread_local std::array<DiagMat, 5> g_diag_mats;
struct DiagMatScope {
	bool on;
	DiagMat& g_diag_mat;
	const char* name;
	std::chrono::steady_clock::time_point start, mark;
	double   indirect_start = 0.0, indirect_caller_start = 0.0;
	uint64_t indirect_calls_start = 0, indirect_caller_calls_start = 0;
	explicit DiagMatScope(uint32_t kind): on(kind != 0u), g_diag_mat(g_diag_mats[kind]), name(kind == 1u ? "split pass" : kind == 2u ? "other linked" : kind == 3u ? "draw (plain)" : "compute (plain)"),
	    start(std::chrono::steady_clock::now()), mark(start), indirect_start(g_diag_indirect_ms),
	    indirect_calls_start(g_diag_indirect_calls), indirect_caller_start(g_diag_indirect_caller_ms),
	    indirect_caller_calls_start(g_diag_indirect_caller_calls) {}
	std::array<double, 2> marks_ms {};
	void Mark(size_t index) {
		if (!on) return;
		const auto now = std::chrono::steady_clock::now();
		marks_ms[index] += std::chrono::duration<double, std::milli>(now - mark).count();
		mark = now;
	}
	void Section(size_t index) {
		if (!on) return;
		const auto now = std::chrono::steady_clock::now();
		g_diag_mat.ms[index] += std::chrono::duration<double, std::milli>(now - mark).count();
		if (index == 0u) {
			g_diag_mat.ms[0] += marks_ms[0] + marks_ms[1];
			g_diag_mat.reads_ms += marks_ms[0];
			g_diag_mat.walker_ms += marks_ms[1];
			g_diag_mat.read_entries += reads_size;
		}
		mark = now;
	}
	size_t reads_size = 0;
	~DiagMatScope() {
		if (!on) return;
		auto& d = g_diag_mat;
		const auto now = std::chrono::steady_clock::now();
		d.ms[5] += std::chrono::duration<double, std::milli>(now - start).count();
		d.calls++;
		d.indirect_ms += g_diag_indirect_ms - indirect_start;
		d.indirect_calls += g_diag_indirect_calls - indirect_calls_start;
		d.indirect_caller_ms += g_diag_indirect_caller_ms - indirect_caller_start;
		d.indirect_caller_calls += g_diag_indirect_caller_calls - indirect_caller_calls_start;
		if (now - d.last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] %s materialize 2s: %llu calls, total %.1f ms: walk %.1f, buffers %.1f (%llu), "
			             "images %.1f (%llu, %llu indirect), samplers %.1f (%llu), build %.1f; indirect descriptors %.1f ms in %llu (caller's: %.1f ms in %llu); "
			             "walk = read-list copy %.1f (%.0f entries) + walker %.1f + rest\n",
			             name, (unsigned long long)d.calls, d.ms[5], d.ms[0], d.ms[1], (unsigned long long)d.buffers, d.ms[2],
			             (unsigned long long)d.images, (unsigned long long)d.indirect_images, d.ms[3],
			             (unsigned long long)d.samplers, d.ms[4], d.indirect_ms, (unsigned long long)d.indirect_calls,
			             d.indirect_caller_ms, (unsigned long long)d.indirect_caller_calls, d.reads_ms,
			             d.calls ? double(d.read_entries) / double(d.calls) : 0.0, d.walker_ms);
			std::fprintf(stderr, "[diag]   dense-table branch (all kinds, this thread): %.1f ms in %llu, caller's %.1f ms in %llu; "
			             "memo %llu hits, %llu misses\n",
			             g_diag_dense_ms, (unsigned long long)g_diag_dense_calls, g_diag_dense_caller_ms,
			             (unsigned long long)g_diag_dense_caller_calls, (unsigned long long)t_dense_memo_hits,
			             (unsigned long long)t_dense_memo_misses);
			{
				const auto  kind = static_cast<size_t>(&d - g_diag_mats.data());
				std::string text;
				for (uint32_t i = 0; i < 12u; ++i)
					if (auto& stat = t_diag_paths[kind][i]; stat.calls != 0u)
						text += fmt::format(" [{}: {} in {:.1f} ms]", i, stat.calls, stat.ms);
				std::fprintf(stderr, "[diag]   %s indirect paths 2s (0 other, 1 single, 2 dense heap, 3 dense replay, 4 dense list, "
				             "5 table heap, 6 written dropped, 7 table list, 8 no format, 9 keys):%s\n", name, text.c_str());
				t_diag_paths[kind] = {};
			}
			t_dense_memo_hits = t_dense_memo_misses = 0;
			g_diag_dense_ms = g_diag_dense_caller_ms = 0.0;
			g_diag_dense_calls = g_diag_dense_caller_calls = 0;
			d = {};
			d.last = now;
		}
	}
};
} // namespace

namespace {
// Buffer layout memory (see BufferLayoutRecord). Written by the GPU thread, exported by the
// host's store thread.
struct LayoutKey {
	uint64_t shader_hash  = 0;
	uint32_t first_use_pc = 0;
	bool     operator==(const LayoutKey&) const = default;
};
struct LayoutKeyHash {
	size_t operator()(const LayoutKey& key) const {
		return static_cast<size_t>((key.shader_hash ^ (uint64_t {key.first_use_pc} * 0x9e3779b97f4a7c15ull)));
	}
};
struct LayoutMemory {
	std::mutex                                                          mutex;
	std::unordered_map<LayoutKey, BufferLayoutRecord, LayoutKeyHash> records;
	bool                                                                dirty = false;
	std::atomic<uint64_t>                                               applied {0}, learned {0};
};
LayoutMemory& Layouts() {
	static LayoutMemory memory;
	return memory;
}
// KYTY_LAYOUT_MEMORY=0 or the file C:/Dev/kyty_layoutmemory_off: an empty buffer keeps only the
// layout its own module bound before.
bool LayoutMemoryEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_LAYOUT_MEMORY");
		return value == nullptr || value[0] != '0';
	}();
	static std::atomic<int64_t> checked {0};
	static std::atomic<bool>    off {false};
	const auto now = Common::CoarseNowNs();
	if (auto last = checked.load(std::memory_order_relaxed);
	    now - last > 2'000'000'000ll && checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
		std::error_code ec;
		off.store(std::filesystem::exists("C:/Dev/kyty_layoutmemory_off", ec), std::memory_order_relaxed);
	}
	return enabled && !off.load(std::memory_order_relaxed);
}
} // namespace

void ImportBufferLayouts(std::span<const BufferLayoutRecord> records) {
	auto&           memory = Layouts();
	std::scoped_lock lock(memory.mutex);
	for (const auto& record: records) memory.records[{record.shader_hash, record.first_use_pc}] = record;
}

bool ExportBufferLayouts(std::vector<BufferLayoutRecord>& records) {
	auto&           memory = Layouts();
	std::scoped_lock lock(memory.mutex);
	records.clear();
	if (!memory.dirty) return false;
	memory.dirty = false;
	records.reserve(memory.records.size());
	for (const auto& [key, record]: memory.records) records.push_back(record);
	return true;
}

bool PrewalkSrt(const ResourcePlan& plan, const SrtRuntime& runtime, SrtPrewalk& out, bool own_scratch) {
	out.ok = false;
	out.reads.clear();
	if (!plan.resource_tracking_complete) return false;
	if (own_scratch) out.scratch.assign(plan.srt_scratch.size(), 0u);
	else out.scratch.clear();
	SrtWalkerSetWorker(true);
	const bool walked = WalkSrt(plan, runtime, out.flat, &out.reads, own_scratch ? out.scratch.data() : nullptr);
	const bool bailed = SrtWalkerBailed();
	SrtWalkerSetWorker(false);
	out.ok = walked && !bailed;
	return out.ok;
}

namespace {
// What a buffer's layout takes from the specialization the program had before and from the layout memory.
enum : uint8_t { BufferEmptyKeeps = 1u, BufferRemembered = 2u, BufferHasSize = 4u };

void ApplyBufferHistory(const ResourcePlan& program, uint32_t i, const BufferResource& base, uint8_t flags,
                        ResourceSpecialization::Buffer&                      buffer,
                        const std::vector<ResourceSpecialization::Buffer>& previous_buffers) {
	const bool empty_keeps     = (flags & BufferEmptyKeeps) != 0u;
	const bool remembered_kind = (flags & BufferRemembered) != 0u;
	if (empty_keeps && i >= previous_buffers.size() && remembered_kind) {
		// This module's first binding of the buffer, and it is empty: take the layout the buffer
		// had in any other module of the shader (or in an earlier run).
		auto&           memory = Layouts();
		std::scoped_lock lock(memory.mutex);
		if (const auto found = memory.records.find({program.shader_hash, base.first_use_pc});
		    found != memory.records.end()) {
			const auto& record        = found->second;
			buffer.packed_stride      = record.packed_stride;
			buffer.descriptor_format  = static_cast<Prospero::BufferFormat>(record.format);
			buffer.descriptor_swizzle = record.swizzle;
			buffer.zero_stride_oob    = (record.flags & 1u) != 0u;
			buffer.scalar_empty       = (record.flags & 2u) != 0u;
			memory.applied.fetch_add(1, std::memory_order_relaxed);
		}
	} else if ((flags & BufferHasSize) != 0u && remembered_kind &&
	           (i >= previous_buffers.size() || previous_buffers[i] != buffer)) {
		// A real binding whose layout this module did not have before: remember it.
		const BufferLayoutRecord record {program.shader_hash, base.first_use_pc, buffer.packed_stride,
		                                 static_cast<uint32_t>(buffer.descriptor_format), buffer.descriptor_swizzle,
		                                 (buffer.zero_stride_oob ? 1u : 0u) | (buffer.scalar_empty ? 2u : 0u)};
		auto&           memory = Layouts();
		std::scoped_lock lock(memory.mutex);
		auto&            slot = memory.records[{program.shader_hash, base.first_use_pc}];
		if (slot.shader_hash == 0u || slot.packed_stride != record.packed_stride || slot.format != record.format ||
		    slot.swizzle != record.swizzle || slot.flags != record.flags) {
			slot         = record;
			memory.dirty = true;
			memory.learned.fetch_add(1, std::memory_order_relaxed);
		}
	}
	if (empty_keeps && i < previous_buffers.size() && previous_buffers[i].indirect_root == buffer.indirect_root) {
		// Every access to an empty buffer is out of bounds whatever its stride or format, so it
		// keeps the layout it was last bound with: dispatches that bind a null descriptor in
		// place of a real buffer then share one module instead of compiling a second one.
		// Scalar buffers too when null bindings read 0: their reads then stay instead of folding
		// to 0 (Wolverine's material passes bind an empty or a 16-byte-stride table at B3 and
		// B20, which compiled each material function 3-4 times, ~7 s each).
		const auto& previous      = previous_buffers[i];
		buffer.packed_stride      = previous.packed_stride;
		buffer.descriptor_format  = previous.descriptor_format;
		buffer.descriptor_swizzle = previous.descriptor_swizzle;
		buffer.zero_stride_oob    = previous.zero_stride_oob;
		buffer.scalar_empty       = previous.scalar_empty;
		static std::atomic<uint32_t> diag_kept {0};
		if (const auto count = diag_kept.fetch_add(1) + 1u; count <= 3u || (count & (count - 1u)) == 0u) {
			std::fprintf(stderr, "[diag] empty buffer %u keeps its layout (stride word 0x%x), #%u\n", i,
			             previous.packed_stride, count);
			std::fflush(stderr);
		}
	}
}

// take: sections materialized ahead (PrematerializeResources) are taken instead of evaluated.
// make: on the resolve thread - only the plan's direct sections are evaluated, from the scratch the caller
// set (SrtWalkerScratchOverride), into make's snapshot and specialization; nothing of the plan is written.
bool MaterializeImpl(const ResourcePlan& program, const SrtRuntime& runtime,
                     ResourceSnapshot& snapshot, ResourceSpecialization& specialization,
                     const SrtPrewalk* prewalk, ResourcePremat* take, ResourcePremat* make) {
	const bool making = make != nullptr;
	DiagMatScope diag_scope(!making && Common::DiagTimingOn() ? g_diag_materialize_linked : 0u);
	if (!making) {
		++g_materialize_pass; // Buffered pointer tables record their reads once per pass.
		for (auto& keys: program.selector_keys) keys.resolved = false;
	}
	if (!program.resource_tracking_complete) return false;
	const auto uses_workgroup_count = [](const DescriptorSource& source) {
		return source.indirect_descriptor && source.indirect_descriptor->workgroup_axis != UINT32_MAX;
	};
	const bool capture_reads = !making && (program.capture_specialization_reads || !program.source_reads.empty() ||
	    (runtime.indirect_args_address != 0u &&
	     std::ranges::any_of(program.descriptor_sources, uses_workgroup_count)));
	auto& reads = snapshot.specialization_reads;
	if (!making) reads = program.source_reads;
	diag_scope.Mark(0); // [diag] read-list copy
	struct CaptureScope {
		std::vector<std::pair<uint64_t, uint64_t>>* saved;
		~CaptureScope() { t_capture_ranges = saved; }
	} capture_scope {t_capture_ranges};
	t_capture_ranges = capture_reads ? &reads : nullptr;
	bool walked = making; // (making: the caller's walk, in the scratch it set)
	if (making) {
	} else if (prewalk != nullptr && prewalk->ok) {
		// Walked ahead on a worker thread: same plan, same runtime, no GPU-written loads.
		if (prewalk->scratch.size() == program.srt_scratch.size() && !prewalk->scratch.empty())
			std::copy(prewalk->scratch.begin(), prewalk->scratch.end(), program.srt_scratch.begin());
		snapshot.flattened_srt = prewalk->flat;
		if (capture_reads) reads.insert(reads.end(), prewalk->reads.begin(), prewalk->reads.end());
		snapshot.gpu_fills.clear();
		snapshot.window_bounds.clear();
		walked = true;
		diag_scope.Mark(1);
	} else {
		SrtWalkerAllowGpuFills(true);
		walked = WalkSrt(program, runtime, snapshot.flattened_srt, capture_reads ? &reads : nullptr);
		diag_scope.Mark(1); // [diag] walker
		snapshot.gpu_fills = SrtWalkerTakeGpuFills();
		SrtWalkerShadowPoke(snapshot.flattened_srt);
		snapshot.window_bounds = SrtWalkerTakeWindowBounds();
		SrtWalkerAllowGpuFills(false);
		if (SrtWalkerYielded()) return false; // abandoned for a queue yield: the dispatch runs again later
	}
	if (!walked) {
		return SpecializationFail(fmt::format("SRT refresh complete={} reads={} user_data={}",
		    program.srt_plan_complete, program.srt_reads.size(), runtime.user_data.size()));
	}
	SrtReadCapture capture {runtime, reads};
	auto observed = capture_reads ? capture.ObservedRuntime() : runtime;
	std::array<uint32_t, 3> workgroup_counts {};
	if (runtime.indirect_args_address != 0u) {
		for (uint32_t source = 0; source < program.descriptor_sources.size(); ++source) {
			if (!WalkedActive(program, source) ||
			    !uses_workgroup_count(program.descriptor_sources[source])) continue;
			if ((runtime.indirect_args_address & 3u) != 0u ||
			    !ReadTable(runtime.indirect_args_address, sizeof(workgroup_counts), 0u,
			               observed, workgroup_counts)) return false;
			if (runtime.indirect_thread_dimensions) {
				for (uint32_t axis = 0; axis < 3u; ++axis) {
					const auto size = std::max(runtime.indirect_group_size[axis], 1u);
					workgroup_counts[axis] = workgroup_counts[axis] / size + (workgroup_counts[axis] % size != 0u);
				}
			}
			observed.workgroup_counts = workgroup_counts;
			break;
		}
	}
	snapshot.uniform_fill = {};
	const auto& fill = program.uniform_fill;
	auto words = fill.fill.words;
	std::array<uint32_t, 4> stored {};
	bool uniform_fill = words != 0;
	if (uniform_fill && !fill.pattern_size.IsEmpty())
		uniform_fill = WalkedValue(program, fill.pattern_size, words) && words >= 1 && words <= 4;
	uint32_t elements = 0;
	if (uniform_fill && !fill.element_count.IsEmpty())
		uniform_fill = WalkedValue(program, fill.element_count, elements) && elements != 0;
	for (uint32_t i = 0; i < words && uniform_fill; ++i) {
		uniform_fill = WalkedValue(program, fill.values[i], stored[i]) && stored[i] == stored[0];
	}
	if (uniform_fill) {
		snapshot.uniform_fill = fill.fill;
		snapshot.uniform_fill.value = stored[0];
		snapshot.uniform_fill.bounded_elements = elements;
	}
	const auto evaluate = [&](uint32_t source, DescriptorValue& value) {
		if (source >= program.descriptor_sources.size()) {
			return false;
		}
		if (WalkedActive(program, source)) {
			return WalkedDescriptor(program, source, value) ||
			    SpecializationFail(fmt::format("descriptor evaluation source={}", source));
		}
		value = {};
		value.dword_count = program.descriptor_sources[source].dword_count;
		return true;
	};
	const auto resource_failed = [&](std::string_view kind, uint32_t resource, uint32_t source,
	                                 size_t candidates) {
		return SpecializationFail(fmt::format("indirect {} resource={} source={} candidates={}",
		    kind, resource, source, candidates));
	};
	diag_scope.reads_size = reads.size();
	diag_scope.Section(0);
	if (diag_scope.on) diag_scope.g_diag_mat.buffers += program.info.buffers.size();
	bool validate_buffer_keys = false;
	// The layouts of the previous refresh, for buffers bound empty this time (see ApplyBufferHistory).
	thread_local std::vector<ResourceSpecialization::Buffer> t_previous_buffers;
	const bool take_buffers = take != nullptr && take->buffers &&
	                          take->snapshot.buffers.size() == program.info.buffers.size() &&
	                          take->buffer_flags.size() == program.info.buffers.size() &&
	                          specialization.buffers.size() == program.info.buffers.size();
	const bool eval_buffers = !take_buffers && (!making || (program.direct_sections & 1u) != 0u);
	if (take_buffers) {
		// Evaluated ahead from the same walk; what depends on the previous specialization follows here.
		snapshot.buffers.swap(take->snapshot.buffers);
		specialization.buffers.swap(take->specialization.buffers);
		const auto& before = take->specialization.buffers;
		for (uint32_t i = 0; i < specialization.buffers.size(); ++i)
			if (const auto flags = take->buffer_flags[i]; flags != 0u)
				ApplyBufferHistory(program, i, program.info.buffers[i], flags, specialization.buffers[i], before);
	}
	auto& previous_buffers = t_previous_buffers;
	if (eval_buffers) {
		snapshot.buffers.resize(program.info.buffers.size());
		if (making) make->buffer_flags.assign(program.info.buffers.size(), 0u);
		else previous_buffers.swap(specialization.buffers);
		specialization.buffers.assign(program.info.buffers.size(), {});
	}
	const bool  layout_memory = LayoutMemoryEnabled();
	const bool  scalar_layout = EmptyScalarBufferKeepsLayout();
	const auto& scalar_only   = program.scalar_only_buffers;
	for (uint32_t i = 0; eval_buffers && i < snapshot.buffers.size(); ++i) {
		const auto base_index =
		    i < program.info.buffers.size() ? i : specialization.buffers[i].indirect_root;
		if (base_index >= program.info.buffers.size()) return false;
		const auto& base = program.info.buffers[base_index];
		if (i < program.info.buffers.size()) {
			const auto* source = Source(program, base.source);
			if (source == nullptr) return false;
			if (source->indirect_descriptor.has_value()) {
				snapshot.buffers[i] = {.dword_count = 4u};
				if (WalkedActive(program, base.source)) {
					g_diag_resource_pc = base.first_use_pc; // [diag]
					if (!MaterializeIndirectDescriptor(
					        program, base.source, i, 4u, 4u, observed, snapshot,
					        snapshot.buffers, specialization.buffers,
					        [&](DescriptorValue& value) {
						        return NormalizeIndirectBuffer(
						            value, source->indirect_descriptor->indexed, base);
					        }, &validate_buffer_keys))
						return resource_failed("buffer", i, base.source, snapshot.buffers.size());
				}
			} else if (!evaluate(base.source, snapshot.buffers[i])) {
				return false;
			}
		}
		auto&                descriptor_value = snapshot.buffers[i];
		ShaderBufferResource descriptor;
		if (!DecodeBufferDescriptor(descriptor_value, descriptor)) {
			return SpecializationFail(fmt::format("buffer descriptor {} has invalid width", i));
		}
		if (descriptor.Type() != 0) {
			descriptor_value.dwords.fill(0);
			descriptor = {};
		}
		auto       packed_stride = descriptor.PackedStride();
		const auto stride        = packed_stride & 0x3fffu;
		const bool swizzle       = stride != 0u && ((packed_stride >> 14u) & 1u) != 0u;
		if (stride == 0u) {
			packed_stride &= ~((1u << 14u) | (3u << 16u));
		} else if (!swizzle) {
			packed_stride &= ~(3u << 16u);
		}
		auto& buffer         = specialization.buffers[i];
		buffer.packed_stride = packed_stride;
		buffer.descriptor_format =
		    base.formatted ? descriptor.Format() : Prospero::BufferFormat::kInvalid;
		buffer.descriptor_swizzle = base.formatted ? descriptor.DstSelXYZW() : DstSel(4, 5, 6, 7);
		buffer.zero_stride_oob    = descriptor.OutOfBounds() == 0u && stride == 0u;
		buffer.scalar_empty       = base.scalar && descriptor.GetSize() == 0u;
		if (scalar_layout && i < scalar_only.size() && scalar_only[i] != 0u &&
		    buffer.indirect_root == BufferResource::NoIndirectBuffer) {
			buffer.packed_stride      = 0;
			buffer.descriptor_format  = Prospero::BufferFormat::kInvalid;
			buffer.descriptor_swizzle = DstSel(4, 5, 6, 7);
			buffer.zero_stride_oob    = false;
			buffer.scalar_empty       = false;
		}
		// Indirect groups pick their buffer at run time: they keep whole-range marking.
		// (Nor do stores by address record their pages: such a binding is marked whole.)
		buffer.track_writes = base.written && !base.scalar && !base.by_address && base.indirect_root == BufferResource::NoIndirectBuffer &&
		                      buffer.indirect_root == BufferResource::NoIndirectBuffer && i < program.info.buffers.size() &&
		                      WriteTrackingEnabled() && descriptor.GetSize() >= WriteTrackMinBytes &&
		                      descriptor.Base48() + descriptor.GetSize() <= WriteTrackCoverage;
		// Layout memory: a root buffer of the caller's own code, by shader and first use.
		const bool remembered_kind = layout_memory && i < program.info.buffers.size() &&
		                             base.first_use_pc < runtime.caller_end_pc &&
		                             buffer.indirect_root == BufferResource::NoIndirectBuffer &&
		                             base.indirect_root == BufferResource::NoIndirectBuffer;
		const uint8_t history = (descriptor.GetSize() == 0u && (!base.scalar || scalar_layout) ? BufferEmptyKeeps : 0u) |
		                        (remembered_kind ? BufferRemembered : 0u) | (descriptor.GetSize() != 0u ? BufferHasSize : 0u);
		// (Ahead of the draw the previous specialization is not known yet: the taker applies it.)
		if (making) make->buffer_flags[i] = history;
		else ApplyBufferHistory(program, i, base, history, buffer, previous_buffers);
	}
	if (validate_buffer_keys) {
		// Only the resolved destinations can write. Check after all indirect children exist.
		for (uint32_t i = 0; i < snapshot.buffers.size(); ++i) {
			const auto root = i < program.info.buffers.size() ? i : specialization.buffers[i].indirect_root;
			const auto& resource = program.info.buffers[root];
			if (resource.written && BufferWriteOverlaps(resource, snapshot.buffers[i], reads))
				return SpecializationFail("buffer write overlaps its descriptor selection");
		}
	}
	if (making) make->buffers = eval_buffers;
	diag_scope.Section(1);
	if (diag_scope.on) diag_scope.g_diag_mat.images += program.info.images.size();
	const bool take_images = take != nullptr && take->images &&
	                         take->specialization.images.size() == program.info.images.size();
	const bool eval_images = !take_images && (!making || (program.direct_sections & 2u) != 0u);
	if (take_images) {
		snapshot.images.swap(take->snapshot.images);
		specialization.images.swap(take->specialization.images);
	}
	if (eval_images) {
		snapshot.images.resize(program.info.images.size());
		specialization.images.resize(program.info.images.size());
	}
	for (uint32_t i = 0; eval_images && i < program.info.images.size(); ++i) {
		const auto& image = program.info.images[i];
		specialization.images[i] = {
		    .numeric_class = image.numeric_class,
		    .dimension = image.dimension,
		    .mip_count = image.mip_count,
		    .conversion_format = image.conversion_format,
		    .shader_swizzle = image.shader_swizzle,
		    .indirect_root = image.indirect_root,
		    .indirect_mapping_offset = image.indirect_mapping_offset,
		    .indirect_search_iterations = image.indirect_search_iterations,
		    .cube = image.cube,
		};
		const auto* source = Source(program, image.source);
		if (source == nullptr) {
			return false;
		}
		if (source->indirect_descriptor.has_value()) {
			if (diag_scope.on) diag_scope.g_diag_mat.indirect_images++;
			snapshot.images[i] = {.dword_count = 8u};
			if (!WalkedActive(program, image.source) || !WalkedImageActive(program, i)) {
				continue;
			}
			const auto& indirect = *source->indirect_descriptor;
			const bool bounded_table = IsBoundedDescriptorTable(program, indirect);
			g_diag_resource_pc = image.first_use_pc; // [diag]
			if (!MaterializeIndirectDescriptor(
			        program, image.source, i, 8u, image.r128 ? 4u : 8u, observed, snapshot, snapshot.images,
			        specialization.images, [&](DescriptorValue& value) {
				        // A broad heap also contains resources for other typed image operations.
				        // A sample of a T# whose channels all select 0 reads 0 at any address.
				        if (NullImageDescriptor(value) || !ValidImageDescriptor(value, image.r128) ||
				            (image.sample_access_only && !image.depth_compare &&
				             DescriptorImageSwizzle(value) == 0u) ||
				            (bounded_table && DescriptorDimension(value, image.dimension) != image.dimension))
					        value.dwords.fill(0u);
				        return true;
			        })) {
				return resource_failed("image", i, image.source, snapshot.images.size());
			}
		} else {
			if (!evaluate(image.source, snapshot.images[i])) {
				return false;
			}
			// An image listed only by unreached blocks reads zero, not its source's descriptor.
			if (!WalkedImageActive(program, i) ||
			    !ValidImageDescriptor(snapshot.images[i], image.r128)) {
				snapshot.images[i].dwords.fill(0);
			}
		}
	}
	if (making) make->images = eval_images;
	diag_scope.Section(2);
	if (diag_scope.on) diag_scope.g_diag_mat.samplers += program.info.samplers.size();
	const bool take_samplers = take != nullptr && take->samplers &&
	                           take->snapshot.samplers.size() == program.info.samplers.size();
	const bool eval_samplers = !take_samplers && (!making || (program.direct_sections & 4u) != 0u);
	if (take_samplers) {
		snapshot.samplers.swap(take->snapshot.samplers);
		specialization.samplers.swap(take->specialization.samplers);
	}
	if (eval_samplers) {
		snapshot.samplers.resize(program.info.samplers.size());
		specialization.samplers.assign(program.info.samplers.size(), {});
	}
	for (uint32_t i = 0; eval_samplers && i < snapshot.samplers.size(); ++i) {
		const auto base_index =
		    i < program.info.samplers.size() ? i : specialization.samplers[i].indirect_root;
		if (base_index >= program.info.samplers.size()) return false;
		if (i < program.info.samplers.size()) {
			auto source = program.info.samplers[i].source;
			const auto* descriptor = Source(program, source);
			if (descriptor == nullptr) return false;
			const auto* indirect = descriptor->indirect_descriptor ? &*descriptor->indirect_descriptor : nullptr;
			if (indirect != nullptr && indirect->sources.empty()) {
				snapshot.samplers[i] = {.dword_count = 4u};
				g_diag_resource_pc = program.info.samplers[i].first_use_pc; // [diag]
				if (WalkedActive(program, source) && !MaterializeIndirectDescriptor(
				        program, source, i, 4u, 4u, observed, snapshot, snapshot.samplers,
				        specialization.samplers,
				        [](DescriptorValue&) { return true; }))
					return resource_failed("sampler", i, source, snapshot.samplers.size());
			} else {
				if (indirect != nullptr) source = indirect->sources[0];
				if (!evaluate(source, snapshot.samplers[i])) return false;
			}
		}
		if (program.info.samplers[base_index].gather_lod) {
			const auto control = snapshot.samplers[i].dwords[2];
			const auto filter = (control >> 26u) & 3u;
			const auto perf_mip = (snapshot.samplers[i].dwords[1] >> 24u) & 15u;
			// MipNone always selects the base level. Point/linear selection requires zero
			// primary/secondary bias; linear mip snapping is not implemented.
			if (filter > 2u || (filter != 0u && (control & 0xfffffu) != 0u) ||
			    (filter == 2u && perf_mip != 0u)) {
				return SpecializationFail(
				    "explicit-LOD gather requires None, unbiased Point, or unbiased Linear without mip snapping");
			}
		}
	}
	diag_scope.Section(3);
	if (making) {
		make->samplers = eval_samplers;
		// The image specialization is complete once it saw the samplers: only with both sections.
		if (make->images && make->samplers) {
			make->built = BuildResourceSpecialization(program, snapshot, specialization);
			if (!make->built) make->images = false; // (left half built: the taker evaluates the images itself)
		}
		return true;
	}
	snapshot.user_data.assign(runtime.user_data.begin(), runtime.user_data.end());
	const bool built = (take_images && take_samplers && take->built) || BuildResourceSpecialization(program, snapshot, specialization);
	diag_scope.Section(4);
	return built;
}
} // namespace

bool MaterializeResources(const ResourcePlan& program, const SrtRuntime& runtime,
                          ResourceSnapshot& snapshot, ResourceSpecialization& specialization,
                          const SrtPrewalk* prewalk, ResourcePremat* premat) {
	return MaterializeImpl(program, runtime, snapshot, specialization, prewalk, prewalk != nullptr && prewalk->ok ? premat : nullptr,
	                       nullptr);
}

void PrematerializeResources(const ResourcePlan& plan, const SrtRuntime& runtime, const SrtPrewalk& walk, ResourcePremat& out) {
	out.buffers = out.images = out.samplers = out.built = false;
	if (!walk.ok || plan.direct_sections == 0u || walk.scratch.empty() || walk.scratch.size() != plan.srt_scratch.size()) return;
	SrtWalkerScratchOverride(walk.scratch.data());
	if (!MaterializeImpl(plan, runtime, out.snapshot, out.specialization, nullptr, nullptr, &out)) {
		// A section failed: the ones completed before it stand, the image specialization does not.
		if (!out.built) out.images = false;
	}
	SrtWalkerScratchOverride(nullptr);
}

uint32_t ImageHeapKind(const ImageResource& root, DescriptorValue& value) {
	// Mirrors BuildResourceSpecialization for sampled roots: entries it would reject, entries of
	// another dimension and entries that need shader-side conversion read as null instead of
	// failing the draw.
	const auto format = static_cast<Prospero::BufferFormat>((value.dwords[1] >> 20u) & 0x1ffu);
	const auto tile = static_cast<Prospero::TileMode>((value.dwords[3] >> 20u) & 0x1fu);
	const auto numeric_class =
	    Prospero::SampledTextureNumericClass(Prospero::RemapTextureFormat(format));
	if (NullImageDescriptor(value) || !ValidImageDescriptor(value, root.r128) ||
	    DescriptorDimension(value, root.dimension) != root.dimension ||
	    Prospero::IsFmaskTextureFormat(format) || format == Prospero::BufferFormat::k11_11_10UNorm ||
	    ImageConversionFormat(format) != Prospero::BufferFormat::kInvalid ||
	    (root.unfiltered_access_only && format == Prospero::BufferFormat::k16UInt &&
	     tile == Prospero::TileMode::kDepth) ||
	    numeric_class == Prospero::TextureNumericClass::Unsupported ||
	    (root.depth_compare && numeric_class != Prospero::TextureNumericClass::Float)) {
		value.dwords.fill(0u);
		return 0u;
	}
	return 1u + static_cast<uint32_t>(numeric_class) * 2u + (DescriptorIsCube(value) ? 1u : 0u);
}

ImageResource ImageHeapResource(const ImageResource& root, uint32_t kind) {
	ImageResource resource;
	resource.resource_class         = ImageResourceClass::Sampled;
	resource.read                   = true;
	resource.heap                   = true;
	resource.dimension              = root.dimension;
	resource.unfiltered_access_only = root.unfiltered_access_only;
	resource.depth_compare          = root.depth_compare;
	resource.r128                   = root.r128;
	if (kind != 0u) {
		resource.numeric_class = static_cast<Prospero::TextureNumericClass>((kind - 1u) / 2u);
		resource.cube          = ((kind - 1u) & 1u) != 0u;
	}
	return resource;
}

void ApplyResourceSpecialization(Program& program, const ResourceSpecialization& specialization) {
	EXIT_IF(!program.resource_tracking_complete || program.shader_info_complete);
	EXIT_IF(program.info.buffers.size() > specialization.buffers.size() ||
	        program.info.images.size() > specialization.images.size() ||
	        program.info.samplers.size() > specialization.samplers.size());

	auto& buffers = program.info.buffers;
	const auto original_buffer_count = buffers.size();
	buffers.reserve(specialization.buffers.size());
	for (uint32_t index = 0; index < specialization.buffers.size(); ++index) {
		const auto& source = specialization.buffers[index];
		if (index >= buffers.size()) {
			EXIT_IF(source.indirect_root >= original_buffer_count);
			buffers.push_back(buffers[source.indirect_root]);
		}
		auto& buffer                      = buffers[index];
		buffer.packed_stride              = source.packed_stride;
		buffer.descriptor_format          = source.descriptor_format;
		buffer.descriptor_swizzle         = source.descriptor_swizzle;
		buffer.track_writes               = source.track_writes;
		buffer.indirect_root              = source.indirect_root;
		buffer.indirect_mapping_offset    = source.indirect_mapping_offset;
		buffer.indirect_search_iterations = source.indirect_search_iterations;
		buffer.indirect_resources.clear();
	}
	for (uint32_t index = 0; index < buffers.size(); ++index) {
		const auto root = buffers[index].indirect_root;
		if (root != BufferResource::NoIndirectBuffer) {
			EXIT_IF(root >= buffers.size());
			buffers[root].indirect_resources.push_back(index);
		}
	}
	auto& images = program.info.images;
	const auto original_image_count = images.size();
	images.reserve(specialization.images.size());
	for (uint32_t index = 0; index < specialization.images.size(); index++) {
		const auto& source = specialization.images[index];
		if (index >= images.size()) {
			EXIT_IF(source.indirect_root >= original_image_count);
			images.push_back(images[source.indirect_root]);
		}
		auto& image                      = images[index];
		image.numeric_class              = source.numeric_class;
		image.dimension                  = source.dimension;
		image.mip_count                  = source.mip_count;
		image.conversion_format          = source.conversion_format;
		image.shader_swizzle             = source.shader_swizzle;
		image.srgb_decode                = source.srgb_decode;
		image.indirect_root              = source.indirect_root;
		image.indirect_mapping_offset    = source.indirect_mapping_offset;
		image.indirect_search_iterations = source.indirect_search_iterations;
		image.cube                       = source.cube;
		image.skip_degamma               = source.skip_degamma;
		image.heap                       = source.heap;
		// Heap kinds live in its sampled-image array, also for a root read by image loads.
		if (image.heap) image.resource_class = ImageResourceClass::Sampled;
		image.indirect_resources.clear();
	}
	for (uint32_t index = 0; index < images.size(); index++) {
		const auto root = images[index].indirect_root;
		if (root != ImageResource::NoIndirectImage) {
			EXIT_IF(root >= images.size());
			images[root].indirect_resources.push_back(index);
		}
	}

	auto& samplers      = program.info.samplers;
	auto& sampled_pairs = program.info.sampled_pairs;
	const auto base_sampler_count = samplers.size();
	samplers.reserve(specialization.samplers.size());
	for (uint32_t index = 0; index < specialization.samplers.size(); ++index) {
		const auto& source = specialization.samplers[index];
		if (index >= samplers.size()) {
			EXIT_IF(source.indirect_root >= base_sampler_count);
			samplers.push_back(samplers[source.indirect_root]);
			samplers.back().indirect_resources.clear();
		}
		samplers[index].indirect_root = source.indirect_root;
		samplers[index].indirect_mapping_offset = source.indirect_mapping_offset;
		samplers[index].indirect_search_iterations = source.indirect_search_iterations;
		samplers[index].heap = source.heap;
	}
	for (uint32_t index = 0; index < samplers.size(); ++index) {
		const auto root = samplers[index].indirect_root;
		if (root != SamplerResource::NoIndirectSampler) {
			EXIT_IF(root >= samplers.size());
			samplers[root].indirect_resources.push_back(index);
		}
	}
	SamplerPlan sampler_plan;
	EXIT_IF(!BuildSamplerPlan(program.info, sampler_plan));
	const auto original_sampler_count = samplers.size();
	samplers.reserve(sampler_plan.bindings.size());
	for (uint32_t index = 0; index < sampler_plan.bindings.size(); index++) {
		const auto& binding = sampler_plan.bindings[index];
		if (index >= original_sampler_count) {
			samplers.push_back(samplers[binding.source]);
		}
		samplers[index].snapshot_index = binding.source;
		samplers[index].force_point_filtering = binding.type == SamplerClass::Integer;
		samplers[index].integer_border        = binding.type != SamplerClass::Float;
	}
	for (uint32_t index = 0; index < sampler_plan.bindings.size(); index++) {
		const auto& binding = sampler_plan.bindings[index];
		for (auto& candidate: samplers[index].indirect_resources) {
			candidate = sampler_plan.mapping[candidate][static_cast<uint32_t>(binding.type)];
			EXIT_IF(candidate == UINT32_MAX);
		}
	}
	for (auto& pair: sampled_pairs) {
		const auto type = static_cast<uint32_t>(ClassifySampler(images[pair.image]));
		pair.sampler = sampler_plan.mapping[pair.sampler][type];
		EXIT_IF(pair.sampler == UINT32_MAX);
		samplers[pair.sampler].depth_compare |= images[pair.image].depth_compare;
		for (const auto candidate: samplers[pair.sampler].indirect_resources)
			samplers[candidate].depth_compare |= images[pair.image].depth_compare;
	}

	auto& memory_info = program.memory_info;
	// Resolve empty scalar-table words before folding the indirect descriptors that use them.
	for (auto* block: program.blocks) {
		for (auto& inst: *block) {
			if (inst.GetOpcode() != ValueOpcode::ReadConstBuffer) continue;
			const auto& memory = memory_info[inst.Flags<MemoryFlags>().index];
			if (memory.kind == ResourceKind::ScalarBuffer &&
			    specialization.buffers[memory.resource].scalar_empty &&
			    buffers[memory.resource].indirect_root == BufferResource::NoIndirectBuffer)
				inst.ReplaceUsesWith(Value(0u));
		}
	}
	const ImageRemap image_remap(specialization);
	for (auto* block: program.blocks) {
		for (auto it = block->begin(); it != block->end(); ++it) {
			auto& inst = *it;
			if (inst.GetOpcode() == ValueOpcode::GetImageResource) {
				inst.SetFlags(image_remap[inst.Flags<uint32_t>()]);
				continue;
			}
			if (BufferAccessOf(inst.GetOpcode()) == BufferAccess::Read) {
				const auto& memory = memory_info[inst.Flags<MemoryFlags>().index];
				const bool native_oob = memory.kind == ResourceKind::Buffer &&
				    specialization.buffers[memory.resource].zero_stride_oob &&
				    buffers[memory.resource].indirect_root == BufferResource::NoIndirectBuffer;
				const bool null_indirect = memory.kind == ResourceKind::IndirectBuffer &&
				    NullBufferDescriptor(inst.Arg(0));
				if (native_oob || null_indirect) {
					// Bounds mode 0 checks offset >= stride, so zero stride
					// makes every vector read out of bounds. An all-zero V# is unbound.
					const auto count = BufferComponentCount(inst.GetOpcode());
					std::array<Value, 4> values {Value(0u), Value(0u), Value(0u), Value(0u)};
					if (native_oob && memory.formatted && !memory.typed) {
						const auto& buffer = buffers[memory.resource];
						const auto format = Format::GetFormatInfo(buffer.descriptor_format);
						const bool d16 = memory.data_bits == 16u;
						const auto components = d16 ? memory.component_count : count;
						std::array<uint32_t, 4> constants {};
						for (uint32_t component = 0; component < components; component++) {
							if (format.type == Format::ComponentType::Unknown ||
							    GetDstSel(buffer.descriptor_swizzle, component) != 1u) continue;
							auto one = Format::FormattedConstantBits(
							    format, Format::FormattedSourceKind::One);
							if (d16 && one == 0x3f800000u) one = 0x3c00u;
							constants[d16 ? component / 2u : component] |=
							    one << (d16 ? (component % 2u) * 16u : 0u);
						}
						for (uint32_t component = 0; component < count; component++) {
							if (constants[component] == 0u) continue;
							values[component] = Value(&*block->PrependNewInst(
							    it, ValueOpcode::SelectU32,
							    {inst.Arg(inst.NumArgs() - 1), Value(constants[component]), Value(0u)}));
						}
					}
					Value result = values[0];
					switch (inst.GetType()) {
						case Type::U8: result = Value(uint8_t {0}); break;
						case Type::U16: result = Value(uint16_t {0}); break;
						case Type::U32x2:
							result = Value(&*block->PrependNewInst(it, ValueOpcode::CompositeConstructU32x2,
							                                      {values[0], values[1]}));
							break;
						case Type::U32x3:
							result = Value(&*block->PrependNewInst(it, ValueOpcode::CompositeConstructU32x3,
							                                      {values[0], values[1], values[2]}));
							break;
						case Type::U32x4:
							result = Value(&*block->PrependNewInst(it, ValueOpcode::CompositeConstructU32x4,
							                                      {values[0], values[1], values[2], values[3]}));
							break;
						default: break;
					}
					inst.ReplaceUsesWith(result);
				}
				continue;
			}
			const auto image_opcode = ImageOpcodeInfoOf(inst.GetOpcode());
			if (image_opcode.access == ImageAccess::None) {
				continue;
			}
			const auto index = inst.Flags<MemoryFlags>().index;
			EXIT_IF(index >= memory_info.size());
			auto& memory = memory_info[index];
			EXIT_IF(memory.resource >= images.size());
			const auto& image = images[memory.resource];
			if (specialization.images[memory.resource].fmask) {
				EXIT_IF(inst.GetOpcode() != ValueOpcode::ImageRead || memory.data_bits != 32u);
				// Vulkan MSAA stores each sample directly; FMASK's four-bit fragment indices
				// therefore map each coverage sample to the same host sample.
				constexpr uint32_t indices[] = {0x76543210u, 0xfedcba98u};
				std::array<Value, 2> fragments;
				for (uint32_t component = 0; component < fragments.size(); component++) {
					const auto selected = block->PrependNewInst(
					    it, ValueOpcode::SelectU32, {inst.Arg(2), Value(indices[component]), Value(0u)});
					fragments[component] = Value(&*selected);
				}
				const auto result = block->PrependNewInst(
				    it, ValueOpcode::CompositeConstructU32x4,
				    {fragments[0], fragments[1], Value(0u), Value(0u)});
				inst.ReplaceUsesWith(Value(&*result));
				continue;
			}
			if (image_opcode.needs_sampler &&
			    memory.sampler < original_sampler_count) {
				const auto type = static_cast<uint32_t>(ClassifySampler(image));
				memory.sampler = sampler_plan.mapping[memory.sampler][type];
				EXIT_IF(memory.sampler == UINT32_MAX);
			}
			EXIT_IF(image.indirect_root == memory.resource &&
			        inst.GetOpcode() != ValueOpcode::ImageSampleRaw &&
			        inst.GetOpcode() != ValueOpcode::ImageGatherRaw &&
			        inst.GetOpcode() != ValueOpcode::ImageQueryDimensions &&
			        inst.GetOpcode() != ValueOpcode::ImageRead &&
			        inst.GetOpcode() != ValueOpcode::ImageWrite);
			memory.resource = image_remap[memory.resource];
		}
	}
	for (auto& pair: sampled_pairs) {
		pair.image = image_remap[pair.image];
	}
	for (auto& image: images) {
		if (image.indirect_root != ImageResource::NoIndirectImage) {
			image.indirect_root = image_remap[image.indirect_root];
		}
		for (auto& resource: image.indirect_resources) {
			resource = image_remap[resource];
		}
	}
	image_remap.Apply(images);
}

namespace {

using ControlPhis = decltype(ResourcePlan::control_phi_predecessors);

// Instructions come first, so that any value can refer to them by index, then their arguments.
// Plan Phis have no blocks; a control Phi lists the plan blocks of its arguments after them.
void IoValues(Writer& writer, const std::list<Inst>& values, const ControlPhis& phis) {
	IoAll(writer, static_cast<uint32_t>(values.size()));
	for (const auto& inst: values) {
		writer.index.emplace(&inst, static_cast<uint32_t>(writer.index.size()));
		IoAll(writer, inst.GetOpcode(), inst.Flags<uint64_t>());
	}
	for (const auto& inst: values) {
		if (inst.GetOpcode() != ValueOpcode::Phi) {
			for (size_t index = 0; index < inst.NumArgs(); ++index) IoAll(writer, inst.Arg(index));
			continue;
		}
		std::vector<Value> args;
		for (size_t index = 0; index < inst.NumArgs(); ++index) {
			EXIT_IF(inst.PhiBlock(index) != nullptr);
			args.push_back(inst.Arg(index));
		}
		const auto found = phis.find(&inst);
		IoAll(writer, args, found != phis.end() ? found->second : std::vector<uint32_t> {});
	}
}

void IoValues(Reader& reader, std::list<Inst>& values, ControlPhis& phis) {
	uint32_t count = 0;
	Io(reader, count);
	count = reader.Count(count);
	for (uint32_t index = 0; index < count && reader.ok; ++index) {
		ValueOpcode opcode {};
		uint64_t    flags = 0;
		IoAll(reader, opcode, flags);
		reader.ok = reader.ok && opcode < ValueOpcode::Count;
		if (reader.ok) reader.insts.push_back(&values.emplace_back(opcode, flags));
	}
	for (auto* inst: reader.insts) {
		if (inst->GetOpcode() != ValueOpcode::Phi) {
			for (size_t index = 0; index < inst->NumArgs(); ++index) {
				Value arg;
				Io(reader, arg);
				inst->SetArg(index, arg);
			}
			continue;
		}
		std::vector<Value>    args;
		std::vector<uint32_t> predecessors;
		IoAll(reader, args, predecessors);
		for (const auto arg: args) inst->AddPhiOperand(nullptr, arg);
		if (!predecessors.empty()) phis.emplace(inst, std::move(predecessors));
	}
}

// Binds every plan field: one added later fails to compile here until it is stored or derived.
template <class S, class P> void IoPlan(S& io, P& plan) {
	auto& [stage, shader_hash, user_data_base, user_data_count, values, memory_info, descriptor_sources,
	       selector_groups, control_flow, control_phis, srt_reads, source_reads, capture_specialization_reads,
	       srt_plan_complete, resource_tracking_complete, info, uniform_fill,
	       // Derived on load.
	       srt_code, srt_user_data, srt_captures, scalar_only_buffers, direct_sections, srt_scratch, material_keys,
	       selector_keys] = plan;
	IoValues(io, values, control_phis);
	IoAll(io, stage, shader_hash, user_data_base, user_data_count, memory_info, descriptor_sources,
	      selector_groups, control_flow, srt_reads, source_reads, capture_specialization_reads,
	      srt_plan_complete, resource_tracking_complete, info, uniform_fill);
}

} // namespace

std::vector<uint8_t> SaveResourcePlan(const ResourcePlan& plan) {
	Writer writer;
	IoPlan(writer, plan);
	return std::move(writer.bytes);
}

bool LoadResourcePlan(std::span<const uint8_t> bytes, ResourcePlan& plan) {
	Reader reader {bytes};
	IoPlan(reader, plan);
	return reader.ok && reader.bytes.empty() && DerivePlanState(plan);
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
