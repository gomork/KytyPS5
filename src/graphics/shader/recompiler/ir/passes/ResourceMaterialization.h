#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCEMATERIALIZATION_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCEMATERIALIZATION_H_

#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"

namespace Libs::Graphics::ShaderRecompiler::IR {

// Canonical module-affecting resource state. Runtime addresses and descriptor payloads remain in
// ResourceSnapshot and therefore do not create shader permutations.
struct ResourceSpecialization {
	struct Buffer {
		uint32_t               packed_stride                   = 0;
		Prospero::BufferFormat descriptor_format               = Prospero::BufferFormat::kInvalid;
		uint32_t               descriptor_swizzle              = DstSel(4, 5, 6, 7);
		bool                   zero_stride_oob                 = false;
		bool                   scalar_empty                    = false;
		bool                   track_writes                    = false;
		uint32_t               indirect_root                   = BufferResource::NoIndirectBuffer;
		uint32_t               indirect_mapping_offset         = 0;
		uint32_t               indirect_search_iterations      = 0;
		bool                   operator==(const Buffer&) const = default;
	};

	struct Image {
		Prospero::TextureNumericClass numeric_class = Prospero::TextureNumericClass::Unsupported;
		Decoder::ImageDimension       dimension     = Decoder::ImageDimension::Unknown;
		uint32_t                      mip_count     = 1;
		Prospero::BufferFormat        conversion_format          = Prospero::BufferFormat::kInvalid;
		uint32_t                      shader_swizzle             = ShaderImageIdentitySwizzle;
		Prospero::BufferFormat        srgb_decode                = Prospero::BufferFormat::kInvalid;
		uint32_t                      indirect_root              = ImageResource::NoIndirectImage;
		uint32_t                      indirect_mapping_offset    = 0;
		uint32_t                      indirect_search_iterations = 0;
		bool                          cube                       = false;
		bool                          skip_degamma               = false;
		bool                          fmask                      = false;
		bool                          heap                       = false;
		bool                          operator==(const Image&) const = default;
	};

	struct Sampler {
		uint32_t indirect_root = SamplerResource::NoIndirectSampler;
		uint32_t indirect_mapping_offset = 0;
		uint32_t indirect_search_iterations = 0;
		bool     heap = false; // The mapping selects sampler heap groups, not candidates.
		bool operator==(const Sampler&) const = default;
	};

	std::vector<Buffer> buffers;
	std::vector<Image>  images;
	std::vector<Sampler> samplers;

	bool operator==(const ResourceSpecialization&) const = default;
};

uint64_t BufferBindingSize(const BufferResource& resource, const ShaderBufferResource& descriptor);

// Buffer layout memory: the layout a shader's buffer resource had when it was last bound non-empty,
// by shader and first use. A module that first meets the buffer empty takes it instead of
// specializing for "empty" (which made a second module, and a second driver compile, as soon as the
// real buffer arrived). The host keeps the records across runs.
struct BufferLayoutRecord {
	uint64_t shader_hash   = 0;
	uint32_t first_use_pc  = 0;
	uint32_t packed_stride = 0;
	uint32_t format        = 0;
	uint32_t swizzle       = 0;
	uint32_t flags         = 0; // 1 zero_stride_oob, 2 scalar_empty
};
void ImportBufferLayouts(std::span<const BufferLayoutRecord> records);
// The records, if any changed since the last export (else empty and false).
bool ExportBufferLayouts(std::vector<BufferLayoutRecord>& records);

// Extracts the descriptor/SRT value graph before resource specialization. The returned plan owns
// its values and is independent of the translated shader CFG.
ResourcePlan ExtractResourcePlan(const Program& program);

// Shader cache record of a plan; loading it into a default-constructed plan rebuilds the walker
// and scratch state like extraction. A failed load leaves a plan that must not be used.
std::vector<uint8_t> SaveResourcePlan(const ResourcePlan& plan);
bool                 LoadResourcePlan(std::span<const uint8_t> bytes, ResourcePlan& plan);

// Refreshes cached resources and specialization in place. A failed refresh must not be used.
// An SRT walk done ahead on a worker thread (PrewalkSrt); MaterializeResources then skips its walk.
// The plan's walk scratch keeps the results, so nothing else may walk the plan in between.
struct SrtPrewalk {
	std::vector<uint32_t>                      flat;
	std::vector<std::pair<uint64_t, uint64_t>> reads; // the walk's captured loads
	// The walk's results when it did not use the plan's scratch (several walks of one plan can
	// then be pending at once); MaterializeResources copies them into the plan.
	std::vector<uint64_t>                      scratch;
	bool                                       ok = false;
};
bool PrewalkSrt(const ResourcePlan& plan, const SrtRuntime& runtime, SrtPrewalk& out, bool own_scratch = false);
// [diag] Time the sections of the following MaterializeResources calls on this thread.
void DiagMaterializeLinked(uint32_t kind, uint32_t caller_end = UINT32_MAX);
// [diag] The kind set by DiagMaterializeLinked on this thread (0 outside materialization).
uint32_t DiagMaterializeKind();
// [diag] KYTY_DIAG_READER=<hex hash>[,<hex hash>...]: shaders whose resource materialization and
// synchronized walker loads are logged in detail (first uses only).
bool DiagReaderWanted(uint64_t hash);
// Resource sections evaluated ahead of a draw, on the resolve thread, from a pre-walk's own results
// (PrematerializeResources): the sections of the plan whose descriptors all come straight from the walk
// (ResourcePlan::direct_sections). They hold while the walk does; MaterializeResources then takes them
// (by swap) instead of evaluating them, and applies what depends on the program's previous specialization.
struct ResourcePremat {
	ResourceSnapshot       snapshot;       // buffers, images and samplers of the sections done
	ResourceSpecialization specialization; // likewise
	std::vector<uint8_t>   buffer_flags;   // per buffer: what its layout takes from the previous specialization
	bool                   buffers  = false;
	bool                   images   = false;
	bool                   samplers = false;
	bool                   built    = false; // images and samplers, and the image specialization was built from them
};
// Any thread; reads the plan only (the caller keeps it from changing) and the walk's scratch.
void PrematerializeResources(const ResourcePlan& plan, const SrtRuntime& runtime, const SrtPrewalk& walk, ResourcePremat& out);
// premat: sections evaluated ahead from this prewalk (only used with it).
bool MaterializeResources(const ResourcePlan& program, const SrtRuntime& runtime,
                          ResourceSnapshot& snapshot, ResourceSpecialization& specialization,
                          const SrtPrewalk* prewalk = nullptr, ResourcePremat* premat = nullptr);

// Applies an already-derived specialization to native IR before layout and emission.
void ApplyResourceSpecialization(Program& program, const ResourceSpecialization& specialization);

// Kind of an image heap entry as root sees it, or 0 (and a zeroed value) when root reads it as
// null. Entries of one kind specialize identically.
uint32_t ImageHeapKind(const ImageResource& root, DescriptorValue& value);
// The sampled resource that root resolves entries of kind as; kind 0 gives the identity of
// root's view of a heap.
ImageResource ImageHeapResource(const ImageResource& root, uint32_t kind);

} // namespace Libs::Graphics::ShaderRecompiler::IR

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCEMATERIALIZATION_H_ */
