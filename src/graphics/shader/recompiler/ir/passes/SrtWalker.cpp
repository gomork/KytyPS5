#include <fmt/format.h>
#include <intrin.h>
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/ir/passes/ResourceTracking.h"
#include "common/diagSwitch.h"

#include "common/abi.h"
#include "common/assert.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "kernel/memory.h"

#include <xbyak/xbyak.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <deque>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Libs::Graphics {
int DiagGpuCopyCovers(uint64_t address); // [diag] bufferCache.cpp
int DiagCurrentGuestQueue();              // [diag] graphicsRun.cpp
// bufferCache.cpp: submits what is recorded when the GPU has not finished it; the tick to wait for.
bool QueueYieldFlush(uint64_t& tick);
// bufferCache.cpp: the value a small immediate fill (DMA_DATA) left at the address, while that fill is
// still the newest GPU-timeline write of the bytes.
bool KnownGpuDword(uint64_t vaddr, uint32_t& value);
} // namespace Libs::Graphics

namespace Libs::Graphics::ShaderRecompiler::IR {

SrtRuntime SrtReadCapture::ObservedRuntime() {
	auto runtime = m_source;
	runtime.userdata = this;
	runtime.read_specialization_memory = m_source.read_specialization_memory != nullptr
	                                         ? Read : nullptr;
	return runtime;
}

bool SrtReadCapture::Read(void* userdata, uint64_t address, std::span<uint32_t> values) {
	auto& capture = *static_cast<SrtReadCapture*>(userdata);
	if (!capture.m_source.read_specialization_memory(capture.m_source.userdata, address, values)) {
		return false;
	}
	capture.m_ranges.emplace_back(address, values.size_bytes());
	return true;
}

namespace {

bool IsRawRead(const ResourcePlan& values, const Inst& inst) {
	const auto op = inst.GetOpcode();
	if (op != ValueOpcode::LoadAddressU32 && op != ValueOpcode::ReadConstBuffer &&
	    op != ValueOpcode::LoadBufferU32) {
		return false;
	}
	const auto index = inst.Flags<MemoryFlags>().index;
	if (index >= values.memory_info.size()) {
		return false;
	}
	const auto& memory = values.memory_info[index];
	if (op != ValueOpcode::LoadBufferU32) {
		return (op == ValueOpcode::LoadAddressU32 && memory.kind == ResourceKind::ScalarAddress) ||
		       (op == ValueOpcode::ReadConstBuffer && memory.kind == ResourceKind::ScalarBuffer);
	}
	if (inst.NumArgs() != 5u || memory.kind != ResourceKind::Buffer || memory.typed ||
	    memory.formatted || memory.coherent || memory.data_bits != 32u ||
	    memory.data_dwords != 1u || memory.idxen || memory.offen || memory.offset != 0u ||
	    inst.Arg(4).GetType() != Type::U1) {
		return false;
	}
	for (uint32_t arg = 1; arg <= 3; ++arg) {
		if (inst.Arg(arg).Resolve() != Value(0u)) return false;
	}
	return true;
}

bool IsDescriptorHandle(ValueOpcode opcode) {
	switch (opcode) {
		case ValueOpcode::GetBufferResource:
		case ValueOpcode::GetAddressResource:
		case ValueOpcode::GetImageResource:
		case ValueOpcode::GetSamplerResource: return true;
		default: return false;
	}
}

bool IsRuntimeSelect(ValueOpcode op) {
	return op == ValueOpcode::SelectU1 || op == ValueOpcode::SelectU32 ||
	       op == ValueOpcode::SelectF32;
}

bool IsRuntimeUniformOp(ValueOpcode op) {
	switch (op) {
		case ValueOpcode::ConditionRef:
		case ValueOpcode::BitCastU32F32:
		case ValueOpcode::BitCastF32U32:
		case ValueOpcode::ConvertU32F32:
		case ValueOpcode::ConvertS32F32:
		case ValueOpcode::ConvertF32U32:
		case ValueOpcode::CompositeConstructU64:
		case ValueOpcode::CompositeExtractU64:
		case ValueOpcode::CompositeConstructU32x2:
		case ValueOpcode::CompositeExtractU32x2:
		case ValueOpcode::BitFieldInsert:
		case ValueOpcode::BitFieldUExtract:
		case ValueOpcode::BitFieldSExtract:
		case ValueOpcode::IAdd32:
		case ValueOpcode::IAdd64:
		case ValueOpcode::ISub32:
		case ValueOpcode::ISub64:
		case ValueOpcode::IMul32:
		case ValueOpcode::UMulHi:
		case ValueOpcode::UMin32:
		case ValueOpcode::UMax32:
		case ValueOpcode::SMin32:
		case ValueOpcode::SMax32:
		case ValueOpcode::ShiftLeftLogical32:
		case ValueOpcode::ShiftLeftLogical64:
		case ValueOpcode::ShiftRightLogical32:
		case ValueOpcode::ShiftRightLogical64:
		case ValueOpcode::ShiftRightArithmetic32:
		case ValueOpcode::ShiftRightArithmetic64:
		case ValueOpcode::BitwiseAnd32:
		case ValueOpcode::BitwiseAnd64:
		case ValueOpcode::BitwiseOr32:
		case ValueOpcode::BitwiseXor32:
		case ValueOpcode::BitwiseNot32:
		case ValueOpcode::SelectU1:
		case ValueOpcode::SelectU32:
		case ValueOpcode::SelectF32:
		case ValueOpcode::ULessThan32:
		case ValueOpcode::ULessThanEqual32:
		case ValueOpcode::IEqual32:
		case ValueOpcode::IEqual64:
		case ValueOpcode::UGreaterThan32:
		case ValueOpcode::SGreaterThanEqual32:
		case ValueOpcode::INotEqual32:
		case ValueOpcode::INotEqual64:
		case ValueOpcode::LogicalOr:
		case ValueOpcode::LogicalAnd:
		case ValueOpcode::LogicalXor:
		case ValueOpcode::LogicalNot:
		case ValueOpcode::FPOrdLessThanEqual32:
		case ValueOpcode::FPOrdGreaterThanEqual32:
		case ValueOpcode::FPIsNan32:
		case ValueOpcode::FPMul32:
		case ValueOpcode::FPRecipIFlag32:
		case ValueOpcode::FPTrunc32: return true;
		default: return false;
	}
}

bool ImmediateBits(Value value, uint64_t& bits) {
	switch (value.GetType()) {
		case Type::U1: bits = value.U1(); return true;
		case Type::U8: bits = value.U8(); return true;
		case Type::U16: bits = value.U16(); return true;
		case Type::U32: bits = value.U32(); return true;
		case Type::U64: bits = value.U64(); return true;
		case Type::F32: bits = std::bit_cast<uint32_t>(value.F32Value()); return true;
		default: return false;
	}
}

// Scratch layout in bytes: per descriptor source its eight DWORDs and a known DWORD, one
// activity byte per source, then per image, then one qword per walked value (all ones when
// unknown). The walker's value slots, reachability, states, read bases and captured addresses
// follow.
constexpr uint32_t DescriptorStride = 9u * sizeof(uint32_t);

uint32_t ActiveOffset(const ResourcePlan& plan) {
	return static_cast<uint32_t>(plan.descriptor_sources.size()) * DescriptorStride;
}

uint32_t OutputOffset(const ResourcePlan& plan) {
	const auto active = plan.descriptor_sources.size() + plan.info.images.size();
	return (ActiveOffset(plan) + static_cast<uint32_t>(active) + 7u) & ~7u;
}

// A walk's own scratch that the Walked* readers use on this thread instead of the plan's (resolve thread).
thread_local const uint64_t* t_scratch_override = nullptr;

const uint8_t* Scratch(const ResourcePlan& plan) {
	if (const auto* const own = t_scratch_override; own != nullptr) [[unlikely]]
		return reinterpret_cast<const uint8_t*>(own);
	return reinterpret_cast<const uint8_t*>(plan.srt_scratch.data());
}

thread_local const Xbyak::CodeGenerator* t_running_walker = nullptr;
thread_local const ResourcePlan*         t_walk_plan      = nullptr; // [diag] the plan being walked

// [diag] What each walker's guest loads feed (bit set), by code offset of the load instruction.
enum LoadUse : uint8_t {
	UseFlat = 1, UseDescriptor4 = 2, UseDescriptor8 = 4, UseCondition = 8, UseHostValue = 16, UsePointer = 32,
	UseFlatDerived = 64 // a flat slot takes a value computed from the load, not the load itself
};
struct LoadSite {
	uint32_t              offset = 0; // code offset of the load instruction
	uint8_t               uses   = 0;
	std::vector<uint32_t> flat;       // flat DWORDs that take the loaded value unchanged
	std::vector<uint32_t> sources;    // 4-dword descriptor sources the loaded value goes into
	bool operator<(const LoadSite& other) const { return offset < other.offset; }
};
std::mutex                                                             g_load_sites_mutex;
std::unordered_map<const Xbyak::CodeGenerator*, std::vector<LoadSite>> g_load_sites;
thread_local const char*                                               t_walker_fault_class = nullptr;
// Software check of GPU-written pages before each walker load (instead of relying on the page
// fault): the buffer cache's tracker region table and the GPU-dirty words' offset in a region.
const void* g_dirty_regions      = nullptr;
size_t      g_dirty_words_offset = 0;
// Run-time switch (C:/Dev/kyty_walkercheck_off), read by the generated code.
uint8_t     g_walker_check_on    = 1;
struct DiagWalkerCheck {
	std::atomic<uint64_t> slow {0}, deferred {0}, synced {0};
	// [diag] speculation viability: loads whose bytes were GPU-written and pending, and how often the
	// guest's unsynchronized value equalled the synchronized one.
	std::atomic<uint64_t> pending {0}, same {0}, differ {0};
	std::atomic<uint64_t> differ_by_class[128] {};
	// [diag] Clean reads (page marked, bytes not GPU-written), time by part in TSC ticks, loads by
	// materialize kind, and the synchronized loads that took over 20 us (a wait).
	std::atomic<uint64_t> clean {0}, serve_ticks {0}, clean_ticks {0}, sync_ticks {0}, waits {0}, wait_ticks {0};
	std::atomic<uint64_t> by_kind[5] {};
	// Loads answered from a known fill value; with the path off, how many such values were compared with
	// the synchronized one and how many differed.
	std::atomic<uint64_t> known {0}, known_checked {0}, known_differ {0};
	std::atomic<uint64_t> yields {0}; // walks abandoned for a queue yield
} g_diag_walker_check;
struct DiagWaitReader {
	uint64_t count = 0, ticks = 0, address = 0;
	// All synchronized loads; those whose bytes were GPU-written and pending; of those, how many read a
	// value different from the unsynchronized one (and the last such pair).
	uint64_t loads = 0, pending = 0, differ = 0;
	uint32_t stale = 0, value = 0;
	// Pending loads whose bytes a GPU-timeline copy or fill wrote, by kind (see DiagGpuCopyCovers).
	std::array<uint64_t, 5> copied {};
	int                     queue = -1; // guest queue of the last such load
};
thread_local bool     t_sync_pending = false;
thread_local uint32_t t_sync_stale   = 0;
std::map<std::pair<uint64_t, uint32_t>, DiagWaitReader> g_diag_wait_readers; // GPU thread only
thread_local uint8_t t_last_site_uses = 0;
// GPU copy of shader-only flat DWORDs (MaterializeResources' walk only).
thread_local bool                                       t_allow_gpu_fills = false;
thread_local std::vector<std::pair<uint32_t, uint64_t>> t_gpu_fills;
// [diag] KYTY_WINDOW_SHADOW=3/4: (flat DWORD index, value) written over the walk's flat table afterwards.
thread_local std::vector<std::pair<uint32_t, uint32_t>> t_shadow_pokes;

class RuntimeValidator {
public:
	explicit RuntimeValidator(const ResourcePlan& program, RuntimeValueType type,
	                          bool wave_uniform = false)
	    : m_program(program), m_type(type), m_wave_uniform(wave_uniform) {}

	bool Run(Value value) { return Validate(value); }

private:
	bool ValidateArguments(const Inst& inst, bool require_uniform) {
		for (size_t index = 0; index < inst.NumArgs(); index++) {
			if (!Validate(inst.Arg(index), require_uniform)) return false;
		}
		return true;
	}

	bool Validate(Value value, bool require_uniform = true) {
		value = value.Resolve();
		// Host floating-point evaluation does not model shader rounding/denormal modes.
		if (m_type != RuntimeValueType::Any &&
		    TypesOverlap(value.GetType(), Type::F16 | Type::F32 | Type::F32x2)) {
			return false;
		}
		const auto* inst = value.TryInstruction();
		if (inst == nullptr) {
			if (!require_uniform) return true;
			switch (value.GetType()) {
				case Type::U1:
				case Type::U8:
				case Type::U16:
				case Type::U32:
				case Type::U64:
				case Type::F32: return true;
				default: return false;
			}
		}
		if (require_uniform && !m_active_mask.IsEmpty() && value == m_active_mask) return true;
		auto& validated = require_uniform ? m_validated_uniform : m_validated_dependencies;
		const bool cacheable = !require_uniform || m_active_mask.IsEmpty();
		if (cacheable && validated.contains(inst)) return true;
		if (!m_visiting.insert(inst).second) {
			return !require_uniform;
		}
		const auto lane_reads = m_lane_reads;
		const auto finish = [&](bool valid) {
			m_visiting.erase(inst);
			// A lane read can skip a cyclic operand under its own EXEC mask. Only
			// reuse uniform proofs which traversed the whole unmasked expression.
			if (valid && cacheable && (!require_uniform || lane_reads == m_lane_reads))
				validated.insert(inst);
			return valid;
		};
		const auto op = inst->GetOpcode();
		if (m_type == RuntimeValueType::ImmutableInteger &&
		    (op == ValueOpcode::ReadConst || BufferAccessOf(op) != BufferAccess::None ||
		     AddressOpcodeInfoOf(op).access != AddressAccess::None ||
		     ImageOpcodeInfoOf(op).access != ImageAccess::None ||
		     SharedAccessOf(op) != SharedAccess::None)) {
			return finish(false);
		}
		if (op == ValueOpcode::ReadConst) {
			const auto slot = inst->NumArgs() == 2 ? inst->Arg(1).Resolve() : Value {};
			if (inst->NumArgs() != 2 || inst->Arg(0).Resolve().TryInstruction() == nullptr ||
			    inst->Arg(0).Resolve().TryInstruction()->GetOpcode() !=
			        ValueOpcode::GetSrtResource ||
			    !slot.IsImmediate() || slot.GetType() != Type::U32 ||
			    slot.U32() >= m_program.srt_reads.size()) {
				return finish(false);
			}
			if (m_type != RuntimeValueType::Any) {
				const auto active_mask = m_active_mask;
				m_active_mask          = {};
				const bool valid       = Validate(m_program.srt_reads[slot.U32()].value);
				m_active_mask          = active_mask;
				if (!valid) return finish(false);
			}
		}
		if (!require_uniform) return finish(ValidateArguments(*inst, false));
		if (!m_active_mask.IsEmpty() && IsRuntimeSelect(op) && inst->NumArgs() == 3 &&
		    inst->Arg(0).Resolve() == m_active_mask) {
			// Empty EXEC reads lane zero, so ignored operands still require integer types.
			if (m_type != RuntimeValueType::Any && !Validate(inst->Arg(2), false)) {
				return finish(false);
			}
			return finish(Validate(inst->Arg(1)));
		}
		if (op == ValueOpcode::UndefU1 || op == ValueOpcode::UndefU32 || op == ValueOpcode::Void) {
			return finish(false);
		}
		if (op == ValueOpcode::GetUserData) {
			if (inst->NumArgs() != 1 || inst->Arg(0).GetType() != Type::ScalarReg) {
				return finish(false);
			}
			const auto reg = RegIndex(inst->Arg(0).ScalarRegister());
			if (reg < m_program.user_data_base ||
			    reg - m_program.user_data_base >= m_program.user_data_count) {
				return finish(false);
			}
			return finish(true);
		}
		if (op == ValueOpcode::GetShaderBase) {
			if (inst->NumArgs() != 0) {
				return finish(false);
			}
			return finish(true);
		}
		if (m_wave_uniform && op == ValueOpcode::GetBuiltin) {
			const auto axis = inst->NumArgs() == 2u ? inst->Arg(1).Resolve() : Value {};
			return finish(m_program.stage == ShaderType::Compute && inst->NumArgs() == 2u &&
			              inst->Arg(0) == Value(static_cast<uint32_t>(StageInputKind::WorkgroupId)) &&
			              axis.IsImmediate() && axis.GetType() == Type::U32 && axis.U32() < 3u);
		}
		if (op == ValueOpcode::Phi) {
			const auto invariant = ResolveInvariantPhi(m_program, value);
			if (invariant.IsEmpty() ||
			    (m_type != RuntimeValueType::Any && !ValidateArguments(*inst, false))) {
				return finish(false);
			}
			return finish(Validate(invariant));
		}
		if (op == ValueOpcode::ReadFirstLane) {
			++m_lane_reads;
			if (inst->NumArgs() != 2 || inst->Arg(0).GetType() != Type::U32 ||
			    inst->Arg(1).GetType() != Type::U1) {
				return finish(false);
			}
			if (m_type != RuntimeValueType::Any && !Validate(inst->Arg(1), false)) {
				return finish(false);
			}
			const auto active_mask = m_active_mask;
			m_active_mask          = inst->Arg(1).Resolve();
			const bool valid       = Validate(inst->Arg(0));
			m_active_mask          = active_mask;
			return finish(valid);
		}
		if (op == ValueOpcode::GetSrtResource) {
			if (inst->NumArgs() != 0) {
				return finish(false);
			}
			return finish(true);
		}
		if (op == ValueOpcode::LoadAddressU32 || op == ValueOpcode::ReadConstBuffer ||
		    op == ValueOpcode::LoadBufferU32) {
			const auto  expected = op == ValueOpcode::LoadAddressU32
			                           ? ValueOpcode::GetAddressResource
			                           : ValueOpcode::GetBufferResource;
			const auto* handle = inst->NumArgs() != 0 ? inst->Arg(0).ResolveInstruction() : nullptr;
			if (!IsRawRead(m_program, *inst) || handle == nullptr ||
			    handle->GetOpcode() != expected) {
				return finish(false);
			}
			if (op == ValueOpcode::LoadBufferU32) {
				const auto guard = inst->Arg(4).Resolve();
				return finish(Validate(inst->Arg(0)) &&
				              ((!m_active_mask.IsEmpty() && guard == m_active_mask) || Validate(guard)));
			}
		} else if (op == ValueOpcode::CompositeExtractU64) {
			const auto index = inst->NumArgs() == 2 ? inst->Arg(1).Resolve() : Value {};
			if (!index.IsImmediate() || index.GetType() != Type::U32 || index.U32() >= 2u) {
				return finish(false);
			}
		} else if (op == ValueOpcode::CompositeExtractU32x2) {
			const auto* source = inst->NumArgs() == 2 ? inst->Arg(0).ResolveInstruction() : nullptr;
			const auto  index  = inst->NumArgs() == 2 ? inst->Arg(1).Resolve() : Value {};
			if (source == nullptr || !index.IsImmediate() || index.GetType() != Type::U32 ||
			    index.U32() >= 2u || source->GetOpcode() != ValueOpcode::CompositeConstructU32x2) {
				return finish(false);
			}
		}
		if (IsDescriptorHandle(op)) {
			size_t expected = 4u;
			if (op == ValueOpcode::GetImageResource) {
				expected = 8u;
			} else if (op == ValueOpcode::GetAddressResource) {
				expected = 2u;
			}
			if (inst->NumArgs() != expected) {
				return finish(false);
			}
		} else if (op != ValueOpcode::ReadConst && op != ValueOpcode::ReadConstBuffer &&
		           op != ValueOpcode::LoadAddressU32 && !IsRuntimeUniformOp(op)) {
			return finish(false);
		}
		return finish(ValidateArguments(*inst, true));
	}

