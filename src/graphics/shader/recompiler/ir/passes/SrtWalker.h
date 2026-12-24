#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SRTWALKER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SRTWALKER_H_

#include "graphics/shader/recompiler/ir/ResourceSnapshot.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <span>

namespace Libs::Graphics::ShaderRecompiler::IR {

using SrtMemoryReader = bool (*)(void* userdata, uint64_t address, std::span<uint32_t> values);

// Image descriptors at base + first + k * step, k < count, within size bytes that a sampled
// root selects by GPU-computed byte offset. The host keeps them resident instead of
// materializing them.
struct ImageHeapRequest {
	uint64_t             base  = 0;
	uint64_t             size  = 0;
	uint64_t             step  = 0;
	uint64_t             first = 0;
	uint64_t             count = 0;
	const ImageResource* root  = nullptr;
};

struct ImageHeapView {
	uint64_t                         slots      = 0; // Device address of one slot per heap dword.
	uint32_t                         slot_count = 0; // Keys past it select a trailing null slot.
	uint64_t                         feedback   = 0; // Device address of the lazy-element bitmap (0: none).
	std::span<const DescriptorValue> kinds; // One representative descriptor per kind.
};

class ImageHeapSource {
public:
	// False when the host does not keep the table resident.
	virtual bool Acquire(const ImageHeapRequest& request, ImageHeapView& view) = 0;
	// The sampler heap group of a guest sampler descriptor (the host keeps its variants in the
	// heap's sampler array). False when the host has no sampler heap or it is full.
	virtual bool SamplerGroup(const DescriptorValue& /*value*/, uint32_t& /*group*/) { return false; }

protected:
	~ImageHeapSource() = default;
};

struct SrtRuntime {
	std::span<const uint32_t> user_data;
	uint64_t                  shader_base                = 0;
	void*                     userdata                   = nullptr;
	SrtMemoryReader           read_specialization_memory = nullptr;
	std::span<const uint32_t> workgroup_counts;
	uint64_t                  indirect_args_address = 0;
	// The indirect arguments are thread counts (USE_THREAD_DIMENSIONS): workgroups = ceil(count / size).
	bool                      indirect_thread_dimensions = false;
	std::array<uint32_t, 3>   indirect_group_size {1u, 1u, 1u};
	ImageHeapSource*          image_heap            = nullptr;
	// Linked call programs: the end of the caller's own code. Resources first used before it are
	// the caller's (the same in every linked version), later ones the linked functions'.
	uint32_t                  caller_end_pc         = UINT32_MAX;
	// Nonzero within one dispatch: the passes of a split table-call dispatch then share their
	// reads of the call table and the checks of its functions.
	uint64_t                  call_table_generation = 0;
};

class SrtReadCapture {
public:
	SrtReadCapture(SrtRuntime source, std::vector<std::pair<uint64_t, uint64_t>>& ranges):
	    m_source(source), m_ranges(ranges) {}
	SrtRuntime ObservedRuntime();

private:
	static bool Read(void* userdata, uint64_t address, std::span<uint32_t> values);