	const ResourcePlan&             m_program;
	RuntimeValueType                m_type;
	bool                            m_wave_uniform;
	Value                           m_active_mask;
	std::unordered_set<const Inst*> m_visiting;
	std::unordered_set<const Inst*> m_validated_dependencies;
	std::unordered_set<const Inst*> m_validated_uniform;
	size_t                          m_lane_reads = 0;
};

// Emits one x86 function per plan. Each value, per EXEC-mask context, is a memoized thunk with a
// state byte (0 unevaluated, 1 unknown or in progress, 2 known, 3 a control Phi holding its first
// value) and a qword slot; a reference is `call thunk; cmp state, 2`. A value the walk body already
// referenced is tested first and its call runs out of line. Operands that are unknown, constant or
// plain user data are folded at emission. Registers: rdi user data, rsi flat buffer, rdx scratch
// plus m_bias, r8 capture cursor.
class WalkerCompiler {
public:
	WalkerCompiler(ResourcePlan& plan, Xbyak::CodeGenerator& code): m_plan(plan), m_code(code), m_memo(1) {}

	void Compile(std::span<const Value> values);

private:
	enum class Kind : uint8_t { Unknown, Constant, UserData, ShaderBase, Node };
	struct Operand {
		Kind     kind  = Kind::Unknown;
		uint64_t value = 0;

		bool operator==(const Operand& other) const = default;
	};
	// masked: the operand depends on its context's EXEC mask, so it is not the root context's.
	struct Ref {
		Operand operand;
		bool    masked = false;
	};
	struct Node {
		const Inst*          inst    = nullptr;
		uint32_t             context = 0;
		Operand              result;
		std::vector<Operand> args;
		uint32_t             slot = 0, state = 0;
		Xbyak::Label         label;
		bool                 pending = true, referenced = false, masked = false, called = false;
	};
	// An out-of-line thunk call for a walk body reference to a value the body referenced before.
	struct Stub {
		Operand             operand;
		const Xbyak::Label* unknown = nullptr;
		Xbyak::Label        entry, back;
	};

	static constexpr auto Near = Xbyak::CodeGenerator::T_NEAR;

	// The scratch address at offset; offsets m_reach to m_reach + 255 take 8-bit displacements.
	Xbyak::RegExp At(size_t offset) const { return m_code.rdx - m_bias + offset; }

	bool Thunk(uint32_t index) const {
		const auto& node = m_nodes[index];
		return node.referenced || node.result == Operand {Kind::Node, index};
	}
	static bool MayBeUnknown(const Operand& operand) {
		return operand.kind == Kind::Unknown || operand.kind == Kind::Node;
	}

	uint32_t Context(Value mask) {
		mask = mask.Resolve();
		const auto found = std::ranges::find(m_masks, mask);
		if (found != m_masks.end()) return static_cast<uint32_t>(found - m_masks.begin());
		m_masks.push_back(mask);
		m_memo.emplace_back();
		return static_cast<uint32_t>(m_masks.size() - 1u);
	}

	void AddOutput(Value value, uint32_t gate);
	void Consume(std::vector<std::vector<uint32_t>>& gates);
	Ref Evaluate(Value value, uint32_t context);
	Operand Analyze(uint32_t index);
	Operand AnalyzeRead(Node& node, const auto& arg, Operand self);
	void Layout();
	void Gate(std::vector<uint32_t>& gates, const Xbyak::Label& skip);
	void Zero(uint32_t offset, uint32_t size);
	void Branch(const Operand& operand, const Xbyak::Label& unknown);
	void Load(const Xbyak::Reg64& reg, const Operand& operand);
	void Base(const Operand& low, const Operand& high);
	void Fetch(const Operand& operand, const Xbyak::Label& unknown);
	void Set(void (Xbyak::CodeGenerator::*condition)(const Xbyak::Operand&));
	void Store(const Node& node);
	void EmitNode(uint32_t index);
	void EmitRead(const Node& node);
	void EmitStrict(const Node& node);
	Xbyak::Label m_slow_load; // shared out-of-line call of SrtWalkerSlowLoad
	bool         m_slow_used = false;
	void ClassifyLoads(const std::vector<Operand>& conditions, const std::vector<Operand>& reads,
	                   const std::vector<std::vector<Operand>>& descriptors, const std::vector<Operand>& outputs);
	std::vector<std::pair<uint32_t, const Node*>> m_load_sites; // [diag] code offset, load node

	ResourcePlan&                                     m_plan;
	Xbyak::CodeGenerator&                             m_code;
	std::vector<Value>                                m_masks {Value {}};
	std::deque<Node>                                  m_nodes;
	// Node index per value, per mask context.
	std::vector<std::unordered_map<const Inst*, uint32_t>> m_memo;
	std::unordered_map<const Inst*, Value>               m_invariant_phis;
	std::vector<Value>                                m_outputs;
	std::vector<std::vector<uint32_t>>                m_output_gates;
	// Per user-data base pair of a read, the scratch slot holding the base for the walk.
	std::map<std::pair<uint64_t, uint64_t>, uint32_t> m_bases;
	std::deque<Stub>                                  m_stubs;
	Xbyak::Label                                      m_ret;
	uint32_t m_shader_base = 0, m_reach = 0, m_states = 0, m_states_end = 0, m_bias = 0;
	uint32_t m_user_data = 0, m_captures = 0;
	bool     m_body = true;
};

void WalkerCompiler::AddOutput(Value value, uint32_t gate) {
	const auto* inst = value.Resolve().TryInstruction();
	if (inst == nullptr) return;
	auto index = inst->WalkOutput();
	if (index >= m_outputs.size() || m_outputs[index].TryInstruction() != inst) {
		index = static_cast<uint32_t>(m_outputs.size());
		inst->SetWalkOutput(index);
		m_outputs.push_back(value.Resolve());
		m_output_gates.emplace_back();
	}
	m_output_gates[index].push_back(gate);
}

// Mirrors MaterializeResources: each descriptor it reads back is gated by the activity of the
// resource root that needs it, and so are an indirect root's selector values.
void WalkerCompiler::Consume(std::vector<std::vector<uint32_t>>& gates) {
	const auto& sources = m_plan.descriptor_sources;
	const auto  consume = [&](uint32_t root) {
		if (root >= sources.size()) return;
		const auto& indirect = sources[root].indirect_descriptor;
		if (!indirect) {
			gates[root].push_back(root);
			return;
		}
		const auto add = [&](uint32_t source) {
			if (source < sources.size()) gates[source].push_back(root);
		};
		if (indirect->sources.empty()) {
			add(indirect->table_source);
			if (indirect->selector) {
				add(indirect->selector->source);
				if (indirect->selector->rows) add(indirect->selector->rows->source);
			}
		}
		for (const auto source: indirect->sources) add(source);
		AddOutput(indirect->key_count, root);
		AddOutput(indirect->selector_first, root);
		AddOutput(indirect->selector_mask, root);
	};
	for (const auto& buffer: m_plan.info.buffers) consume(buffer.source);
	for (const auto& image: m_plan.info.images) consume(image.source);
	for (const auto& sampler: m_plan.info.samplers) {
		const auto* indirect = sampler.source < sources.size() && sources[sampler.source].indirect_descriptor
		    ? &*sources[sampler.source].indirect_descriptor : nullptr;
		if (indirect == nullptr || indirect->sources.empty()) {
			consume(sampler.source);
		} else if (indirect->sources[0] < sources.size()) {
			gates[indirect->sources[0]].push_back(indirect->sources[0]);
		}
	}
	const auto& fill = m_plan.uniform_fill;
	if (fill.fill.words != 0) {
		AddOutput(fill.pattern_size, UINT32_MAX);
		AddOutput(fill.element_count, UINT32_MAX);
		for (const auto value: fill.values) AddOutput(value, UINT32_MAX);
	}
}

WalkerCompiler::Ref WalkerCompiler::Evaluate(Value value, uint32_t context) {
	value = value.Resolve();
	if (value.IsEmpty()) return {};
	if (value.IsImmediate()) {
		uint64_t bits = 0;
		return ImmediateBits(value, bits) ? Ref {{Kind::Constant, bits}} : Ref {};
	}
	const auto mask = m_masks[context];
	if (context != 0 && value == mask) return {{Kind::Constant, 1u}, true};
	const auto* inst = value.TryInstruction();
	if (inst == nullptr) return {};
	const auto op = inst->GetOpcode();
	if (context != 0 && IsRuntimeSelect(op) && inst->NumArgs() == 3 && inst->Arg(0).Resolve() == mask) {
		return {Evaluate(inst->Arg(1), context).operand, true};
	}
	switch (op) {
		case ValueOpcode::BitCastU32F32:
		case ValueOpcode::BitCastF32U32:
		case ValueOpcode::ConditionRef: return Evaluate(inst->Arg(0), context);
		case ValueOpcode::CompositeExtractU32x2: {
			const auto* source = inst->Arg(0).ResolveInstruction();
			const auto  index  = inst->Arg(1).Resolve();
			if (source == nullptr || source->GetOpcode() != ValueOpcode::CompositeConstructU32x2 ||
			    !index.IsImmediate() || index.GetType() != Type::U32 || index.U32() >= 2u) return {};
			return Evaluate(source->Arg(index.U32()), context);
		}
		case ValueOpcode::ReadFirstLane:
			// The lane read does not depend on the EXEC mask it is read under.
			return {Evaluate(inst->Arg(0), Context(inst->Arg(1))).operand};
		case ValueOpcode::GetUserData: {
			const auto reg = RegIndex(inst->Arg(0).ScalarRegister());
			if (reg < m_plan.user_data_base || reg - m_plan.user_data_base >= m_plan.user_data_count) return {};
			return {{Kind::UserData, reg - m_plan.user_data_base}};
		}
		case ValueOpcode::GetShaderBase: return {{Kind::ShaderBase}};
		case ValueOpcode::Phi:
			if (!m_plan.control_phi_predecessors.contains(inst)) {
				const auto [invariant, inserted] = m_invariant_phis.try_emplace(inst);
				if (inserted) invariant->second = ResolveInvariantPhi(m_plan, value);
				return invariant->second.IsEmpty() ? Ref {} : Evaluate(invariant->second, context);
			}
			break;
		default: break;
	}
	const auto [found, inserted] = m_memo[context].try_emplace(inst, static_cast<uint32_t>(m_nodes.size()));
	const auto index = found->second;
	if (!inserted) {
		auto& node = m_nodes[index];
		if (!node.pending) return {node.result, node.masked};
		// A cycle: the thunk reads as unknown while it runs.
		node.referenced = true;
		return {{Kind::Node, index}, context != 0};
	}
	auto& node   = m_nodes.emplace_back();
	node.inst    = inst;
	node.context = context;
	node.result  = Analyze(index);
	node.pending = false;
	if (context != 0 && !node.masked && !node.referenced) {
		node.result = Evaluate(value, 0).operand;
		return {node.result};
	}
	return {node.result, node.masked};
}

WalkerCompiler::Operand WalkerCompiler::Analyze(uint32_t index) {
	auto&       node = m_nodes[index];
	const auto& inst = *node.inst;
	const auto  self = Operand {Kind::Node, index};
	const auto  arg  = [&](Value value) {
		const auto ref = Evaluate(value, node.context);
		node.masked |= ref.masked;
		return ref.operand;
	};
	const auto constant = [](uint64_t value) { return Operand {Kind::Constant, value}; };
	switch (inst.GetOpcode()) {
		case ValueOpcode::Phi: {
			bool known = false;
			for (size_t i = 0; i < inst.NumArgs(); ++i) {
				node.args.push_back(arg(inst.Arg(i)));
				known |= node.args.back().kind != Kind::Unknown;
			}
			return known ? self : Operand {};
		}
		case ValueOpcode::LoadAddressU32:
		case ValueOpcode::ReadConstBuffer:
		case ValueOpcode::LoadBufferU32: return AnalyzeRead(node, arg, self);
		case ValueOpcode::SelectU1:
		case ValueOpcode::SelectU32:
		case ValueOpcode::SelectF32: {
			const auto predicate = arg(inst.Arg(0));
			if (predicate.kind == Kind::Unknown) return {};
			if (predicate.kind == Kind::Constant) return arg(inst.Arg(predicate.value != 0u ? 1 : 2));
			node.args = {predicate, arg(inst.Arg(1)), arg(inst.Arg(2))};
			return node.args[1].kind == Kind::Unknown && node.args[2].kind == Kind::Unknown ? Operand {} : self;
		}
		case ValueOpcode::ULessThan32:
		case ValueOpcode::ULessThanEqual32: {
			// No U32 is below zero and every U32 is at least zero, including an unknown loop-carried
			// or varying lane value. args[0] is that zero-tested bound.
			const bool less  = inst.GetOpcode() == ValueOpcode::ULessThan32;
			const auto bound = arg(inst.Arg(less ? 1 : 0));
			if (bound.kind == Kind::Unknown) return {};
			if (bound.kind == Kind::Constant && static_cast<uint32_t>(bound.value) == 0u) return constant(!less);
			node.args = {bound, arg(inst.Arg(less ? 0 : 1))};
			return node.args[1].kind == Kind::Unknown && bound.kind == Kind::Constant ? Operand {} : self;
		}
		case ValueOpcode::LogicalOr:
		case ValueOpcode::LogicalAnd: {
			// A deciding operand, nonzero for Or and zero for And, fixes the result.
			const bool conjunction = inst.GetOpcode() == ValueOpcode::LogicalAnd;
			const auto decides     = [&](const Operand& x) {
				return x.kind == Kind::Constant && (x.value == 0u) == conjunction;
			};
			const auto a = arg(inst.Arg(0));
			if (decides(a)) return constant(!conjunction);
			const auto b = arg(inst.Arg(1));
			if (decides(b)) return constant(!conjunction);
			if (a.kind == Kind::Constant && b.kind == Kind::Constant) return constant(conjunction);
			if (a.kind == Kind::Constant && b.kind == Kind::Unknown) return {};
			// Only lanes satisfying the left EXEC factor can make a conjunction true, so an
			// unknown left side retries the right one under that factor as its mask.
			Operand refined;
			if (conjunction && MayBeUnknown(a)) {
				refined = Evaluate(inst.Arg(1), Context(inst.Arg(0))).operand;
				if (refined == b || (refined.kind == Kind::Constant && refined.value != 0u)) refined = {};
				if (a.kind == Kind::Unknown && refined.kind == Kind::Constant) return constant(0u);
			}
			if (a.kind == Kind::Unknown && refined.kind == Kind::Unknown &&
			    (b.kind == Kind::Unknown || b.kind == Kind::Constant)) return {};
			node.args = {a, b, refined};
			return self;
		}
		case ValueOpcode::CompositeExtractU64: {
			const auto component = inst.Arg(1).Resolve();
			if (!component.IsImmediate() || component.GetType() != Type::U32 || component.U32() >= 2u) return {};
			[[fallthrough]];
		}
		default:
			// The other runtime-uniform ops are strict; a U32x2 pair is only read through its extracts.
			if (!IsRuntimeUniformOp(inst.GetOpcode()) || inst.GetOpcode() == ValueOpcode::CompositeConstructU32x2)
				return {};
			for (size_t i = 0; i < inst.NumArgs(); ++i) {
				node.args.push_back(arg(inst.Arg(i)));
				if (node.args.back().kind == Kind::Unknown) return {};
			}
			return self;
	}
}

WalkerCompiler::Operand WalkerCompiler::AnalyzeRead(Node& node, const auto& arg, Operand self) {
	const auto& inst = *node.inst;
	const auto* handle = inst.Arg(0).ResolveInstruction();
	if (!IsRawRead(m_plan, inst) || handle == nullptr) return {};
	const bool vector = inst.GetOpcode() == ValueOpcode::LoadBufferU32;
	if (vector) {
		const auto guard = arg(inst.Arg(4));
		if (guard.kind == Kind::Unknown) return {};
		if (guard.kind == Kind::Constant && guard.value == 0u) return {Kind::Constant, 0u};
		node.args.push_back(guard);
	}
	const bool buffer = inst.GetOpcode() != ValueOpcode::LoadAddressU32;
	const auto offset = static_cast<int32_t>(m_plan.memory_info[inst.Flags<MemoryFlags>().index].offset);
	bool failed = buffer && (handle->NumArgs() != 4u || offset < 0);
	for (const auto& word: {handle->Arg(0), handle->Arg(1), inst.Arg(1)}) {
		node.args.push_back(arg(word));
		failed |= node.args.back().kind == Kind::Unknown;
	}
	for (uint32_t word = 2; buffer && !failed && word < 4u; ++word) {
		node.args.push_back(arg(handle->Arg(word)));
		failed |= node.args.back().kind == Kind::Unknown;
	}
	if (!failed) return self;
	// A disabled vector lane still reads zero.
	if (!vector || node.args[0].kind == Kind::Constant) return {};
	node.args.resize(1);
	return self;
}

void WalkerCompiler::Layout() {
	uint32_t offset = OutputOffset(m_plan) + static_cast<uint32_t>(m_outputs.size()) * 8u;
	m_shader_base = offset;
	offset += 8u;
	for (uint32_t index = 0; index < m_nodes.size(); ++index) {
		if (!Thunk(index)) continue;
		auto& node = m_nodes[index];
		node.slot  = offset;
		offset += 8u;
		// EmitRead forms a read's base from the two operands after LoadBufferU32's leading test.
		const auto   op   = node.inst->GetOpcode();
		const size_t skip = op == ValueOpcode::LoadBufferU32 ? 1u : 0u;
		const bool read = op == ValueOpcode::LoadAddressU32 || op == ValueOpcode::ReadConstBuffer ||
		                  op == ValueOpcode::LoadBufferU32;
		if (read && node.result == Operand {Kind::Node, index} && node.args.size() > skip + 2u &&
		    node.args[skip].kind == Kind::UserData && node.args[skip + 1].kind == Kind::UserData) {
			m_bases.try_emplace({node.args[skip].value, node.args[skip + 1].value}, 0u);
		}
	}
	m_reach = offset;
	m_bias  = m_reach + 128u;
	offset += static_cast<uint32_t>(m_plan.control_flow.size());
	m_states = offset;
	for (uint32_t index = 0; index < m_nodes.size(); ++index) {
		if (Thunk(index)) m_nodes[index].state = offset++;
	}
	m_states_end = offset;
	offset       = (offset + 7u) & ~7u;
	for (auto& [pair, slot]: m_bases) {
		slot = offset;
		offset += 8u;
	}
	// Captured addresses come last; EmitRead counts them.
	m_plan.srt_captures = offset;
}

// Falls through when any gating source is active. The list is not empty.
void WalkerCompiler::Gate(std::vector<uint32_t>& gates, const Xbyak::Label& skip) {
	auto& c = m_code;
	std::ranges::sort(gates);
	if (gates.back() == UINT32_MAX) return;
	gates.erase(std::unique(gates.begin(), gates.end()), gates.end());
	Xbyak::Label active;
	for (size_t i = 0; i < gates.size(); ++i) {
		c.cmp(c.byte[At(ActiveOffset(m_plan) + gates[i])], 0);
		if (i + 1u < gates.size()) {
			c.jne(active, Near);
		} else {
			c.je(skip, Near);
		}
	}
	c.L(active);
}

void WalkerCompiler::Zero(uint32_t offset, uint32_t size) {
	auto& c = m_code;
	if (size == 0) return;
	c.mov(c.r11, c.rdi);
	c.lea(c.rdi, c.ptr[At(offset)]);
	c.mov(c.ecx, size);
	c.xor_(c.eax, c.eax);
	c.rep();
	c.stosb();
	c.mov(c.rdi, c.r11);
}

// Jumps to unknown unless the operand has a value at run time.
void WalkerCompiler::Branch(const Operand& operand, const Xbyak::Label& unknown) {
	auto& c = m_code;
	if (operand.kind == Kind::Unknown) {
		c.jmp(unknown, Near);
	} else if (operand.kind == Kind::Node) {
		auto& node = m_nodes[operand.value];
		if (m_body && node.called) {
			auto& stub   = m_stubs.emplace_back();
			stub.operand = operand;
			stub.unknown = &unknown;
			c.cmp(c.byte[At(node.state)], 2);
			c.jne(stub.entry, Near);
			c.L(stub.back);
			return;
		}
		node.called |= m_body;
		c.call(node.label);
		c.cmp(c.byte[At(node.state)], 2);
		c.jne(unknown, Near);
	}
}

void WalkerCompiler::Load(const Xbyak::Reg64& reg, const Operand& operand) {
	auto& c = m_code;
	switch (operand.kind) {
		case Kind::Constant: c.mov(reg, operand.value); break;
		case Kind::UserData:
			m_user_data = std::max(m_user_data, static_cast<uint32_t>(operand.value) + 1u);
			c.mov(reg.cvt32(), c.dword[c.rdi + operand.value * sizeof(uint32_t)]);
			break;
		case Kind::ShaderBase: c.mov(reg, c.qword[At(m_shader_base)]); break;
		case Kind::Node: c.mov(reg, c.qword[At(m_nodes[operand.value].slot)]); break;
		case Kind::Unknown: break;
	}
}

// rax = the 48-bit base (high << 32 | low) with its low two bits clear.
void WalkerCompiler::Base(const Operand& low, const Operand& high) {
	auto& c = m_code;
	Load(c.rax, high);
	c.shl(c.rax, 48);
	c.shr(c.rax, 16);
	Load(c.rcx, low);
	c.and_(c.ecx, ~3u);
	c.or_(c.rax, c.rcx);
}

// Loads the operand into rax, or jumps to unknown when it has no value at run time.
void WalkerCompiler::Fetch(const Operand& operand, const Xbyak::Label& unknown) {
	Branch(operand, unknown);
	Load(m_code.rax, operand);
}

// Sets eax to 1 when the condition holds, else 0.
void WalkerCompiler::Set(void (Xbyak::CodeGenerator::*condition)(const Xbyak::Operand&)) {
	(m_code.*condition)(m_code.al);
	m_code.movzx(m_code.eax, m_code.al);
}

void WalkerCompiler::Store(const Node& node) {
	auto& c = m_code;
	c.mov(c.qword[At(node.slot)], c.rax);
	c.mov(c.byte[At(node.state)], 2);
	c.ret();
}

void WalkerCompiler::EmitNode(uint32_t index) {
	auto&       c     = m_code;
	auto&       node  = m_nodes[index];
	const auto& args  = node.args;
	const auto  state = c.byte[At(node.state)];
	c.L(node.label);
	c.cmp(state, 0);
	c.jne(m_ret, Near);
	c.mov(state, 1);
	if (node.result != Operand {Kind::Node, index}) {
		// A cycle referenced this value before it folded to another operand.
		Fetch(node.result, m_ret);
		Store(node);
		return;
	}
	switch (node.inst->GetOpcode()) {
		case ValueOpcode::Phi: {
			// Only predecessors reached by this walk contribute, and they must agree. The state is 3
			// once one of them has stored the value; callers read it like 1, as unknown.
			const auto& blocks = m_plan.control_phi_predecessors.at(node.inst);
			for (size_t i = 0; i < args.size(); ++i) {
				Xbyak::Label next, first;
				c.cmp(c.byte[At(m_reach + blocks[i])], 0);
				c.je(next, Near);
				Fetch(args[i], m_ret);
				c.cmp(state, 1);
				c.je(first, Near);
				c.cmp(c.rax, c.qword[At(node.slot)]);
				c.jne(m_ret, Near);
				c.jmp(next, Near);
				c.L(first);
				c.mov(c.qword[At(node.slot)], c.rax);
				c.mov(state, 3);
				c.L(next);
			}
			c.cmp(state, 3);
			c.jne(m_ret, Near);
			c.mov(state, 2);
			c.ret();
			return;
		}
		case ValueOpcode::LoadAddressU32:
		case ValueOpcode::ReadConstBuffer:
		case ValueOpcode::LoadBufferU32: EmitRead(node); return;
		case ValueOpcode::SelectU1:
		case ValueOpcode::SelectU32:
		case ValueOpcode::SelectF32: {
			Xbyak::Label other;
			Fetch(args[0], m_ret);
			c.test(c.rax, c.rax);
			c.jz(other, Near);
			Fetch(args[1], m_ret);
			Store(node);
			c.L(other);
			Fetch(args[2], m_ret);
			Store(node);
			return;
		}
		case ValueOpcode::ULessThan32:
		case ValueOpcode::ULessThanEqual32: {
			const bool less = node.inst->GetOpcode() == ValueOpcode::ULessThan32;
			Xbyak::Label bound_zero;
			Fetch(args[0], m_ret);
			c.test(c.eax, c.eax);
			c.jz(bound_zero, Near);
			Branch(args[1], m_ret);
			Load(c.rax, args[0]);
			Load(c.rcx, args[1]);
			// ULT tests other < bound, ULE bound <= other.
			c.cmp(c.ecx, c.eax);
			Set(less ? &Xbyak::CodeGenerator::setb : &Xbyak::CodeGenerator::setae);
			Store(node);
			c.L(bound_zero);
			c.mov(c.eax, uint32_t {!less});
			Store(node);
			return;
		}
		case ValueOpcode::LogicalOr:
		case ValueOpcode::LogicalAnd: {
			const bool conjunction = node.inst->GetOpcode() == ValueOpcode::LogicalAnd;
			Xbyak::Label unknown_left, refine, decided;
			const auto decide = [&] {
				if (conjunction) {
					c.jz(decided, Near);
				} else {
					c.jnz(decided, Near);
				}
			};
			Branch(args[0], unknown_left);
			if (args[0].kind != Kind::Unknown) {
				Load(c.rax, args[0]);
				c.test(c.rax, c.rax);
				decide();
				Fetch(args[1], m_ret);
				c.test(c.rax, c.rax);
				Set(&Xbyak::CodeGenerator::setne);
				Store(node);
			}
			c.L(unknown_left);
			if (MayBeUnknown(args[0])) {
				// Without the left side only a deciding right side, or a conjunction's zero
				// refined right side, is known.
				if (args[1].kind != Kind::Unknown) {
					Fetch(args[1], refine);
					c.test(c.rax, c.rax);
					decide();
				}
				c.L(refine);
				Fetch(args[2], m_ret);
				c.test(c.rax, c.rax);
				c.jnz(m_ret, Near);
			}
			c.L(decided);
			c.mov(c.eax, uint32_t {!conjunction});
			Store(node);
			return;
		}
		default: EmitStrict(node); return;
	}
}

// Raw scalar and uniform DWORD buffer loads; out-of-bounds reads are zero.
void WalkerCompiler::EmitRead(const Node& node) {
	auto&      c    = m_code;
	const auto& inst = *node.inst;
	const auto op = inst.GetOpcode();
	const bool vector = op == ValueOpcode::LoadBufferU32;
	auto args = std::span(node.args);
	Xbyak::Label zero;
	if (vector) {
		Fetch(args[0], m_ret);
		c.test(c.rax, c.rax);
		c.jz(zero, Near);
		args = args.subspan(1);
		if (args.empty()) c.jmp(m_ret, Near);
	}
	if (!args.empty()) {
		for (const auto& arg: args) Branch(arg, m_ret);
		const auto immediate =
		    static_cast<int64_t>(static_cast<int32_t>(m_plan.memory_info[inst.Flags<MemoryFlags>().index].offset)) &
		    ~int64_t {3};
		// A constant offset folds into the displacement; r10 = the address.
		const auto constant = int64_t {static_cast<uint32_t>(args[2].value) & ~3u} + immediate;
		const bool folded   = args[2].kind == Kind::Constant && constant + 4 <= INT32_MAX;
		const auto offset   = folded ? Xbyak::RegExp(static_cast<size_t>(constant))
		                             : c.r9 + static_cast<size_t>(immediate);
		if (args[0].kind == Kind::UserData && args[1].kind == Kind::UserData) {
			c.mov(c.rax, c.qword[At(m_bases.at({args[0].value, args[1].value}))]);
		} else {
			Base(args[0], args[1]);
		}
		if (!folded) {
			Load(c.r9, args[2]);
			c.and_(c.r9d, ~3u);
		}
		c.lea(c.r10, c.ptr[c.rax + offset]);
		if (op == ValueOpcode::LoadAddressU32) {
			c.mov(c.rcx, c.r10);
			c.shr(c.rcx, 48);
			c.jnz(m_ret, Near);
		} else {
			Load(c.r11, args[1]);
			c.shr(c.r11d, 16);
			if (vector) {
				// Only the uniform, unswizzled structured DWORD address is evaluated on the host.
				c.test(c.r11d, 1u << 15u);
				c.jnz(m_ret, Near);
				Load(c.rcx, args[4]);
				c.test(c.ecx, (1u << 23u) | 0xf0000000u);
				c.jnz(m_ret, Near);
				c.test(c.r11d, 0x3fffu);
				c.jz(zero, Near);
				c.test(c.ecx, 0x7fu << 12u);
				c.jz(zero, Near);
			}
			c.and_(c.r11d, 0x3fffu);
			Load(c.rcx, args[3]);
			if (vector) {
				c.test(c.ecx, c.ecx);
				c.jz(zero, Near);
			}
			Xbyak::Label sized;
			c.test(c.r11d, c.r11d);
			c.jz(sized, Near);
			c.imul(c.rcx, c.r11);
			c.L(sized);
			c.lea(c.r11, c.ptr[offset + 4u]);
			c.cmp(c.r11, c.rcx);
			c.ja(zero, Near);
		}
		// A page the GPU wrote (tracker GPU-dirty bit) goes through SrtWalkerSlowLoad, which
		// synchronizes it as the fault handler would, without the exception. The bit is tested
		// with the region table and offset the buffer cache published.
		Xbyak::Label direct, loaded;
		if (g_dirty_regions != nullptr) {
			m_slow_used = true;
			c.mov(c.r11, reinterpret_cast<uint64_t>(&g_walker_check_on));
			c.cmp(c.byte[c.r11], 0);
			c.je(direct, Near);
			c.mov(c.rax, c.r10);
			c.shr(c.rax, 44);
			c.jnz(direct, Near);
			c.mov(c.rax, c.r10);
			c.shr(c.rax, 22);
			c.mov(c.r11, reinterpret_cast<uint64_t>(g_dirty_regions));
			c.mov(c.rax, c.qword[c.r11 + c.rax * 8]);
			c.test(c.rax, c.rax);
			c.jz(direct, Near);
			c.mov(c.rcx, c.r10);
			c.shr(c.rcx, 12);
			c.and_(c.ecx, 1023);
			c.bt(c.qword[c.rax + static_cast<uint32_t>(g_dirty_words_offset)], c.rcx);
			c.jnc(direct, Near);
			c.lea(c.r11, c.ptr[c.rip + direct]); // the load's address names its site
			c.call(m_slow_load);
			c.jmp(loaded, Near);
		}
		c.L(direct);
		// Every guest load is mov eax, [r10] (41 8b 02), which the fault handler completes.
		m_load_sites.emplace_back(static_cast<uint32_t>(c.getSize()), &node);
		c.mov(c.eax, c.dword[c.r10]);
		c.L(loaded);
		++m_captures;
		c.mov(c.qword[c.r8], c.r10);
		c.add(c.r8, 8);
		Store(node);
	}
	// Only buffer reads have a zero path.
	if (op == ValueOpcode::LoadAddressU32) return;
	c.L(zero);
	c.xor_(c.eax, c.eax);
	Store(node);
}

void WalkerCompiler::EmitStrict(const Node& node) {
	auto&       c    = m_code;
	const auto& inst = *node.inst;
	for (const auto& arg: node.args) Branch(arg, m_ret);
	const std::array regs {c.rax, c.rcx, c.r9, c.r11};
	for (size_t i = 0; i < node.args.size() && i < regs.size(); ++i) Load(regs[i], node.args[i]);
	// Field ops require offset + width <= 32. Leaves (1 << width) - 1 in r11, the offset in
	// cl and the former rcx (the offset or the inserted value) in r10.
	const auto field = [&](const Xbyak::Reg32& offset, const Xbyak::Reg32& width) {
		c.lea(c.r10, c.ptr[offset.cvt64() + width.cvt64()]);
		c.cmp(c.r10, 32);
		c.ja(m_ret, Near);
		c.mov(c.r10, c.rcx);
		c.mov(c.ecx, width);
		c.mov(c.r11d, 1);
		c.shl(c.r11, c.cl);
		c.dec(c.r11);
		c.mov(c.ecx, offset.getIdx() == Xbyak::Operand::RCX ? c.r10d : offset);
	};
	switch (inst.GetOpcode()) {
		case ValueOpcode::CompositeConstructU64:
			c.shl(c.rcx, 32);
			c.or_(c.rax, c.rcx);
			break;
		case ValueOpcode::CompositeExtractU64:
			if (inst.Arg(1).Resolve().U32() != 0u) c.shr(c.rax, 32);
			c.mov(c.eax, c.eax);
			break;
		case ValueOpcode::IAdd32: c.add(c.eax, c.ecx); break;
		case ValueOpcode::IAdd64: c.add(c.rax, c.rcx); break;
		case ValueOpcode::ISub32: c.sub(c.eax, c.ecx); break;
		case ValueOpcode::ISub64: c.sub(c.rax, c.rcx); break;
		case ValueOpcode::IMul32: c.imul(c.eax, c.ecx); break;
		case ValueOpcode::UMulHi:
			c.imul(c.rax, c.rcx);
			c.shr(c.rax, 32);
			break;
		case ValueOpcode::UMin32:
			c.cmp(c.eax, c.ecx);
			c.cmova(c.eax, c.ecx);
			break;
		case ValueOpcode::UMax32:
			c.cmp(c.eax, c.ecx);
			c.cmovb(c.eax, c.ecx);
			break;
		case ValueOpcode::SMin32:
			c.cmp(c.eax, c.ecx);
			c.cmovg(c.eax, c.ecx);
			break;
		case ValueOpcode::SMax32:
			c.cmp(c.eax, c.ecx);
			c.cmovl(c.eax, c.ecx);
			break;
		case ValueOpcode::ConvertF32U32:
			c.cvtsi2ss(c.xmm0, c.rax);
			c.movd(c.eax, c.xmm0);
			break;
		case ValueOpcode::ConvertU32F32: {
			// The conversion saturates and maps NaN to zero.
			Xbyak::Label done;
			c.movd(c.xmm0, c.eax);
			c.xorps(c.xmm1, c.xmm1);
			c.xor_(c.eax, c.eax);
			c.ucomiss(c.xmm0, c.xmm1);
			c.jbe(done, Near);
			c.mov(c.ecx, 0x4f800000u);
			c.movd(c.xmm1, c.ecx);
			c.mov(c.eax, UINT32_MAX);
			c.ucomiss(c.xmm0, c.xmm1);
			c.jae(done, Near);
			c.cvttss2si(c.rax, c.xmm0);
			c.L(done);
			break;
		}
		case ValueOpcode::ConvertS32F32: {
			// The conversion saturates and maps NaN to zero. cvttss2si's out-of-range result,
			// INT32_MIN, is already right for negative overflow.
			Xbyak::Label done;
			c.movd(c.xmm0, c.eax);
			c.xor_(c.eax, c.eax);
			c.ucomiss(c.xmm0, c.xmm0);
			c.jp(done, Near);
			c.mov(c.ecx, 0x4f000000u);
			c.movd(c.xmm1, c.ecx);
			c.mov(c.eax, INT32_MAX);
			c.ucomiss(c.xmm0, c.xmm1);
			c.jae(done, Near);
			c.cvttss2si(c.eax, c.xmm0);
			c.L(done);
			break;
		}
		case ValueOpcode::FPMul32:
			c.movd(c.xmm0, c.eax);
			c.movd(c.xmm1, c.ecx);
			c.mulss(c.xmm0, c.xmm1);
			c.movd(c.eax, c.xmm0);
			break;
		case ValueOpcode::FPTrunc32:
			c.movd(c.xmm0, c.eax);
			c.roundss(c.xmm0, c.xmm0, 3);
			c.movd(c.eax, c.xmm0);
			break;
		case ValueOpcode::FPRecipIFlag32:
			// Normal positive powers of two have exact normal reciprocals in every FP mode.
			c.test(c.eax, 0x807fffffu);
			c.jnz(m_ret, Near);
			c.shr(c.eax, 23);
			c.jz(m_ret, Near);
			c.cmp(c.eax, 254);
			c.jae(m_ret, Near);
			c.neg(c.eax);
			c.add(c.eax, 254);
			c.shl(c.eax, 23);
			break;
		case ValueOpcode::FPIsNan32:
			c.and_(c.eax, 0x7fffffffu);
			c.cmp(c.eax, 0x7f800000u);
			Set(&Xbyak::CodeGenerator::seta);
			break;
		case ValueOpcode::FPOrdLessThanEqual32:
		case ValueOpcode::FPOrdGreaterThanEqual32:
			if (inst.Flags<FPCompareFlags>().flush_input_denorms) {
				for (const auto& reg: {c.eax, c.ecx}) {
					Xbyak::Label normal;
					c.mov(c.r11d, reg);
					c.and_(c.r11d, 0x7fffffffu);
					c.cmp(c.r11d, 0x00800000u);
					c.jae(normal, Near);
					c.and_(reg, 0x80000000u);
					c.L(normal);
				}
			}
			c.movd(c.xmm0, c.eax);
			c.movd(c.xmm1, c.ecx);
			// Unordered operands set CF, so AE is false for NaN.
			if (inst.GetOpcode() == ValueOpcode::FPOrdLessThanEqual32) {
				c.ucomiss(c.xmm1, c.xmm0);
			} else {
				c.ucomiss(c.xmm0, c.xmm1);
			}
			Set(&Xbyak::CodeGenerator::setae);
			break;
		case ValueOpcode::BitwiseAnd32: c.and_(c.eax, c.ecx); break;
		case ValueOpcode::BitwiseAnd64: c.and_(c.rax, c.rcx); break;
		case ValueOpcode::BitwiseOr32: c.or_(c.eax, c.ecx); break;
		case ValueOpcode::BitwiseXor32: c.xor_(c.eax, c.ecx); break;
		case ValueOpcode::BitwiseNot32: c.not_(c.eax); break;
		case ValueOpcode::ShiftLeftLogical32: c.shl(c.eax, c.cl); break;
		case ValueOpcode::ShiftLeftLogical64: c.shl(c.rax, c.cl); break;
		case ValueOpcode::ShiftRightLogical32: c.shr(c.eax, c.cl); break;
		case ValueOpcode::ShiftRightLogical64: c.shr(c.rax, c.cl); break;
		case ValueOpcode::ShiftRightArithmetic32: c.sar(c.eax, c.cl); break;
		case ValueOpcode::ShiftRightArithmetic64: c.sar(c.rax, c.cl); break;
		case ValueOpcode::BitFieldUExtract:
			field(c.ecx, c.r9d);
			c.shr(c.rax, c.cl);
			c.and_(c.rax, c.r11);
			break;
		case ValueOpcode::BitFieldSExtract: {
			Xbyak::Label done;
			field(c.ecx, c.r9d);
			c.shr(c.rax, c.cl);
			c.and_(c.rax, c.r11);
			// Width zero tests bit 63, which is clear.
			c.lea(c.ecx, c.ptr[c.r9 - 1]);
			c.bt(c.rax, c.rcx);
			c.jnc(done, Near);
			c.not_(c.r11);
			c.or_(c.rax, c.r11);
			c.mov(c.eax, c.eax);
			c.L(done);
			break;
		}
		case ValueOpcode::BitFieldInsert:
			field(c.r9d, c.r11d);
			c.shl(c.r11, c.cl);
			c.shl(c.r10, c.cl);
			c.and_(c.r10, c.r11);
			c.not_(c.r11);
			c.and_(c.rax, c.r11);
			c.or_(c.rax, c.r10);
			c.mov(c.eax, c.eax);
			break;
		case ValueOpcode::IEqual32:
			c.cmp(c.eax, c.ecx);
			Set(&Xbyak::CodeGenerator::sete);
			break;
		case ValueOpcode::INotEqual32:
			c.cmp(c.eax, c.ecx);
			Set(&Xbyak::CodeGenerator::setne);
			break;
		case ValueOpcode::IEqual64:
			c.cmp(c.rax, c.rcx);
			Set(&Xbyak::CodeGenerator::sete);
			break;
		case ValueOpcode::INotEqual64:
			c.cmp(c.rax, c.rcx);
			Set(&Xbyak::CodeGenerator::setne);
			break;
		case ValueOpcode::UGreaterThan32:
			c.cmp(c.eax, c.ecx);
			Set(&Xbyak::CodeGenerator::seta);
			break;
		case ValueOpcode::SGreaterThanEqual32:
			c.cmp(c.eax, c.ecx);
			Set(&Xbyak::CodeGenerator::setge);
			break;
		case ValueOpcode::LogicalXor:
			c.test(c.rax, c.rax);
			c.setne(c.al);
			c.test(c.rcx, c.rcx);
			c.setne(c.cl);
			c.xor_(c.al, c.cl);
			c.movzx(c.eax, c.al);
			break;
		case ValueOpcode::LogicalNot:
			c.test(c.rax, c.rax);
			Set(&Xbyak::CodeGenerator::sete);
			break;
		default: EXIT("unexpected SRT walker opcode\n");
	}
	Store(node);
}

void WalkerCompiler::Compile(std::span<const Value> values) {
	auto&       c         = m_code;
	const auto& sources   = m_plan.descriptor_sources;
	const auto& blocks    = m_plan.control_flow;
	const bool  resources = values.empty();
	std::vector<std::vector<uint32_t>> gates(sources.size());
	if (resources) Consume(gates);
	for (const auto value: values) AddOutput(value, UINT32_MAX);
	// Analyze every root first, so thunk bodies only reuse finished operands.
	std::vector<Operand>              conditions, reads, outputs;
	std::vector<std::vector<Operand>> descriptors(sources.size());
	if (resources) {
		for (const auto& block: blocks) conditions.push_back(Evaluate(block.condition, 0).operand);
		for (const auto& read: m_plan.srt_reads) reads.push_back(Evaluate(read.value, 0).operand);
		for (uint32_t source = 0; source < sources.size(); ++source) {
			if (gates[source].empty()) continue;
			for (uint32_t word = 0; word < sources[source].dword_count; ++word)
				descriptors[source].push_back(Evaluate(sources[source].dwords[word], 0).operand);
		}
	}
	for (const auto value: m_outputs) outputs.push_back(Evaluate(value, 0).operand);
	Layout();

	Xbyak::Label pass, fail, reset;
	// Unknown targets of walk body references; stubs jump to them after the body.
	std::deque<Xbyak::Label> exits;
	c.add(c.rdx, m_bias);
	c.mov(c.qword[At(m_shader_base)], c.rcx);
	for (const auto& [pair, slot]: m_bases) {
		Base({Kind::UserData, pair.first}, {Kind::UserData, pair.second});
		c.mov(c.qword[At(slot)], c.rax);
	}
	Zero(m_reach, m_states_end - m_reach);
	c.lea(c.r8, c.ptr[At(m_plan.srt_captures)]);
	if (!resources) {
		for (uint32_t block = 0; block < blocks.size(); ++block)
			c.mov(c.byte[At(m_reach + block)], 1);
	} else if (!blocks.empty()) {
		// Reachability grows monotonically. A newly reached predecessor of an evaluated
		// control Phi restarts the walk with fresh values; a retreating edge resumes at its target.
		std::vector<std::vector<uint32_t>> rechecks(blocks.size());
		for (uint32_t index = 0; index < m_nodes.size(); ++index) {
			const auto& node = m_nodes[index];
			if (node.inst->GetOpcode() != ValueOpcode::Phi || node.result != Operand {Kind::Node, index}) continue;
			for (const auto block: m_plan.control_phi_predecessors.at(node.inst)) rechecks[block].push_back(node.state);
		}
		std::vector<Xbyak::Label> starts(blocks.size());
		c.mov(c.byte[At(m_reach)], 1);
		c.L(pass);
		for (uint32_t block = 0; block < blocks.size(); ++block) {
			Xbyak::Label next;
			const auto mark = [&](uint32_t target) {
				const auto reach = c.byte[At(m_reach + target)];
				// Reaching a later block without control Phis to recheck only sets its byte.
				if (target > block && rechecks[target].empty()) {
					c.mov(reach, 1);
					return;
				}
				Xbyak::Label reached;
				c.cmp(reach, 0);
				c.jne(reached, Near);
				c.mov(reach, 1);
				for (const auto state: rechecks[target]) {
					c.cmp(c.byte[At(state)], 0);
					c.jne(reset, Near);
				}
				if (target <= block) c.jmp(starts[target], Near);
				c.L(reached);
			};
			const auto& successors = blocks[block].successors;
			const auto  condition  = conditions[block];
			c.L(starts[block]);
			c.cmp(c.byte[At(m_reach + block)], 0);
			c.je(next, Near);
			if (condition.kind == Kind::Constant) {
				mark(successors[condition.value != 0u ? 0 : 1]);
			} else {
				if (condition.kind != Kind::Unknown) {
					auto&        both = exits.emplace_back();
					Xbyak::Label other;
					Fetch(condition, both);
					c.test(c.rax, c.rax);
					c.jz(other, Near);
					mark(successors[0]);
					c.jmp(next, Near);
					c.L(other);
					mark(successors[1]);
					c.jmp(next, Near);
					c.L(both);
				}
				for (const auto successor: successors) mark(successor);
			}
			c.L(next);
		}
	}
	if (resources) {
		const auto flat = [&](uint32_t slot) {
			const auto offset = slot < reads.size() ? m_plan.srt_reads[slot].flat_offset : UINT32_MAX;
			if (offset >= reads.size()) {
				c.jmp(fail, Near);
				return;
			}
			Fetch(reads[slot], fail);
			c.mov(c.dword[c.rsi + offset * sizeof(uint32_t)], c.eax);
		};
		if (blocks.empty()) {
			for (uint32_t slot = 0; slot < reads.size(); ++slot) flat(slot);
		}
		for (uint32_t block = 0; block < blocks.size(); ++block) {
			if (blocks[block].srt_reads.empty()) continue;
			Xbyak::Label skip;
			c.cmp(c.byte[At(m_reach + block)], 0);
			c.je(skip, Near);
			for (const auto slot: blocks[block].srt_reads) flat(slot);
			c.L(skip);
		}
		// A source or image no block lists is always active.
		for (uint32_t index = 0; index < sources.size() + m_plan.info.images.size(); ++index) {
			const bool     image = index >= sources.size();
			const uint32_t id    = image ? index - static_cast<uint32_t>(sources.size()) : index;
			bool listed = false;
			for (uint32_t block = 0; block < blocks.size(); ++block) {
				const auto& list = image ? blocks[block].images : blocks[block].sources;
				if (std::ranges::find(list, id) == list.end()) continue;
				if (listed) {
					c.or_(c.al, c.byte[At(m_reach + block)]);
				} else {
					c.mov(c.al, c.byte[At(m_reach + block)]);
				}
				listed = true;
			}
			const auto active = c.byte[At(ActiveOffset(m_plan) + index)];
			if (listed) {
				c.mov(active, c.al);
			} else {
				c.mov(active, 1);
			}
		}
		for (uint32_t source = 0; source < sources.size(); ++source) {
			if (gates[source].empty()) continue;
			auto&      skip  = exits.emplace_back();
			const auto known = c.dword[At(source * DescriptorStride + 8u * sizeof(uint32_t))];
			c.mov(known, 0);
			Gate(gates[source], skip);
			for (uint32_t word = 0; word < descriptors[source].size(); ++word) {
				Fetch(descriptors[source][word], skip);
				c.mov(c.dword[At(source * DescriptorStride + word * sizeof(uint32_t))], c.eax);
			}
			c.mov(known, 1);
			c.L(skip);
		}
	}
	for (uint32_t index = 0; index < outputs.size(); ++index) {
		auto&      skip   = exits.emplace_back();
		const auto output = c.qword[At(OutputOffset(m_plan) + index * 8u)];
		c.mov(output, -1);
		Gate(m_output_gates[index], skip);
		Fetch(outputs[index], skip);
		c.mov(c.eax, c.eax);
		c.mov(output, c.rax);
		c.L(skip);
	}
	c.mov(c.rax, c.r8);
	c.L(m_ret);
	c.ret();
	c.L(fail);
	c.xor_(c.eax, c.eax);
	c.ret();
	if (resources && !blocks.empty()) {
		c.L(reset);
		Zero(m_states, m_states_end - m_states);
		c.lea(c.r8, c.ptr[At(m_plan.srt_captures)]);
		c.jmp(pass, Near);
	}
	m_body = false;
	for (uint32_t index = 0; index < m_nodes.size(); ++index) {
		if (Thunk(index)) EmitNode(index);
	}
	if (m_slow_used) {
		// r10 = guest address, r11 = the load's code address; returns the DWORD in eax. Saves the
		// registers the walker uses (rsi and rdi are callee-saved on Win64 anyway) and aligns the
		// stack for the Win64 call.
		c.L(m_slow_load);
		for (const auto& reg: {c.rcx, c.rdx, c.rsi, c.rdi, c.r8, c.r9, c.r10, c.r11}) c.push(reg);
		c.push(c.rbp);
		c.mov(c.rbp, c.rsp);
		c.and_(c.rsp, -16);
		c.sub(c.rsp, 32);
		c.mov(c.rcx, c.r10);
		c.mov(c.rdx, c.r11);
		c.mov(c.rax, reinterpret_cast<uint64_t>(&SrtWalkerSlowLoad));
		c.call(c.rax);
		c.mov(c.eax, c.eax);
		c.mov(c.rsp, c.rbp);
		c.pop(c.rbp);
		for (const auto& reg: {c.r11, c.r10, c.r9, c.r8, c.rdi, c.rsi, c.rdx, c.rcx}) c.pop(reg);
		c.ret();
	}
	for (auto& stub: m_stubs) {
		c.L(stub.entry);
		Branch(stub.operand, *stub.unknown);
		c.jmp(stub.back, Near);
	}
	m_plan.srt_scratch.assign(m_plan.srt_captures / 8u + m_captures, 0u);
	m_plan.srt_user_data = m_user_data;
	c.readyRE();
	EXIT_IF(Xbyak::GetError() != 0);
	ClassifyLoads(conditions, reads, descriptors, outputs);
}

void WalkerCompiler::ClassifyLoads(const std::vector<Operand>& conditions, const std::vector<Operand>& reads,
                                   const std::vector<std::vector<Operand>>& descriptors,
                                   const std::vector<Operand>& outputs) {
	std::vector<uint8_t> use(m_nodes.size(), 0u), seen(m_nodes.size(), 0u);
	const auto is_read = [](const Inst& inst) {
		const auto op = inst.GetOpcode();
		return op == ValueOpcode::LoadAddressU32 || op == ValueOpcode::ReadConstBuffer ||
		       op == ValueOpcode::LoadBufferU32;
	};
	// A load's own result takes the root's use; whatever forms its address or buffer handle is a pointer.
	const auto visit = [&](auto& self, const Operand& operand, uint8_t kind) -> void {
		if (operand.kind != Kind::Node || operand.value >= m_nodes.size()) return;
		const auto index = static_cast<size_t>(operand.value);
		if ((seen[index] & kind) != 0u) return;
		seen[index] |= kind;
		const auto& node = m_nodes[index];
		if (node.inst != nullptr && is_read(*node.inst)) {
			use[index] |= kind;
			for (const auto& arg: node.args) self(self, arg, UsePointer);
			return;
		}
		for (const auto& arg: node.args) self(self, arg, kind);
	};
	std::vector<std::vector<uint32_t>> identity(m_nodes.size());
	for (size_t slot = 0; slot < reads.size(); ++slot) {
		const auto& operand = reads[slot];
		const bool  direct  = operand.kind == Kind::Node && operand.value < m_nodes.size() &&
		                     m_nodes[operand.value].inst != nullptr && is_read(*m_nodes[operand.value].inst);
		if (direct) {
			const auto index = static_cast<size_t>(operand.value);
			use[index] |= UseFlat;
			identity[index].push_back(m_plan.srt_reads[slot].flat_offset);
			if ((seen[index] & UseFlat) == 0u) {
				seen[index] |= UseFlat;
				for (const auto& arg: m_nodes[index].args) visit(visit, arg, UsePointer);
			}
		} else {
			visit(visit, operand, UseFlatDerived);
		}
	}
	for (const auto& operand: conditions) visit(visit, operand, UseCondition);
	for (const auto& operand: outputs) visit(visit, operand, UseHostValue);
	for (size_t source = 0; source < descriptors.size(); ++source) {
		const auto kind = m_plan.descriptor_sources[source].dword_count > 4u ? UseDescriptor8 : UseDescriptor4;
		for (const auto& operand: descriptors[source]) visit(visit, operand, kind);
	}
	// Per load: the buffer descriptors (4 dwords) its value goes into, for run-time buffer requests.
	std::vector<std::vector<uint32_t>> node_sources(m_nodes.size());
	{
		std::vector<uint32_t> stamp(m_nodes.size(), UINT32_MAX);
		const auto reach = [&](auto& self, const Operand& operand, uint32_t source) -> void {
			if (operand.kind != Kind::Node || operand.value >= m_nodes.size()) return;
			const auto index = static_cast<size_t>(operand.value);
			if (stamp[index] == source) return;
			stamp[index]     = source;
			const auto& node = m_nodes[index];
			if (node.inst != nullptr && is_read(*node.inst)) {
				node_sources[index].push_back(source);
				return;
			}
			for (const auto& arg: node.args) self(self, arg, source);
		};
		for (size_t source = 0; source < descriptors.size(); ++source) {
			if (m_plan.descriptor_sources[source].dword_count > 4u) continue;
			for (const auto& operand: descriptors[source]) reach(reach, operand, static_cast<uint32_t>(source));
		}
	}
	std::unordered_map<const Node*, size_t> indices;
	for (size_t index = 0; index < m_nodes.size(); ++index) indices.emplace(&m_nodes[index], index);
	std::vector<LoadSite> sites;
	for (const auto& [offset, node]: m_load_sites) {
		const auto found = indices.find(node);
		auto&      site  = sites.emplace_back();
		site.offset      = offset;
		if (found == indices.end()) continue;
		site.uses    = use[found->second];
		site.sources = node_sources[found->second];
		// (Also for a load whose value forms a descriptor besides: a load that does not wait - WindowSiteFlat - leaves
		// its flat slots to the GPU like one that only fills flat slots. Without them the shader formed its V# from
		// the walker's older value: every no-wait run up to 2026-12-24 hung the GPU on exactly that.)
		if ((site.uses & UseFlat) != 0u) site.flat = identity[found->second];
	}
	std::sort(sites.begin(), sites.end());
	std::scoped_lock lock(g_load_sites_mutex);
	g_load_sites[&m_code] = std::move(sites);
}

} // namespace

void CompileSrtWalker(ResourcePlan& plan, std::span<const Value> values) {
	plan.srt_code = std::make_unique<Xbyak::CodeGenerator>(4096, Xbyak::AutoGrow);
	WalkerCompiler(plan, *plan.srt_code).Compile(values);
}

namespace {
thread_local std::vector<uint64_t>* t_diag_walk_loads = nullptr;
} // namespace

void SrtWalkerDiagLoads(std::vector<uint64_t>* loads) {
	t_diag_walk_loads = loads;
}

bool WalkSrt(const ResourcePlan& plan, const SrtRuntime& runtime, std::vector<uint32_t>& flat,
             std::vector<std::pair<uint64_t, uint64_t>>* reads, uint64_t* own_scratch) {
	if (plan.srt_code == nullptr || runtime.user_data.size() < plan.srt_user_data) return false;
	// The walker addresses its scratch through an argument: a caller's own scratch (of the plan's
	// size) lets several threads walk one plan at once.
	auto* const scratch = own_scratch != nullptr ? own_scratch : plan.srt_scratch.data();
	flat.assign(plan.srt_reads.size(), 0u);
	using Walker = const uint64_t* KYTY_SYSV_ABI (*)(const uint32_t*, uint32_t*, uint64_t*, uint64_t);
	t_running_walker = plan.srt_code.get();
	t_walk_plan      = &plan;
	const auto diag_start = __rdtsc();
	const auto* end = plan.srt_code->getCode<Walker>()(runtime.user_data.data(), flat.data(),
	                                                     scratch, runtime.shader_base);
	t_running_walker = nullptr;
	if (Common::DiagTimingOn()) {
		// [diag] Walker cost by plan: walks, TSC ticks, code bytes, flat reads, captured loads.
		struct Entry {
			uint64_t walks = 0, ticks = 0, loads = 0;
			size_t   code = 0, flat = 0;
		};
		static thread_local std::unordered_map<const ResourcePlan*, Entry> by_plan;
		static thread_local uint64_t last = __rdtsc();
		static thread_local uint64_t total_walks = 0, total_ticks = 0;
		static thread_local uint64_t big_walks = 0, big_ticks = 0, big_loads = 0; // plans over 50 KB of code
		const auto now = __rdtsc();
		auto& e = by_plan[&plan];
		e.walks++;
		e.ticks += now - diag_start;
		e.code  = plan.srt_code->getSize();
		e.flat  = plan.srt_reads.size();
		if (end != nullptr) e.loads += static_cast<uint64_t>(end - (scratch + plan.srt_captures / 8u));
		total_walks++;
		total_ticks += now - diag_start;
		if (plan.srt_code->getSize() > 50'000u) {
			big_walks++;
			big_ticks += now - diag_start;
			if (end != nullptr) big_loads += static_cast<uint64_t>(end - (scratch + plan.srt_captures / 8u));
		}
		constexpr uint64_t TicksPerSecond = 4'700'000'000ull; // 9800X3D TSC ~4.7 GHz (approximate)
		if (now - last > 2u * TicksPerSecond) {
			std::vector<std::pair<uint64_t, const ResourcePlan*>> top;
			for (const auto& [key, entry]: by_plan) top.emplace_back(entry.ticks, key);
			std::sort(top.begin(), top.end(), std::greater<>());
			std::string text;
			for (size_t i = 0; i < top.size() && i < 6u; ++i) {
				const auto& t = by_plan[top[i].second];
				text += fmt::format(" [{:.1f}ms {}x code {}B flat {} loads/walk {}]",
				                    static_cast<double>(t.ticks) / (TicksPerSecond / 1000u), t.walks, t.code, t.flat,
				                    t.loads / std::max<uint64_t>(t.walks, 1u));
			}
			std::fprintf(stderr, "[diag] srt walks 2s: %llu walks %.1f ms on this thread (%zu plans); top:%s\n",
			             static_cast<unsigned long long>(total_walks),
			             static_cast<double>(total_ticks) / (TicksPerSecond / 1000u), by_plan.size(), text.c_str());
			std::fprintf(stderr, "[diag]   big walker plans: %llu walks %.1f ms, %.0f loads/walk\n", (unsigned long long)big_walks,
			             static_cast<double>(big_ticks) / (TicksPerSecond / 1000u),
			             big_walks ? static_cast<double>(big_loads) / static_cast<double>(big_walks) : 0.0);
			big_walks = big_ticks = big_loads = 0;
			by_plan.clear();
			total_walks = total_ticks = 0;
			last = now;
		}
	}
	if (end == nullptr) return false;
	if (t_diag_walk_loads != nullptr) {
		t_diag_walk_loads->insert(t_diag_walk_loads->end(), static_cast<const uint64_t*>(scratch + plan.srt_captures / 8u), end);
	}
	if (reads != nullptr) {
		// Resizing first lets the copy vectorize; emplace_back reloads the vector's end per read.
		const std::span captured {scratch + plan.srt_captures / 8u, end};
		const auto      first = reads->size();
		reads->resize(first + captured.size());
		std::ranges::transform(captured, reads->data() + first, [](uint64_t address) {
			return std::pair {address, uint64_t {sizeof(uint32_t)}};
		});
	}
	return true;
}

bool WalkedValue(const ResourcePlan& plan, Value value, uint32_t& result) {
	value = value.Resolve();
	uint64_t bits = 0;
	if (value.IsImmediate()) {
		if (!ImmediateBits(value, bits)) return false;
		result = static_cast<uint32_t>(bits);
		return true;
	}
	const auto* inst = value.TryInstruction();
	if (inst == nullptr) return false;
	EXIT_IF(inst->WalkOutput() == UINT32_MAX);
	std::memcpy(&bits, Scratch(plan) + OutputOffset(plan) + inst->WalkOutput() * 8u, sizeof(bits));
	result = static_cast<uint32_t>(bits);
	return bits <= UINT32_MAX;
}

bool WalkedDescriptor(const ResourcePlan& plan, uint32_t source, DescriptorValue& result) {
	if (source >= plan.descriptor_sources.size()) return false;
	std::array<uint32_t, 9> words {};
	std::memcpy(words.data(), Scratch(plan) + source * DescriptorStride, DescriptorStride);
	if (words[8] == 0u) return false;
	result = {};
	result.dword_count = plan.descriptor_sources[source].dword_count;
	std::copy_n(words.begin(), result.dword_count, result.dwords.begin());
	return true;
}

bool WalkedActive(const ResourcePlan& plan, uint32_t source) {
	return Scratch(plan)[ActiveOffset(plan) + source] != 0u;
}

bool WalkedImageActive(const ResourcePlan& plan, uint32_t image) {
	return Scratch(plan)[ActiveOffset(plan) + plan.descriptor_sources.size() + image] != 0u;
}

void SrtWalkerScratchOverride(const uint64_t* scratch) {
	t_scratch_override = scratch;
}

bool ValidateRuntimeValue(const ResourcePlan& program, Value value, RuntimeValueType type) {
	return RuntimeValidator(program, type).Run(value);
}

bool ValidateWaveUniformValue(const ResourcePlan& program, Value value) {
	return RuntimeValidator(program, RuntimeValueType::Any, true).Run(value);
}

void SrtWalkerSetDirtyTable(const void* regions, size_t words_offset) {
	g_dirty_regions      = regions;
	g_dirty_words_offset = words_offset;
}

namespace {
thread_local bool t_walk_worker = false;
thread_local bool t_walk_bail   = false;
// Queue yield (see SrtWalker.h).
thread_local bool     t_yield_armed   = false;
thread_local bool     t_yield_allowed = false;
thread_local bool     t_yielded       = false;
thread_local uint64_t t_yield_tick    = 0;
} // namespace

void SrtWalkerArmYield(bool armed) {
	t_yield_armed = armed;
}
bool SrtWalkerYieldArmed() {
	return t_yield_armed;
}
void SrtWalkerAllowYield(bool allowed) {
	t_yield_allowed = allowed && t_yield_armed;
}
bool SrtWalkerYielded() {
	return t_yielded;
}
bool SrtWalkerTakeYield(uint64_t& tick) {
	if (!t_yielded) return false;
	t_yielded = false;
	tick      = t_yield_tick;
	return true;
}

bool SrtWalkerGpuDirty(uint64_t address) {
	// As the walker's own test before a load (WalkerCompiler): region table by 4 MiB, a bit per 4 KiB page.
	if (g_dirty_regions == nullptr || (address >> 44u) != 0u) return false;
	const auto* region = static_cast<const uint8_t* const*>(g_dirty_regions)[address >> 22u];
	if (region == nullptr) return false;
	const auto* words = reinterpret_cast<const uint64_t*>(region + g_dirty_words_offset);
	const auto  page  = (address >> 12u) & 1023u;
	return ((words[page >> 6u] >> (page & 63u)) & 1u) != 0u;
}

void SrtWalkerSetWorker(bool on) {
	t_walk_worker = on;
	t_walk_bail   = false;
}
bool SrtWalkerIsWorker() {
	return t_walk_worker;
}
void SrtWalkerBail() {
	t_walk_bail = true;
}
bool SrtWalkerBailed() {
	return t_walk_bail;
}

namespace {
uint32_t SlowLoadSynchronized(uint64_t address, uint64_t rip);
} // namespace

// [diag] The slow loads of the running walk (address, value, 1 = did not wait: by-address window), for the dump
// the renderer asks for when a V# of the walk turns out to be garbage.
struct DiagWalkLoad {
	uint64_t address = 0;
	uint32_t value = 0, nowait = 0;
};
static std::vector<DiagWalkLoad> g_diag_walk_loads;
static bool                      g_diag_load_nowait = false;
static uint32_t SrtWalkerSlowLoadImpl(uint64_t address, uint64_t rip);

uint32_t SrtWalkerSlowLoad(uint64_t address, uint64_t rip) {
	g_diag_load_nowait = false;
	const auto value = SrtWalkerSlowLoadImpl(address, rip);
	if (!t_walk_worker && g_diag_walk_loads.size() < 512u) g_diag_walk_loads.push_back({address, value, g_diag_load_nowait ? 1u : 0u});
	return value;
}

uint64_t SrtWalkerDiagFirstLoad() {
	return g_diag_walk_loads.empty() ? 0u : g_diag_walk_loads.front().address;
}

void SrtWalkerDiagDumpWalk(const char* why) {
	static uint32_t dumps = 0;
	if (dumps++ >= 6u) return;
	std::string text;
	for (const auto& load: g_diag_walk_loads)
		text += fmt::format(" [0x{:x} = 0x{:x}{}]", load.address, load.value, load.nowait != 0u ? " NOWAIT" : "");
	std::fprintf(stderr, "[diag] walk dump (%s): %zu slow loads:%s\n", why, g_diag_walk_loads.size(), text.c_str());
	std::fflush(stderr);
}

static uint32_t SrtWalkerSlowLoadImpl(uint64_t address, uint64_t rip) {
	if (t_walk_worker) {
		t_walk_bail = true; // the GPU thread walks this one again
		return 0;
	}
	if (t_yielded) return 0; // the walk is abandoned: its dispatch runs again later
	static int64_t checked    = 0;
	static bool    clean_path = true;
	static bool    known_path = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked           = now;
		g_walker_check_on = std::filesystem::exists("C:/Dev/kyty_walkercheck_off") ? 0u : 1u; // [diag] A/B
		clean_path        = !std::filesystem::exists("C:/Dev/kyty_slowloadclean_off");         // [diag] A/B
		known_path        = !std::filesystem::exists("C:/Dev/kyty_knownfills_off");            // [diag] A/B
	}
	auto&      diag    = g_diag_walker_check;
	const bool timing  = Common::DiagTimingOn();
	const auto started = timing ? __rdtsc() : 0u;
	diag.slow++;
	if (timing) diag.by_kind[std::min(DiagMaterializeKind(), 4u)]++;
	ServeFastRequests(); // guest read faults that only need unprotecting
	const auto served = timing ? __rdtsc() : 0u;
	if (timing) diag.serve_ticks += served - started;
	// The tracker marks whole pages, and nearly every load that gets here reads bytes the GPU did
	// not write (a neighbour on the page was): nothing to copy on the GPU, nothing pending and
	// nothing to synchronize, so the load is the plain backing read the long way ends with.
	if (clean_path) {
		uint32_t value = 0;
		if (Libs::LibKernel::Memory::TryReadCleanBufferBacking(address, &value, sizeof(value))) {
			diag.clean++;
			if (timing) diag.clean_ticks += __rdtsc() - served;
			return value;
		}
	}
	// Bytes whose newest GPU-timeline write is a small fill with an immediate: the game patches
	// descriptor fields that way (DMA_DATA), and the value is the one in the packet. Waiting for the
	// GPU to run that fill cost Wolverine a 3-4 ms flush once per frame.
	uint32_t   known_value = 0;
	const bool known       = Libs::Graphics::KnownGpuDword(address, known_value);
	if (known && known_path) {
		diag.known++;
		if (timing) diag.clean_ticks += __rdtsc() - served;
		return known_value;
	}
	t_sync_pending   = false;
	const auto value = SlowLoadSynchronized(address, rip);
	if (known) {
		diag.known_checked++;
		if (value != known_value) {
			diag.known_differ++;
			static std::atomic<uint32_t> printed {0};
			if (printed.fetch_add(1) < 20u)
				std::fprintf(stderr, "[diag] known fill value DIFFERS at 0x%llx: known 0x%08x, synchronized 0x%08x\n",
				             static_cast<unsigned long long>(address), known_value, value);
		}
	}
	if (timing) {
		const auto ticks = __rdtsc() - served;
		diag.sync_ticks += ticks;
		if (t_walk_plan != nullptr && DiagReaderWanted(t_walk_plan->shader_hash)) {
static int64_t  window = 0;
			static uint32_t in_window = 0;
			if (const auto now = Common::CoarseNowNs(); now - window > 2'000'000'000ll) {
				window    = now;
				in_window = 0;
			}
			if (in_window++ < 12)
				std::fprintf(stderr, "[diag] reader 0x%016llx load: address 0x%llx uses %u value 0x%08x%s unsynchronized 0x%08x, "
				             "%.0f us\n", static_cast<unsigned long long>(t_walk_plan->shader_hash),
				             static_cast<unsigned long long>(address), t_last_site_uses, value,
				             t_sync_pending ? " (pending)" : "", t_sync_stale, static_cast<double>(ticks) / 4000.0);
		}
		// [diag] Synchronized loads by reading shader, materialize kind and use of the loaded value.
		auto& entry = g_diag_wait_readers[{t_walk_plan != nullptr ? t_walk_plan->shader_hash : 0u,
		                                   (std::min(DiagMaterializeKind(), 4u) << 8u) | t_last_site_uses}];
		entry.loads++;
		if (t_sync_pending) {
			entry.pending++;
			entry.copied[static_cast<size_t>(Libs::Graphics::DiagGpuCopyCovers(address)) % 5u]++;
			if (t_sync_stale != value) {
				entry.differ++;
				entry.stale = t_sync_stale;
				entry.value = value;
			}
		}
		if (ticks > 80'000u) { // ~20 us
			diag.waits++;
			diag.wait_ticks += ticks;
			entry.count++;
			entry.ticks += ticks;
			entry.address = address;
			entry.queue   = Libs::Graphics::DiagCurrentGuestQueue();
		}
	}
	return value;
}