	SrtRuntime                                  m_source;
	std::vector<std::pair<uint64_t, uint64_t>>& m_ranges;
};

enum class RuntimeValueType { Any, Integer, ImmutableInteger };

bool ValidateRuntimeValue(const ResourcePlan& program, Value value,
                          RuntimeValueType type = RuntimeValueType::Any);
// Uniform across a compute wave, including values derived from its workgroup ID.
// This does not imply that the host can evaluate the value.
bool ValidateWaveUniformValue(const ResourcePlan& program, Value value);
// Compiles the plan's x86 walker. Without values it walks the plan's resources; otherwise it
// only evaluates the values, with every block reachable.
void CompileSrtWalker(ResourcePlan& plan, std::span<const Value> values = {});
// Runs the walker. flat receives the scalar reads of reachable blocks and reads, when non-null,
// one DWORD range per guest load. False when a reachable read is unknown.
// own_scratch: results go to the caller's scratch of plan.srt_scratch.size() words instead of the plan's.
bool WalkSrt(const ResourcePlan& plan, const SrtRuntime& runtime, std::vector<uint32_t>& flat,
             std::vector<std::pair<uint64_t, uint64_t>>* reads, uint64_t* own_scratch = nullptr);
// [diag] While set (per thread), every walk appends the guest addresses it loaded from.
void SrtWalkerDiagLoads(std::vector<uint64_t>* loads);
// Results of the last walk; false when unknown.
bool WalkedValue(const ResourcePlan& plan, Value value, uint32_t& result);
bool WalkedDescriptor(const ResourcePlan& plan, uint32_t source, DescriptorValue& result);
bool WalkedActive(const ResourcePlan& plan, uint32_t source);
bool WalkedImageActive(const ResourcePlan& plan, uint32_t image);
// While set (per thread; null to end), the four readers above read this scratch of a walk run with
// own_scratch instead of the plan's.
void SrtWalkerScratchOverride(const uint64_t* scratch);
// Worker mode (split-pass pre-walks on worker threads): a load that would need the GPU thread (a
// GPU-written page, a fault) completes as zero and marks the walk as failed instead.
void SrtWalkerSetWorker(bool on);
// Run-time buffer requests (ResourceTracking.h) are made only once this was called with true (the staged
// pipeline turns them on: without the census wait these loads are what the walk waits for).
void SrtWalkerEnableRuntimeBuffers(bool on);
[[nodiscard]] bool SrtWalkerIsWorker();
void SrtWalkerBail();
[[nodiscard]] bool SrtWalkerBailed();
// Length of the guest load at rip if it belongs to the walker running on this thread, else 0.
// The exception handler completes such a load from the backing, else as a zero read.
uint32_t SrtWalkerLoadLength(uint64_t rip);
// [diag] The exception handler names the walker load it completes (what the loaded value feeds:
// flat slots, 4- or 8-DWORD descriptors, conditions, host values, other loads' addresses) for the
// flush diagnostics of the reads it causes on this thread.
void        SrtWalkerNoteFault(uint64_t rip);
// The walker tests the buffer cache's GPU-dirty bits before each guest load and synchronizes
// GPU-written pages in SrtWalkerSlowLoad (rip: the load's code address) instead of faulting.
void        SrtWalkerSetDirtyTable(const void* regions, size_t words_offset);
// The same test for one address: the GPU wrote its page and the bytes are not in guest memory yet.
bool        SrtWalkerGpuDirty(uint64_t address);
uint32_t    SrtWalkerSlowLoad(uint64_t address, uint64_t rip);
// Queue yield. The console runs its command queues side by side; here one thread processes them in
// turn. A compute dispatch whose walk needs bytes the GPU has not written yet used to wait for the
// GPU on the spot. Where the packet can be run again later (armed by the command processor) and the
// walk belongs to a plain compute program (allowed by the pipeline cache), the walk is abandoned
// instead: what is recorded is submitted, the walk's loads return 0, the dispatch is not issued, and
// the command processor suspends its queue until that submission has finished, working on another
// queue meanwhile. Opt-in (see QueueYieldPossible in graphicsRun.cpp): it gains nothing so far.
void SrtWalkerArmYield(bool armed);
bool SrtWalkerYieldArmed();
void SrtWalkerAllowYield(bool allowed);
bool SrtWalkerYielded();
bool SrtWalkerTakeYield(uint64_t& tick); // ends an abandoned walk's state; the tick to wait for
void        SrtWalkerDiagReport(); // [diag] every 2 s at most
const char* SrtWalkerFaultClass();
void        SrtWalkerClearFault();
// GPU copy of shader-only flat DWORDs: while allowed (MaterializeResources' walk), a walker load
// whose value only fills flat slots unchanged can complete as zero when its bytes are GPU-written;
// the slots and the address are recorded for the renderer to copy on the GPU.
bool                                       SrtWalkerDeferToGpu(uint64_t rip, uint64_t address);
void                                       SrtWalkerAllowGpuFills(bool allow);
uint64_t                                   SrtWalkerDiagWindowLoad(); // [diag]
void                                       SrtWalkerDiagDumpWalk(const char* why); // [diag]
uint64_t                                   SrtWalkerDiagFirstLoad();               // [diag] 0: no slow load in the walk
// By-address windows: the bounds of the walk just made (see ResourceSnapshot::window_bounds), and the renderer's
// report of where a buffer written by address really lay (a synchronized walk), from which the bounds are learned.
std::vector<ResourceSnapshot::WindowBound> SrtWalkerTakeWindowBounds();
void SrtWalkerNoteWindowRange(uint64_t shader_hash, uint32_t source, uint64_t begin, uint64_t end);
std::vector<std::pair<uint32_t, uint64_t>> SrtWalkerTakeGpuFills();
// [diag] KYTY_WINDOW_SHADOW=3/4: writes the recorded values over the walk's flat table.
void                                       SrtWalkerShadowPoke(std::vector<uint32_t>& flat);

// Nonnegative affine coefficients: element zero is constant, remaining elements are
// caller-selected leaves. Runtime range proofs must additionally exclude U32 wrap.
template <size_t Size>
std::optional<std::array<uint64_t, Size>> AffineIndex(
    Value value, const auto& resolve, const auto& leaf, uint32_t depth = 0) {
	value = resolve(value);
	if (depth > 32u || value.GetType() != Type::U32) return {};
	std::array<uint64_t, Size> result {};
	if (value.IsImmediate()) {
		result[0] = value.U32();
		return result;
	}
	if (const auto index = leaf(value)) {
		result[*index] = 1u;
		return result;
	}
	const auto* inst = value.TryInstruction();
	if (inst == nullptr) return {};
	const auto op = inst->GetOpcode();
	if (op != ValueOpcode::IAdd32 && op != ValueOpcode::IMul32 &&
	    op != ValueOpcode::ShiftLeftLogical32) return {};
	auto left = AffineIndex<Size>(inst->Arg(0), resolve, leaf, depth + 1u);
	auto right = AffineIndex<Size>(inst->Arg(1), resolve, leaf, depth + 1u);
	if (!left || !right) return {};
	const auto constant = [](const auto& coefficients) {
		return std::ranges::all_of(std::span(coefficients).subspan(1u),
		                          [](uint64_t coefficient) { return coefficient == 0u; });
	};
	if (op == ValueOpcode::IMul32 && !constant(*right)) std::swap(left, right);
	if (op != ValueOpcode::IAdd32 && !constant(*right)) return {};
	if (op == ValueOpcode::ShiftLeftLogical32) {
		if ((*right)[0] >= 32u) return {};
		(*right)[0] = uint64_t {1} << (*right)[0];
	}
	for (size_t index = 0; index < Size; ++index) {
		(*left)[index] = op == ValueOpcode::IAdd32
		    ? (*left)[index] + (*right)[index] : (*left)[index] * (*right)[0];
		if ((*left)[index] > UINT32_MAX) return {};
	}
	return left;
}

} // namespace Libs::Graphics::ShaderRecompiler::IR

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SRTWALKER_H_ */