namespace {
// Run-time buffer requests (ResourceTracking.h). A compute program (plain, or linked but no split pass) whose walk keeps waiting for the GPU at
// one load that forms a buffer's V#: after RuntimeBufferWaits such waits its read-only buffers with that V# are
// asked to be read by address. GPU thread only. On: the file C:/Dev/kyty_rtbuf_on (requests made stay).
std::atomic<bool> g_runtime_buffers_enabled {false};

void NoteDescriptorWait(uint64_t rip) {
	constexpr uint32_t RuntimeBufferWaits = 32;
	if (!g_runtime_buffers_enabled.load(std::memory_order_relaxed)) return;
	if ((t_last_site_uses & UseDescriptor4) == 0u || t_walk_plan == nullptr || t_running_walker == nullptr ||
	    t_walk_plan->stage != ShaderType::Compute || (DiagMaterializeKind() != 4u && DiagMaterializeKind() != 2u)) return;
	// OPT-IN for now (file C:/Dev/kyty_rtbuf_on): alone it gains nothing in Wolverine - the wait moves to the next
	// shader of the chain, whose buffer with such a V# is a written one (see the notes of 2026-12-23).
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_rtbuf_on");
	}
	if (!on) return;
	const auto offset = static_cast<uint32_t>(rip - reinterpret_cast<uint64_t>(t_running_walker->getCode()));
	const auto key    = t_walk_plan->shader_hash * 0x9E3779B97F4A7C15ull + offset;
	static std::unordered_map<uint64_t, uint32_t> waits;
	auto& count = waits[key];
	if (count == UINT32_MAX || ++count < RuntimeBufferWaits) return;
	count = UINT32_MAX; // asked
	std::vector<uint32_t> sources;
	{
		std::scoped_lock lock(g_load_sites_mutex);
		const auto found = g_load_sites.find(t_running_walker);
		if (found == g_load_sites.end()) return;
		LoadSite probe;
		probe.offset    = offset;
		const auto site = std::lower_bound(found->second.begin(), found->second.end(), probe);
		if (site == found->second.end() || site->offset != offset) return;
		sources = site->sources;
	}
	const auto& plan = *t_walk_plan;
	for (const auto source: sources) {
		if (source >= plan.descriptor_sources.size() || plan.descriptor_sources[source].indirect_descriptor.has_value()) continue;
		for (const auto& buffer: plan.info.buffers) {
			if (buffer.source != source) continue;
			// Written ones (they become by-address windows, see ResourceTracking.cpp) with the file
			// C:/Dev/kyty_rtbufw_on in addition.
			static const bool written_too = std::filesystem::exists("C:/Dev/kyty_rtbufw_on");
			// (Atomics too: ResourceTracking decides whether every access of the buffer is one the by-address path
			// supports.)
			const bool simple = buffer.indirect_root == BufferResource::NoIndirectBuffer &&
			                    buffer.indirect_resources.empty() && !buffer.by_address;
			const bool plain  = simple && (buffer.read || buffer.written) && (!buffer.written || written_too);
			const bool asked  = plain && RequestRuntimeBuffer(plan.shader_hash, buffer.first_use_pc);
			std::fprintf(stderr, "[rtbuf] shader 0x%016llx waited %u times for the GPU at one load that forms the V# of the "
			             "buffer first used at pc %u (%s%s): %s\n",
			             static_cast<unsigned long long>(plan.shader_hash), RuntimeBufferWaits, buffer.first_use_pc,
			             buffer.read ? "R" : "", buffer.written ? "W" : "",
			             asked ? "asked to be accessed by address" : plain ? "asked before" : "atomic, indirect or written: stays");
			if (!plain)
				std::fprintf(stderr, "[rtbuf]   pc %u: atomic %d, indirect root %d, %zu indirect resources, by address already %d, "
				             "scalar %d, formatted %d\n", buffer.first_use_pc, buffer.atomic ? 1 : 0,
				             buffer.indirect_root != BufferResource::NoIndirectBuffer ? 1 : 0, buffer.indirect_resources.size(),
				             buffer.by_address ? 1 : 0, buffer.scalar ? 1 : 0, buffer.formatted ? 1 : 0);
		}
	}
	std::fflush(stderr);
}

// By-address windows without waiting (stage 2; on: the file C:/Dev/kyty_window_nowait_on). A load whose value
// only goes to the flat table and into the V# of buffers the shader accesses by address (BufferResource::
// by_address) need not wait for the GPU: the shader gets the real value (its flat slots are filled on the GPU,
// as for a load that only goes to the flat table), and the host takes the newest value it knows for the range
// it binds and marks: every such load also has its DWORD read back without waiting (BufferCache::CopyGpuDwords,
// index UINT32_MAX), so that value is what the GPU had about a frame ago. Where the value has changed since,
// the host binds a slightly older range for that one dispatch; the GPU reads and writes the right memory all
// the same and records the pages it wrote in the write-tracking bitmap (RecordAddressWrite). An address that
// never was synchronized waits once; so does one whose value is older than WindowMaxAgeNs.
struct WindowValue {
	uint32_t value   = 0;
	int64_t  seen_ns = 0;
};
constexpr int64_t                         WindowMaxAgeNs = 400'000'000ll;
std::unordered_map<uint64_t, WindowValue> g_window_verified; // GPU thread
std::atomic<uint64_t> g_diag_window_nowait {0}, g_diag_window_waited {0}, g_diag_window_old {0}, g_diag_window_refreshed {0},
    g_diag_window_changed {0};

// [diag] The address of the walk's last load that forms the V# of a by-address buffer (0: none in this walk):
// how far from it does the buffer lie (descriptors.cpp, KYTY_DIAG_WINDOW)?
uint64_t g_diag_window_load = 0;

// BOUND AND DROP: per (shader, descriptor source) where the buffer lay from the address of the walk's last load
// that feeds the source (the object's header: known on the CPU), over the synchronized walks. Once learned, such
// a load does not wait: the host binds [anchor + lo, anchor + hi) with a wide margin and the shader drops and
// flags every store outside it (StoreIndirectBuffer), so nothing is written that the buffer cache does not know.
struct WindowExtent {
	uint32_t count = 0;
	int64_t  lo = INT64_MAX, hi = INT64_MIN;
	// The anchors seen, up to WindowLearned of them: a bound is only trusted for a buffer that follows its
	// anchor at MANY places (an object's header and its records). One that was seen at a few addresses (a
	// per-frame pointer: 0xd18a..., 13 MB off in another scene) keeps waiting - a store dropped there left a
	// dependent dispatch hanging (title, 2026-12-23).
	std::unordered_set<uint64_t> anchors;
	bool                         announced = false;
};
struct WindowAnchor {
	uint64_t shader_hash = 0, address = 0;
	uint32_t source = 0, site = 0; // (site: the load's code offset - the extents are learned per load site: a
	                               // load in another structure, megabytes away, is no anchor for the buffer)
};
constexpr uint32_t                             WindowLearned  = 128;
constexpr uint64_t                             WindowMaxBound = uint64_t {32} << 20u;
std::unordered_map<uint64_t, WindowExtent>     g_window_extents;  // GPU thread
std::vector<WindowAnchor>                      g_window_anchors;  // of the running walk
std::vector<ResourceSnapshot::WindowBound>     g_window_bounds;   // of the running walk
std::unordered_set<uint64_t>                   g_window_shaders, g_window_refused;
// The (shader, source, load site) keys whose load was ever seen reading GPU-written memory (WindowNoteAnchor).
std::unordered_set<uint64_t>                   g_window_seen;
std::atomic<uint64_t> g_diag_window_bounds {0}, g_diag_window_bound_bytes {0}, g_diag_window_unlearned {0};

// [diag] Why a load that forms a V# of a compute shader still waits: per (shader, load site, reason).
// Reasons: 1 no extent yet, 2 fewer than WindowLearned anchors, 3 bound too wide, 4 bound below 0, 5 bound not mapped
// or smaller than what was seen; 10 not in KYTY_WINDOW_NOWAIT_ONLY, 11 the source is an indirect descriptor, 12 a
// buffer of the source is not accessed by address, 13 the source is no buffer; 6 another load of the source is
// not learned yet; 20 first sight of the address,
// 21 the shader was sent back to waiting; 30 the no-wait switch is off.
struct WindowWhy {
	uint64_t hash = 0, count = 0;
	uint32_t site = 0, reason = 0, source = 0;
	int64_t  lo = 0, hi = 0;
	size_t   anchors = 0;
};
std::mutex                              g_diag_window_why_mutex;
std::unordered_map<uint64_t, WindowWhy> g_diag_window_why;
thread_local uint32_t                   t_window_why = 0, t_window_why_site = 0, t_window_why_source = 0;
thread_local int64_t                    t_window_why_lo = 0, t_window_why_hi = 0;
thread_local size_t                     t_window_why_anchors = 0;

void WindowNoteWhy(uint64_t hash) {
	if (t_window_why == 0u) return;
	std::scoped_lock lock(g_diag_window_why_mutex);
	if (g_diag_window_why.size() > 4096u) return;
	auto& why = g_diag_window_why[(hash * 0x9E3779B97F4A7C15ull + t_window_why_site) * 64u + t_window_why];
	why.hash = hash, why.site = t_window_why_site, why.reason = t_window_why, why.source = t_window_why_source;
	why.lo = t_window_why_lo, why.hi = t_window_why_hi, why.anchors = t_window_why_anchors;
	why.count++;
}

uint64_t WindowExtentKey(uint64_t shader_hash, uint32_t source, uint32_t site) {
	return (shader_hash * 0x9E3779B97F4A7C15ull + source) * 0xC2B2AE3D27D4EB4Full + site;
}

uint64_t WindowExtentKey(uint64_t shader_hash, uint32_t source, uint32_t site);

void WindowNoteAnchor(uint64_t shader_hash, uint32_t source, uint32_t site, uint64_t address) {
	if (g_window_seen.size() < (size_t {1} << 16u)) g_window_seen.insert(WindowExtentKey(shader_hash, source, site));
	for (auto& anchor: g_window_anchors) {
		if (anchor.shader_hash == shader_hash && anchor.source == source && anchor.site == site) {
			anchor.address = address;
			return;
		}
	}
	g_window_anchors.push_back({shader_hash, address, source, site});
}

// The bound for a source anchored at the load of this site at address, or false: not learned yet, too wide, or
// not mapped.
bool WindowBoundFor(uint64_t shader_hash, uint32_t source, uint32_t site, uint64_t address,
                    ResourceSnapshot::WindowBound& bound) {
	const auto found = g_window_extents.find(WindowExtentKey(shader_hash, source, site));
	t_window_why_source = source;
	t_window_why_lo = t_window_why_hi = 0;
	t_window_why_anchors = 0;
	if (found == g_window_extents.end()) {
		t_window_why = 1;
		return false;
	}
	t_window_why_lo = found->second.lo, t_window_why_hi = found->second.hi, t_window_why_anchors = found->second.anchors.size();
	if (found->second.anchors.size() < WindowLearned) {
		t_window_why = 2;
		return false;
	}
	auto&      extent = found->second;
	// The margin around what was seen: KYTY_WINDOW_MARGIN_PCT percent of the extent (default 100) plus
	// KYTY_WINDOW_MARGIN_KB (default 1024) above it. The host marks, protects and reads back the whole bound for
	// every dispatch, so its size is what the path costs; a store outside it is dropped and sends the shader back
	// to waiting.
	static const uint64_t margin_pct = [] {
		const char* value = std::getenv("KYTY_WINDOW_MARGIN_PCT");
		return value != nullptr ? std::strtoull(value, nullptr, 10) : 100u;
	}();
	static const uint64_t margin_bytes = [] {
		const char* value = std::getenv("KYTY_WINDOW_MARGIN_KB");
		return (value != nullptr ? std::strtoull(value, nullptr, 10) : 1024u) << 10u;
	}();
	const auto seen_below = extent.lo < 0 ? static_cast<uint64_t>(-extent.lo) : 0u;
	const auto seen_above = static_cast<uint64_t>(std::max<int64_t>(extent.hi, 0));
	const auto below      = seen_below != 0u ? seen_below + seen_below * margin_pct / 100u + 65536u : 0u;
	const auto above      = seen_above + seen_above * margin_pct / 100u + margin_bytes;
	if (!extent.announced) {
		extent.announced = true;
		std::fprintf(stderr, "[window] shader 0x%016llx source %u load at +%u: it stops waiting; the buffer lay in [%lld, %lld) "
		             "from the load's address at %zu places, bound = %llu bytes below and %llu above\n",
		             static_cast<unsigned long long>(shader_hash), source, site, static_cast<long long>(extent.lo),
		             static_cast<long long>(extent.hi), extent.anchors.size(), static_cast<unsigned long long>(below),
		             static_cast<unsigned long long>(above));
		std::fflush(stderr);
	}
	if (below > address || below + above > WindowMaxBound) {
		t_window_why = below > address ? 4 : 3;
		return false;
	}
	const auto begin  = (address - below) & ~uint64_t {4095};
	const auto wanted = ((address + above + 4095u) & ~uint64_t {4095}) - begin;
	const auto mapped = Libs::LibKernel::Memory::TryClampRangeSize(begin, wanted) & ~uint64_t {4095};
	// (what was seen must fit at least)
	if (mapped == 0u || begin + mapped < address + static_cast<uint64_t>(std::max<int64_t>(extent.hi, 0))) {
		t_window_why = 5;
		return false;
	}
	bound = {source, begin, mapped};
	return true;
}

// The shader's flag of a store outside its bound (BufferCache::TakeWindowDrops): that shader waits again.
void WindowPollDrops() {
	static int64_t last = 0;
	const auto     now  = Common::CoarseNowNs();
	if (now == last) return;
	last = now;
	static std::vector<uint32_t> slots;
	slots.clear();
	Libs::LibKernel::Memory::TakeGpuWindowDrops(slots);
	for (const auto slot: slots) {
		bool named = false;
		for (const auto hash: g_window_shaders) {
			if ((hash & 1023u) != slot || g_window_refused.contains(hash)) continue;
			named = true;
			g_window_refused.insert(hash);
			std::fprintf(stderr, "[window] shader 0x%016llx stored outside the bound its host range was given: its loads "
			             "wait for the GPU again\n", static_cast<unsigned long long>(hash));
		}
		if (!named) {
			std::fprintf(stderr, "[window] a store outside its bound was flagged in slot %u by no known shader: every shader "
			             "waits again\n", slot);
			g_window_refused.insert(g_window_shaders.begin(), g_window_shaders.end());
		}
		std::fflush(stderr);
	}
}

int64_t WindowNowNs() {
	return std::chrono::steady_clock::now().time_since_epoch().count();
}

// Takes the read-back values the GPU has finished (at most every 2 ms: the check asks the GPU for its tick).
void WindowRefresh(int64_t now) {
	static int64_t                                    last = 0;
	static std::vector<std::pair<uint64_t, uint32_t>> values;
	if (now - last < 2'000'000ll) return;
	last = now;
	values.clear();
	Libs::LibKernel::Memory::TakeGpuDwordReadbacks(values);
	for (const auto& [address, value]: values) {
		const auto known = g_window_verified.find(address);
		if (known == g_window_verified.end()) continue;
		g_diag_window_refreshed.fetch_add(1, std::memory_order_relaxed);
		if (known->second.value != value) g_diag_window_changed.fetch_add(1, std::memory_order_relaxed);
		known->second = {value, now};
	}
}

bool WindowNoWaitOn() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_window_nowait_on");
	}
	return on;
}

// The load at rip is such a load: its flat slots, or nothing.
const LoadSite* WindowSiteFlat(uint64_t rip) {
	if (!t_allow_gpu_fills || t_running_walker == nullptr || t_walk_plan == nullptr || t_walk_plan->stage != ShaderType::Compute)
		return nullptr;
	const auto offset = static_cast<uint32_t>(rip - reinterpret_cast<uint64_t>(t_running_walker->getCode()));
	std::scoped_lock lock(g_load_sites_mutex);
	const auto found = g_load_sites.find(t_running_walker);
	if (found == g_load_sites.end()) return nullptr;
	LoadSite key;
	key.offset      = offset;
	const auto site = std::lower_bound(found->second.begin(), found->second.end(), key);
	if (site == found->second.end() || site->offset != offset) return nullptr;
	constexpr uint8_t Allowed = UseFlat | UseDescriptor4 | UseDescriptor8;
	if ((site->uses & ~Allowed) != 0u || (site->uses & (UseDescriptor4 | UseDescriptor8)) == 0u || site->sources.empty())
		return nullptr;
	const auto& plan = *t_walk_plan;
	t_window_why_site = offset;
	t_window_why_lo = t_window_why_hi = 0;
	t_window_why_anchors = 0;
	{
		// [diag] KYTY_WINDOW_NOWAIT_ONLY=<hex hash>[,<hex hash>...]: only these shaders (to tell them apart: with
		// all of them the title's scene change hung the GPU, 2026-12-23).
		static const std::vector<uint64_t> only = [] {
			std::vector<uint64_t> list;
			const char*           value = std::getenv("KYTY_WINDOW_NOWAIT_ONLY");
			while (value != nullptr && *value != 0) {
				char* end = nullptr;
				list.push_back(std::strtoull(value, &end, 16));
				if (end == nullptr || *end != ',') break;
				value = end + 1;
			}
			return list;
		}();
		if (!only.empty() && std::ranges::find(only, plan.shader_hash) == only.end()) {
			t_window_why = 10;
			return nullptr;
		}
	}
	for (const auto source: site->sources) {
		t_window_why_source = source;
		if (source >= plan.descriptor_sources.size() || plan.descriptor_sources[source].indirect_descriptor.has_value()) {
			t_window_why = 11;
			return nullptr;
		}
		bool any = false;
		for (const auto& buffer: plan.info.buffers) {
			if (buffer.source != source) continue;
			if (!buffer.by_address) {
				t_window_why = 12;
				return nullptr;
			}
			any = true;
		}
		if (!any) {
			t_window_why = 13; // (the V# of something else)
			return nullptr;
		}
	}
	return &*site; // (the sites of a walker never change once it is generated)
}

uint32_t SlowLoadSynchronized(uint64_t address, uint64_t rip) {
	// As KytyExceptionHandler does for a faulting walker load.
	if (Libs::LibKernel::Memory::SrtGpuCopyCandidate(address, sizeof(uint32_t)) && SrtWalkerDeferToGpu(rip, address)) {
		g_diag_walker_check.deferred++;
		return 0;
	}
	SrtWalkerNoteFault(rip);
	// Queue yield: not for a value the walk would follow as a pointer (the walk goes on with 0).
	if (t_yield_allowed && t_last_site_uses != 0u && (t_last_site_uses & UsePointer) == 0u &&
	    Libs::LibKernel::Memory::GpuBytesPending(address, sizeof(uint32_t))) {
		uint64_t tick = 0;
		if (Libs::Graphics::QueueYieldFlush(tick)) {
			t_yielded    = true;
			t_yield_tick = tick;
			g_diag_walker_check.yields++;
			SrtWalkerClearFault();
			return 0;
		}
	}
	uint32_t   stale   = 0;
	const bool pending = Libs::LibKernel::Memory::GpuBytesPending(address, sizeof(uint32_t)) &&
	                     Libs::LibKernel::Memory::TryReadBacking(address, &stale, sizeof(stale));
	t_window_why = 0;
	const auto* const window = pending && g_runtime_buffers_enabled.load(std::memory_order_relaxed) ? WindowSiteFlat(rip) : nullptr;
	const auto window_now = window != nullptr ? WindowNowNs() : 0;
	if (window != nullptr) g_diag_window_load = address;
	if (window != nullptr) {
		for (const auto source: window->sources) WindowNoteAnchor(t_walk_plan->shader_hash, source, window->offset, address);
	}
	if (window != nullptr && WindowNoWaitOn()) {
		WindowPollDrops();
		// The value itself is not needed any more (the host binds the bound, the shader has the real one): the
		// last one seen keeps the V# the host decodes a valid one.
		const auto hash  = t_walk_plan->shader_hash;
		const auto known = g_window_verified.find(address);
		if (known == g_window_verified.end()) t_window_why = 20;
		else if (g_window_refused.contains(hash)) t_window_why = 21;
		if (known != g_window_verified.end() && !g_window_refused.contains(hash)) {
			static std::vector<ResourceSnapshot::WindowBound> bounds;
			bounds.clear();
			// A source that already has a bound in this walk (another load of it did not wait) needs no second
			// one. Such a load can never learn an extent of its own: the extents are learned from the V# the host
			// binds, and it only reads GPU-written memory in walks where the first load did not wait - the first
			// load's wait downloads the header both lie in (a194's +5643 behind +4788, 2026-12-24).
			bool learned = true;
			for (const auto source: window->sources) {
				if (std::ranges::any_of(g_window_bounds, [&](const auto& existing) { return existing.source == source; })) continue;
				ResourceSnapshot::WindowBound bound;
				if (!WindowBoundFor(hash, source, window->offset, address, bound)) {
					learned = false;
					break;
				}
				bounds.push_back(bound);
			}
			if (learned) {
				for (const auto& bound: bounds) {
					bool replaced = false;
					for (auto& existing: g_window_bounds) {
						if (existing.source != bound.source) continue;
						// Two loads feed this source: each bound holds the buffer, so does their intersection.
						const auto begin = std::max(existing.begin, bound.begin);
						const auto end   = std::min(existing.begin + existing.size, bound.begin + bound.size);
						if (begin < end) existing = {bound.source, begin, end - begin};
						replaced = true;
					}
					if (!replaced) g_window_bounds.push_back(bound);
					g_diag_window_bounds.fetch_add(1, std::memory_order_relaxed);
					g_diag_window_bound_bytes.fetch_add(bound.size, std::memory_order_relaxed);
				}
				g_window_shaders.insert(hash);
				g_diag_load_nowait = true;
				for (const auto flat: window->flat) t_gpu_fills.emplace_back(flat, address);
				if (window->flat.empty()) {
					// [diag] No flat slot takes this load's value itself: where does the shader have it from?
					static std::unordered_set<uint64_t> seen;
					if (seen.size() < 32u && seen.insert(hash ^ (uint64_t {window->offset} << 48u)).second)
						std::fprintf(stderr, "[window] shader 0x%016llx load +%u does not wait and fills NO flat slot (uses %u)\n",
						             static_cast<unsigned long long>(hash), window->offset, static_cast<unsigned>(window->uses));
				}
				g_diag_window_nowait.fetch_add(1, std::memory_order_relaxed);
				SrtWalkerClearFault();
				t_sync_pending = false;
				{
					// [diag] KYTY_WINDOW_SHADOW=1: the bound, the fills and the clamp stay, but the walk goes on with
					// the GPU's value (it waits): does the hang come from the walk continuing with an older value?
					// =2: the wait and the download happen as with 1, but the walk still goes on with the OLDER value
					// (is it the value, or what the wait does to the cache and the queue?).
					// =3: the walk goes on with the GPU's value, but its flat slots are uploaded with the OLDER one: only
					// the GPU fill copies give the shader the real value (do the fills deliver?).
					// =4: the walk goes on with the OLDER value, but its flat slots are uploaded with the GPU's one: the
					// fills are not needed (does the older value leak through the walk's other outputs?).
					static const int shadow = [] {
						const char* value = std::getenv("KYTY_WINDOW_SHADOW");
						return value != nullptr && value[0] >= '1' && value[0] <= '4' ? value[0] - '0' : 0;
					}();
					if (shadow != 0) {
						uint32_t now_value = 0;
						if (Libs::LibKernel::Memory::TryReadBufferBacking(address, &now_value, sizeof(now_value))) {
							static uint64_t same = 0, differ = 0;
							static int64_t  reported = 0;
							(now_value == known->second.value ? same : differ)++;
							if (now_value != known->second.value) {
								static uint32_t logged = 0;
								if (logged++ < 40u)
									std::fprintf(stderr, "[window] shadow: shader 0x%016llx load +%u at 0x%llx: the walk would have gone on "
									             "with 0x%x, the GPU has 0x%x\n", static_cast<unsigned long long>(hash), window->offset,
									             static_cast<unsigned long long>(address), known->second.value, now_value);
							}
							if (const auto now = Common::CoarseNowNs(); now - reported > 2'000'000'000ll) {
								reported = now;
								std::fprintf(stderr, "[window] shadow 2s: %llu loads had the value the walk knew, %llu a different one\n",
								             (unsigned long long)same, (unsigned long long)differ);
								same = differ = 0;
							}
							if (shadow == 2) return known->second.value;
							if (shadow == 3) {
								for (const auto flat: window->flat) t_shadow_pokes.emplace_back(flat, known->second.value);
								return now_value;
							}
							if (shadow == 4) {
								for (const auto flat: window->flat) t_shadow_pokes.emplace_back(flat, now_value);
								return known->second.value;
							}
							known->second.value = now_value;
							return now_value;
						}
					}
				}
				return known->second.value;
			}
			g_diag_window_unlearned.fetch_add(1, std::memory_order_relaxed);
		}
	}
	if (window != nullptr && t_window_why == 0u) t_window_why = 30;
	if (pending && t_walk_plan != nullptr) WindowNoteWhy(t_walk_plan->shader_hash);
	if (pending && t_walk_plan != nullptr && (t_window_why == 1u || t_window_why == 6u || t_window_why == 12u)) {
		// [diag] Once per walker: its loads that feed descriptors and the plan's buffers.
		static std::unordered_set<const void*> dumped;
		if (dumped.size() < 24u && dumped.insert(t_running_walker).second) {
			const auto& plan = *t_walk_plan;
			std::fprintf(stderr, "[window] walker %p of shader 0x%016llx (plan %p, %zu sources, reason %u at +%u):\n",
			             static_cast<const void*>(t_running_walker), static_cast<unsigned long long>(plan.shader_hash),
			             static_cast<const void*>(&plan), plan.descriptor_sources.size(), t_window_why, t_window_why_site);
			{
				std::scoped_lock lock(g_load_sites_mutex);
				if (const auto found = g_load_sites.find(t_running_walker); found != g_load_sites.end()) {
					for (const auto& site: found->second) {
						if (site.sources.empty()) continue;
						std::string sources;
						for (const auto source: site.sources) sources += fmt::format(" {}", source);
						std::fprintf(stderr, "[window]   load +%u uses %u, %zu flat slots, sources%s\n", site.offset,
						             static_cast<unsigned>(site.uses), site.flat.size(), sources.c_str());
					}
				}
			}
			for (size_t i = 0; i < plan.info.buffers.size(); ++i) {
				const auto& buffer = plan.info.buffers[i];
				std::fprintf(stderr, "[window]   buffer %zu: source %u pc %u %s%s by_address %d atomic %d indirect root %d, %zu indirect "
				             "resources, scalar %d formatted %d, descriptor index %d\n", i, buffer.source, buffer.first_use_pc,
				             buffer.read ? "R" : "", buffer.written ? "W" : "", buffer.by_address ? 1 : 0, buffer.atomic ? 1 : 0,
				             buffer.indirect_root != BufferResource::NoIndirectBuffer ? 1 : 0, buffer.indirect_resources.size(),
				             buffer.scalar ? 1 : 0, buffer.formatted ? 1 : 0, static_cast<int>(buffer.descriptor_index));
			}
			std::fflush(stderr);
		}
	}
	uint32_t   value = 0;
	const bool read  = Libs::LibKernel::Memory::TryReadBufferBacking(address, &value, sizeof(value));
	SrtWalkerClearFault();
	if (read) {
		g_diag_walker_check.synced++;
		t_sync_pending = pending;
		t_sync_stale   = stale;
		if (window != nullptr) {
			if (g_window_verified.size() > (size_t {1} << 20u)) g_window_verified.clear();
			g_window_verified[address] = {value, window_now};
			g_diag_window_waited.fetch_add(1, std::memory_order_relaxed);
		}
		if (pending) {
			NoteDescriptorWait(rip);
			g_diag_walker_check.pending++;
			if (stale == value) {
				g_diag_walker_check.same++;
			} else {
				g_diag_walker_check.differ++;
				g_diag_walker_check.differ_by_class[t_last_site_uses & 127u]++;
			}
		}
		return value;
	}
	// Not buffer memory: the plain load, which faults and is handled as any other guest access.
	return *reinterpret_cast<const volatile uint32_t*>(address);
}
} // namespace

void SrtWalkerEnableRuntimeBuffers(bool on) {
	g_runtime_buffers_enabled.store(on, std::memory_order_relaxed);
	// [diag] KYTY_RTBUF_FORCE=<hex hash>:<pc>,<pc>;<hex hash>:<pc>: these buffers are accessed by address from the
	// start, without the walker having waited for them (to try one shader's by-address program on its own).
	static const bool forced = [] {
		const char* value = std::getenv("KYTY_RTBUF_FORCE");
		while (value != nullptr && *value != 0) {
			char*      end  = nullptr;
			const auto hash = std::strtoull(value, &end, 16);
			if (end == nullptr || *end != ':') break;
			value = end + 1;
			for (;;) {
				const auto pc = static_cast<uint32_t>(std::strtoul(value, &end, 10));
				const bool asked = RequestRuntimeBuffer(hash, pc);
				std::fprintf(stderr, "[rtbuf] forced: shader 0x%016llx buffer first used at pc %u%s\n",
				             static_cast<unsigned long long>(hash), pc, asked ? "" : " (asked before)");
				if (end == nullptr || *end != ',') break;
				value = end + 1;
			}
			if (end == nullptr || *end != ';') break;
			value = end + 1;
		}
		return true;
	}();
	(void)forced;
}

void SrtWalkerDiagReport() {
	static auto last = std::chrono::steady_clock::now();
	const auto  now  = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(2)) return;
	last = now;
	if (const auto nowait = g_diag_window_nowait.exchange(0), waited = g_diag_window_waited.exchange(0); nowait != 0u || waited != 0u)
	{
		const auto bounds = g_diag_window_bounds.exchange(0);
		std::fprintf(stderr, "[diag] by-address windows 2s: %llu loads that form their V# did not wait (the host binds a "
		             "bound around the load's address: %llu bounds, %llu bytes on average), %llu waited (first sight of the "
		             "address, a shader sent back to waiting, or the switch is off; %llu of them: the bound is not learned "
		             "yet or too wide); %zu shaders run so, %zu sent back\n",
		             (unsigned long long)nowait, (unsigned long long)bounds,
		             (unsigned long long)(bounds != 0u ? g_diag_window_bound_bytes.exchange(0) / bounds : 0u),
		             (unsigned long long)waited, (unsigned long long)g_diag_window_unlearned.exchange(0),
		             g_window_shaders.size(), g_window_refused.size());
		std::vector<WindowWhy> whys;
		{
			std::scoped_lock lock(g_diag_window_why_mutex);
			for (const auto& [key, why]: g_diag_window_why) whys.push_back(why);
			g_diag_window_why.clear();
		}
		std::ranges::sort(whys, [](const WindowWhy& a, const WindowWhy& b) { return a.count > b.count; });
		for (size_t i = 0; i < whys.size() && i < 10u; ++i)
			std::fprintf(stderr, "[diag]   still waiting: shader 0x%016llx load +%u source %u: %llux, reason %u (extent [%lld, %lld) at %zu "
			             "places)\n", (unsigned long long)whys[i].hash, whys[i].site, whys[i].source, (unsigned long long)whys[i].count,
			             whys[i].reason, (long long)whys[i].lo, (long long)whys[i].hi, whys[i].anchors);
	}
	std::fprintf(stderr, "[diag] walker check 2s: %llu loads of GPU-written pages without a fault (%llu left to the "
	             "GPU copy, %llu synchronized)%s\n",
	             (unsigned long long)g_diag_walker_check.slow.exchange(0),
	             (unsigned long long)g_diag_walker_check.deferred.exchange(0),
	             (unsigned long long)g_diag_walker_check.synced.exchange(0), g_walker_check_on ? "" : " (OFF)");
	{
		// TSC ticks per ms, from the ticks and the time since the last report.
		static uint64_t last_ticks = __rdtsc();
		static auto     last_time  = std::chrono::steady_clock::now();
		const auto      ticks      = __rdtsc();
		const auto      time       = std::chrono::steady_clock::now();
		const double    per_ms     = static_cast<double>(ticks - last_ticks) /
		                             std::max(std::chrono::duration<double, std::milli>(time - last_time).count(), 1.0);
		last_ticks = ticks;
		last_time  = time;
		auto&      d      = g_diag_walker_check;
		const auto clean  = d.clean.exchange(0);
		const auto waits  = d.waits.exchange(0);
		const auto ms     = [&](std::atomic<uint64_t>& value) { return static_cast<double>(value.exchange(0)) / per_ms; };
		const auto serve  = ms(d.serve_ticks);
		const auto fast   = ms(d.clean_ticks);
		const auto sync   = ms(d.sync_ticks);
		const auto waited = ms(d.wait_ticks);
		std::fprintf(stderr, "[diag] walker yields 2s: %llu walks abandoned for the queue to yield\n",
		             (unsigned long long)d.yields.exchange(0));
		std::fprintf(stderr, "[diag] walker known fills 2s: %llu loads answered from a fill's value; path off: %llu compared "
		             "with the synchronized value, %llu different\n",
		             (unsigned long long)d.known.exchange(0), (unsigned long long)d.known_checked.exchange(0),
		             (unsigned long long)d.known_differ.exchange(0));
		std::fprintf(stderr, "[diag] walker slow loads 2s: serving game faults %.1f ms; %llu clean reads %.1f ms; the rest "
		             "%.1f ms (%llu over 20 us: %.1f ms); by kind: other %llu, split pass %llu, other linked %llu, draw %llu, "
		             "compute %llu\n",
		             serve, (unsigned long long)clean, fast, sync, (unsigned long long)waits, waited,
		             (unsigned long long)d.by_kind[0].exchange(0), (unsigned long long)d.by_kind[1].exchange(0),
		             (unsigned long long)d.by_kind[2].exchange(0), (unsigned long long)d.by_kind[3].exchange(0),
		             (unsigned long long)d.by_kind[4].exchange(0));
		std::vector<std::pair<std::pair<uint64_t, uint32_t>, DiagWaitReader>> readers(g_diag_wait_readers.begin(),
		                                                                              g_diag_wait_readers.end());
		g_diag_wait_readers.clear();
		std::ranges::sort(readers, [](const auto& a, const auto& b) { return a.second.ticks > b.second.ticks; });
		std::string text;
		const char* kinds[] = {"other", "split pass", "other linked", "draw", "compute"};
		for (size_t i = 0; i < readers.size() && i < 10u; ++i)
			text += fmt::format(" [0x{:016x} q{} {} uses {}: {}x {:.1f} ms, last 0x{:x}; {} loads, {} pending, {} differ "
			                    "(last 0x{:x} -> 0x{:x}); written by: shader {}, mirrorable copy {}, other copy {}, clean fill {}, "
			                    "other fill {}]", readers[i].first.first, readers[i].second.queue,
			                    kinds[readers[i].first.second >> 8u], readers[i].first.second & 255u, readers[i].second.count,
			                    static_cast<double>(readers[i].second.ticks) / per_ms, readers[i].second.address,
			                    readers[i].second.loads, readers[i].second.pending, readers[i].second.differ,
			                    readers[i].second.stale, readers[i].second.value, readers[i].second.copied[0],
			                    readers[i].second.copied[1], readers[i].second.copied[2], readers[i].second.copied[3],
			                    readers[i].second.copied[4]);
		std::fprintf(stderr, "[diag] walker waits by reader 2s (%zu readers; uses: 1 flat,2 desc4,4 desc8,8 cond,16 host,32 ptr,"
		             "64 derived):%s\n", readers.size(), text.c_str());
	}
	std::string classes;
	for (uint32_t mask = 0; mask < 128u; ++mask)
		if (const auto n = g_diag_walker_check.differ_by_class[mask].exchange(0); n != 0u)
			classes += " " + std::to_string(mask) + ":" + std::to_string(n);
	std::fprintf(stderr, "[diag] walker speculation 2s: %llu loads of pending GPU writes, unsynchronized value equal "
	             "%llu, different %llu; different by use mask (1 flat,2 desc4,4 desc8,8 cond,16 host,32 ptr,64 "
	             "derived):%s\n",
	             (unsigned long long)g_diag_walker_check.pending.exchange(0),
	             (unsigned long long)g_diag_walker_check.same.exchange(0),
	             (unsigned long long)g_diag_walker_check.differ.exchange(0), classes.c_str());
	// The switch is also polled here, so turning it back on works without slow loads.
	g_walker_check_on = std::filesystem::exists("C:/Dev/kyty_walkercheck_off") ? 0u : 1u;
}

void SrtWalkerNoteFault(uint64_t rip) {
	static const auto names = [] {
		std::array<std::string, 128> result;
		const std::array<const char*, 7> parts {"flat", "desc4", "desc8", "condition", "host-value", "pointer",
		                                        "flat-derived"};
		for (uint32_t mask = 0; mask < 128u; ++mask) {
			std::string name = "walker:";
			for (uint32_t bit = 0; bit < parts.size(); ++bit)
				if ((mask & (1u << bit)) != 0u) name += std::string(name.back() == ':' ? "" : "+") + parts[bit];
			if (mask == 0u) name += "unused";
			result[mask] = name;
		}
		return result;
	}();
	t_walker_fault_class = "walker:unknown-site";
	if (t_running_walker == nullptr) return;
	const auto offset = static_cast<uint32_t>(rip - reinterpret_cast<uint64_t>(t_running_walker->getCode()));
	std::scoped_lock lock(g_load_sites_mutex);
	const auto found = g_load_sites.find(t_running_walker);
	if (found == g_load_sites.end()) return;
	LoadSite   key;
	key.offset      = offset;
	const auto site = std::lower_bound(found->second.begin(), found->second.end(), key);
	t_last_site_uses = 0;
	if (site != found->second.end() && site->offset == offset) {
		t_walker_fault_class = names[site->uses].c_str();
		t_last_site_uses     = site->uses;
	}
}

bool SrtWalkerDeferToGpu(uint64_t rip, uint64_t address) {
	if (!t_allow_gpu_fills || t_running_walker == nullptr) return false;
	const auto offset = static_cast<uint32_t>(rip - reinterpret_cast<uint64_t>(t_running_walker->getCode()));
	std::scoped_lock lock(g_load_sites_mutex);
	const auto found = g_load_sites.find(t_running_walker);
	if (found == g_load_sites.end()) return false;
	LoadSite   key;
	key.offset      = offset;
	const auto site = std::lower_bound(found->second.begin(), found->second.end(), key);
	if (site == found->second.end() || site->offset != offset || site->uses != UseFlat || site->flat.empty())
		return false;
	for (const auto flat: site->flat) t_gpu_fills.emplace_back(flat, address);
	return true;
}

uint64_t SrtWalkerDiagWindowLoad() {
	return g_diag_window_load;
}

std::vector<ResourceSnapshot::WindowBound> SrtWalkerTakeWindowBounds() {
	return std::exchange(g_window_bounds, {});
}

void SrtWalkerNoteWindowRange(uint64_t shader_hash, uint32_t source, uint64_t begin, uint64_t end) {
	if (g_window_extents.size() > (size_t {1} << 16u)) g_window_extents.clear();
	for (const auto& anchor: g_window_anchors) {
		if (anchor.shader_hash != shader_hash || anchor.source != source) continue;
		auto& extent = g_window_extents[WindowExtentKey(shader_hash, source, anchor.site)];
		extent.count += extent.count < UINT32_MAX ? 1u : 0u;
		if (extent.anchors.size() < WindowLearned) extent.anchors.insert(anchor.address);
		extent.lo = std::min(extent.lo, static_cast<int64_t>(begin - anchor.address));
		extent.hi = std::max(extent.hi, static_cast<int64_t>(end - anchor.address));
	}
}

void SrtWalkerAllowGpuFills(bool allow) {
	if (allow) {
		g_diag_walk_loads.clear();
		g_diag_window_load = 0;
		g_window_anchors.clear();
		g_window_bounds.clear();
	}
	t_allow_gpu_fills = allow;
	t_gpu_fills.clear();
	if (allow) t_shadow_pokes.clear();
}

void SrtWalkerShadowPoke(std::vector<uint32_t>& flat) {
	for (const auto& [index, value]: t_shadow_pokes)
		if (index < flat.size()) flat[index] = value;
	t_shadow_pokes.clear();
}

std::vector<std::pair<uint32_t, uint64_t>> SrtWalkerTakeGpuFills() {
	return std::exchange(t_gpu_fills, {});
}

const char* SrtWalkerFaultClass() {
	return t_walker_fault_class;
}

void SrtWalkerClearFault() {
	t_walker_fault_class = nullptr;
}

uint32_t SrtWalkerLoadLength(uint64_t rip) {
	if (t_running_walker == nullptr ||
	    rip - reinterpret_cast<uint64_t>(t_running_walker->getCode()) >= t_running_walker->getSize())
		return 0;
	const auto* code = reinterpret_cast<const uint8_t*>(rip);
	return code[0] == 0x41u && code[1] == 0x8bu && code[2] == 0x02u ? 3 : 0;
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
