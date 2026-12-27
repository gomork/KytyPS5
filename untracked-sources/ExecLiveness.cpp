#include "graphics/shader/recompiler/ir/passes/ExecLiveness.h"

#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <cstdlib>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

// Operations whose result in a lane depends only on their operands in that lane (and that have
// no other effect): the lanes observing an operand are the lanes observing the result.
bool IsLaneLocal(ValueOpcode opcode) {
	switch (opcode) {
		case ValueOpcode::BitCastU16F16:
		case ValueOpcode::BitCastF16U16:
		case ValueOpcode::BitCastU32F32:
		case ValueOpcode::BitCastF32U32:
		case ValueOpcode::BitCastU64F64:
		case ValueOpcode::BitCastF64U64:
		case ValueOpcode::ConvertU16U32:
		case ValueOpcode::ConvertU32U16:
		case ValueOpcode::ConvertU8U32:
		case ValueOpcode::ConvertU32U8:
		case ValueOpcode::ConvertF32F16:
		case ValueOpcode::ConvertF16F32:
		case ValueOpcode::ConvertS32F32:
		case ValueOpcode::ConvertU32F32:
		case ValueOpcode::ConvertF32S32:
		case ValueOpcode::ConvertF64S32:
		case ValueOpcode::ConvertF32F64:
		case ValueOpcode::ConvertF64F32:
		case ValueOpcode::ConvertF32U32:
		case ValueOpcode::ConvertF64U32:
		case ValueOpcode::CompositeConstructU64:
		case ValueOpcode::CompositeConstructU32x2:
		case ValueOpcode::CompositeConstructU32x3:
		case ValueOpcode::CompositeConstructF32x2:
		case ValueOpcode::CompositeConstructU32x4:
		case ValueOpcode::CompositeExtractU64:
		case ValueOpcode::CompositeExtractU32x2:
		case ValueOpcode::CompositeExtractU32x3:
		case ValueOpcode::CompositeExtractU32x4:
		case ValueOpcode::PackHalf2x16:
		case ValueOpcode::PackSnorm2x16:
		case ValueOpcode::PackUnorm2x16:
		case ValueOpcode::PackFloat2x16Rtz:
		case ValueOpcode::FPAbs32:
		case ValueOpcode::FPNeg32:
		case ValueOpcode::FPSaturate32:
		case ValueOpcode::BitFieldInsert:
		case ValueOpcode::BitFieldUExtract:
		case ValueOpcode::BitFieldSExtract:
		case ValueOpcode::IAdd32:
		case ValueOpcode::IAdd64:
		case ValueOpcode::ISub32:
		case ValueOpcode::ISub64:
		case ValueOpcode::IMul32:
		case ValueOpcode::UDiv32:
		case ValueOpcode::SMulHi:
		case ValueOpcode::UMulHi:
		case ValueOpcode::IAbs32:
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
		case ValueOpcode::BitReverse32:
		case ValueOpcode::BitCount32:
		case ValueOpcode::FindUMsb32:
		case ValueOpcode::FindILsb32:
		case ValueOpcode::SMin32:
		case ValueOpcode::UMin32:
		case ValueOpcode::SMax32:
		case ValueOpcode::UMax32:
		case ValueOpcode::SMinTri32:
		case ValueOpcode::UMinTri32:
		case ValueOpcode::SMaxTri32:
		case ValueOpcode::UMaxTri32:
		case ValueOpcode::SMedTri32:
		case ValueOpcode::UMedTri32:
		case ValueOpcode::SLessThan32:
		case ValueOpcode::SLessThan64:
		case ValueOpcode::SLessThanEqual64:
		case ValueOpcode::ULessThanEqual64:
		case ValueOpcode::UGreaterThanEqual64:
		case ValueOpcode::ULessThan32:
		case ValueOpcode::ULessThan64:
		case ValueOpcode::IEqual32:
		case ValueOpcode::IEqual64:
		case ValueOpcode::SLessThanEqual32:
		case ValueOpcode::ULessThanEqual32:
		case ValueOpcode::SGreaterThan32:
		case ValueOpcode::UGreaterThan32:
		case ValueOpcode::UGreaterThan64:
		case ValueOpcode::INotEqual32:
		case ValueOpcode::INotEqual64:
		case ValueOpcode::SGreaterThanEqual32:
		case ValueOpcode::UGreaterThanEqual32:
		case ValueOpcode::FPOrdEqual32:
		case ValueOpcode::FPOrdEqual64:
		case ValueOpcode::FPOrdLessThanEqual64:
		case ValueOpcode::FPOrdGreaterThanEqual64:
		case ValueOpcode::FPOrdNotEqual64:
		case ValueOpcode::FPOrdLessThan64:
		case ValueOpcode::FPOrdGreaterThan64:
		case ValueOpcode::FPUnordEqual64:
		case ValueOpcode::FPUnordNotEqual64:
		case ValueOpcode::FPUnordLessThan64:
		case ValueOpcode::FPUnordGreaterThan64:
		case ValueOpcode::FPUnordLessThanEqual64:
		case ValueOpcode::FPUnordGreaterThanEqual64:
		case ValueOpcode::FPUnordEqual32:
		case ValueOpcode::FPOrdNotEqual32:
		case ValueOpcode::FPUnordNotEqual32:
		case ValueOpcode::FPOrdLessThan32:
		case ValueOpcode::FPUnordLessThan32:
		case ValueOpcode::FPOrdGreaterThan32:
		case ValueOpcode::FPUnordGreaterThan32:
		case ValueOpcode::FPOrdLessThanEqual32:
		case ValueOpcode::FPUnordLessThanEqual32:
		case ValueOpcode::FPOrdGreaterThanEqual32:
		case ValueOpcode::FPUnordGreaterThanEqual32:
		case ValueOpcode::FPIsNan32:
		case ValueOpcode::FPIsNan64:
		case ValueOpcode::FPCmpClass32:
		case ValueOpcode::FPCmpClass16:
		case ValueOpcode::FPAdd32:
		case ValueOpcode::FPSub32:
		case ValueOpcode::FPFma32:
		case ValueOpcode::FPMad32:
		case ValueOpcode::FPMul32:
		case ValueOpcode::FPAdd64:
		case ValueOpcode::FPMul64:
		case ValueOpcode::FPFma64:
		case ValueOpcode::FPRecip64:
		case ValueOpcode::FPMin32:
		case ValueOpcode::FPMax32:
		case ValueOpcode::FPMin64:
		case ValueOpcode::FPMax64:
		case ValueOpcode::FPMinTri32:
		case ValueOpcode::FPMaxTri32:
		case ValueOpcode::FPMedTri32:
		case ValueOpcode::FPRecip32:
		case ValueOpcode::FPRecipIFlag32:
		case ValueOpcode::FPRecipSqrt32:
		case ValueOpcode::FPSqrt:
		case ValueOpcode::FPSin:
		case ValueOpcode::FPCos:
		case ValueOpcode::FPExp2:
		case ValueOpcode::FPLog2:
		case ValueOpcode::FPLdexp:
		case ValueOpcode::FPRoundEven32:
		case ValueOpcode::FPFloor32:
		case ValueOpcode::FPCeil32:
		case ValueOpcode::FPTrunc32:
		case ValueOpcode::FPFloor64:
		case ValueOpcode::FPCeil64:
		case ValueOpcode::FPTrunc64:
		case ValueOpcode::FPFract32:
		case ValueOpcode::FPFract64:
		case ValueOpcode::MakeImageAddress:
		case ValueOpcode::Identity: return true;
		default: return false;
	}
}

bool IsSelect(ValueOpcode opcode) {
	return opcode == ValueOpcode::SelectU1 || opcode == ValueOpcode::SelectU32 ||
	       opcode == ValueOpcode::SelectF32 || opcode == ValueOpcode::SelectF64;
}

// Buffer, shared-memory, device-address and image write/atomic accesses whose last operand is
// the per-lane predicate the backend guards them with: their other operands matter only there.
bool IsPredicatedAccess(const Inst& inst) {
	const auto opcode = inst.GetOpcode();
	const auto count  = inst.NumArgs();
	if (count < 2u || count != NumArgsOf(opcode) || ArgTypeOf(opcode, count - 1u) != Type::U1) return false;
	const auto shared = SharedAccessOf(opcode);
	if (shared == SharedAccess::Append || shared == SharedAccess::Consume) return false;
	const auto image = ImageOpcodeInfoOf(opcode).access;
	return BufferAccessOf(opcode) != BufferAccess::None || shared != SharedAccess::None ||
	       AddressOpcodeInfoOf(opcode).access != AddressAccess::None || image == ImageAccess::Write ||
	       image == ImageAccess::Atomic;
}

// The lanes that may observe a value, over-approximated as a disjunction of conjunctions of
// literals: per-lane booleans of the program (by instruction index), possibly negated. EXEC's
// AND chains flatten into their leaves, so a select's condition is proven by finding its leaves.
// Every approximation only adds lanes: a literal may be dropped from a conjunction, and too many
// conjunctions become "all lanes".
using Literal     = uint32_t;              // (index << 1) | negated
using Conjunction = std::vector<Literal>; // Sorted, no duplicates.

struct Lanes {
	static constexpr size_t MaxConjunctions = 12;
	static constexpr size_t MaxLiterals     = 64;

	bool                     all = false;
	std::vector<Conjunction> terms; // Empty and !all: no lane.

	[[nodiscard]] bool None() const { return !all && terms.empty(); }
	bool               operator==(const Lanes&) const = default;

	static Lanes All() { return {.all = true}; }

	// Adds a conjunction, keeping the list free of conjunctions another one covers.
	void Add(Conjunction term) {
		if (all) return;
		if (term.size() > MaxLiterals) term.resize(MaxLiterals); // Fewer literals: more lanes.
		for (size_t i = 1; i < term.size(); ++i) {
			if ((term[i] ^ term[i - 1u]) == 1u) return; // x and not x: no lane.
		}
		if (term.empty()) { // No condition: every lane.
			*this = All();
			return;
		}
		for (const auto& other: terms) {
			if (std::ranges::includes(term, other)) return; // `other` covers `term`.
		}
		std::erase_if(terms, [&](const Conjunction& other) { return std::ranges::includes(other, term); });
		terms.push_back(std::move(term));
		if (terms.size() > MaxConjunctions) *this = All();
	}
	void Merge(const Lanes& other) {
		if (all) return;
		if (other.all) {
			*this = All();
			return;
		}
		for (const auto& term: other.terms) Add(term);
	}
	void Normalize() { std::ranges::sort(terms); }
};

class Analysis {
	static constexpr auto TimeBudget = std::chrono::milliseconds {1500};

public:
	explicit Analysis(Program& program): m_program(program) {}

	ExecLivenessStats Run() {
		ExecLivenessStats stats;
		const auto        start = std::chrono::steady_clock::now();
		Index();
		FindRetreatingEdges();
		// Each value is observed by the union of what its users pass on. Sweeping from the end
		// meets users before definitions; only loops need further rounds. The sets only grow.
		bool changed = true;
		while (changed) {
			changed = false;
			++stats.rounds;
			for (size_t index = m_insts.size(); index-- > 0;) {
				Lanes lanes;
				for (const auto& use: m_insts[index]->Uses()) {
					lanes.Merge(Contribution(*use.user, use.operand));
					if (lanes.all) break;
				}
				lanes.Normalize();
				if (lanes != m_observed[index]) {
					m_observed[index] = std::move(lanes);
					changed           = true;
				}
				if ((index & 255u) == 0u && std::chrono::steady_clock::now() - start > TimeBudget) {
					stats.overflowed = true;
					return stats;
				}
			}
		}
		// Decide every select first: the decisions hold together (each one changes a value only in
		// lanes that nothing observes), so they can be applied in any order.
		std::vector<std::pair<Inst*, Value>> replacements;
		for (auto* inst: m_insts) {
			if (!IsSelect(inst->GetOpcode()) || !inst->HasUses()) continue;
			++stats.selects;
			const auto& observed = m_observed[m_index.at(inst)];
			if (Implies(observed, inst->Arg(0), true)) {
				replacements.emplace_back(inst, inst->Arg(1));
				++stats.to_true;
			} else if (Implies(observed, inst->Arg(0), false)) {
				replacements.emplace_back(inst, inst->Arg(2));
				++stats.to_false;
			}
		}
		if (DiagEnabled()) Diagnose(replacements);
		for (auto& [inst, value]: replacements) inst->ReplaceUsesWith(value);
		return stats;
	}

	// [diag] KYTY_DIAG_EXEC_LIVENESS=1: for the selects kept because all lanes observe them, the
	// root that made the lanes "all", following users whose own lanes were "all".
	static bool DiagEnabled() {
		static const bool enabled = [] {
			const char* value = std::getenv("KYTY_DIAG_EXEC_LIVENESS");
			return value != nullptr && value[0] == '1';
		}();
		return enabled;
	}

	void Diagnose(const std::vector<std::pair<Inst*, Value>>& replacements) {
		std::unordered_set<const Inst*> replaced;
		for (const auto& [inst, value]: replacements) replaced.insert(inst);
		std::unordered_map<std::string, uint32_t> roots;
		uint32_t kept_all = 0, kept_partial = 0;
		std::unordered_map<std::string, uint32_t> missing, terms_with_missing;
		for (auto* inst: m_insts) {
			if (!IsSelect(inst->GetOpcode()) || !inst->HasUses() || replaced.contains(inst)) continue;
			if (const auto& lanes = m_observed[m_index.at(inst)]; !lanes.all) {
				++kept_partial;
				// Which leaves of the condition the first unproven conjunction lacks.
				Conjunction leaves;
				Restrict(leaves, inst->Arg(0), true);
				for (const auto& term: lanes.terms) {
					if (Implies(term, inst->Arg(0), true, 0)) continue;
					for (const auto literal: leaves) {
						if (std::ranges::binary_search(term, literal)) continue;
						const auto* leaf = m_insts[literal >> 1u];
						auto name = std::string(ValueOpcodeName(leaf->GetOpcode()));
						if (leaf->GetOpcode() == ValueOpcode::Phi) name += leaf->Parent() == inst->Parent() ? "(same block)" : "(other block)";
						++missing[name];
					}
					++terms_with_missing[term.size() < 8 ? std::to_string(term.size()) : std::string("8+")];
					break;
				}
				continue;
			}
			++kept_all;
			const Inst*                     at = inst;
			std::unordered_set<const Inst*> seen;
			std::string                     root = "?";
			while (at != nullptr && seen.insert(at).second) {
				const Inst* next = nullptr;
				for (const auto& use: at->Uses()) {
					if (!Contribution(*use.user, use.operand).all) continue;
					const auto opcode = use.user->GetOpcode();
					const auto found  = m_index.find(use.user);
					const bool user_all = found != m_index.end() && m_observed[found->second].all;
					if (opcode == ValueOpcode::Phi && m_retreating.contains(Edge(use.user->PhiBlock(use.operand), use.user->Parent()))) {
						root = "back edge";
						next = nullptr;
						break;
					}
					if (user_all && (opcode == ValueOpcode::Phi || IsSelect(opcode) || IsLaneLocal(opcode) ||
					                 opcode == ValueOpcode::LogicalAnd || opcode == ValueOpcode::LogicalOr ||
					                 opcode == ValueOpcode::LogicalXor || opcode == ValueOpcode::LogicalNot ||
					                 opcode == ValueOpcode::ImageSampleRaw || opcode == ValueOpcode::ImageGatherRaw ||
					                 opcode == ValueOpcode::ImageRead)) {
						next = use.user;
						continue;
					}
					root = std::string(ValueOpcodeName(opcode));
					next = nullptr;
					break;
				}
				if (root != "?" && next == nullptr) break;
				at = next;
			}
			++roots[root];
		}
		std::vector<std::pair<uint32_t, std::string>> sorted;
		for (const auto& [name, count]: roots) sorted.emplace_back(count, name);
		std::ranges::sort(sorted, std::greater {});
		std::string text;
		for (size_t i = 0; i < std::min<size_t>(sorted.size(), 10u); ++i)
			text += " " + sorted[i].second + "=" + std::to_string(sorted[i].first);
		const auto top = [](const std::unordered_map<std::string, uint32_t>& counts) {
			std::vector<std::pair<uint32_t, std::string>> list;
			for (const auto& [name, count]: counts) list.emplace_back(count, name);
			std::ranges::sort(list, std::greater {});
			std::string out;
			for (size_t i = 0; i < std::min<size_t>(list.size(), 10u); ++i)
				out += " " + list[i].second + "=" + std::to_string(list[i].first);
			return out;
		};
		std::fprintf(stderr, "[diag] exec liveness kept: %u all-lanes, %u partial; roots:%s; missing leaves:%s; term sizes:%s\n",
		             kept_all, kept_partial, text.c_str(), top(missing).c_str(), top(terms_with_missing).c_str());
	}

private:
	void Index() {
		for (auto* block: m_program.blocks) {
			for (auto& inst: *block) {
				m_index.emplace(&inst, static_cast<uint32_t>(m_insts.size()));
				m_insts.push_back(&inst);
			}
		}
		m_observed.assign(m_insts.size(), Lanes {});
	}

	// Edges that close a cycle in a depth-first walk from the entry. Values crossing one belong to
	// another iteration, where the lanes and conditions differ.
	void FindRetreatingEdges() {
		if (m_program.blocks.empty()) return;
		std::unordered_set<const Block*> visited, on_stack;
		struct Frame {
			const Block* block;
			size_t       next;
		};
		std::vector<Frame> stack;
		const auto         enter = [&](const Block* block) {
			visited.insert(block);
			on_stack.insert(block);
			stack.push_back({block, 0});
		};
		enter(m_program.blocks.front());
		while (!stack.empty()) {
			auto& frame      = stack.back();
			auto  successors = frame.block->ImmSuccessors();
			if (frame.next == successors.size()) {
				on_stack.erase(frame.block);
				stack.pop_back();
				continue;
			}
			const auto* successor = successors[frame.next++];
			if (on_stack.contains(successor)) {
				m_retreating.insert(Edge(frame.block, successor));
			} else if (!visited.contains(successor)) {
				enter(successor);
			}
		}
		// Blocks the walk did not reach: treat all their incoming edges as retreating.
		for (const auto* block: m_program.blocks) {
			if (visited.contains(block)) continue;
			for (const auto* successor: block->ImmSuccessors()) m_retreating.insert(Edge(block, successor));
		}
	}

	static uint64_t Edge(const Block* from, const Block* to) {
		return std::hash<const void*> {}(from) * 31u ^ std::hash<const void*> {}(to);
	}

	// The literal for a boolean value, or nullopt for constants and values outside the program.
	std::optional<Literal> LiteralOf(Value value, bool positive) const {
		value = value.Resolve();
		if (value.IsImmediate()) return std::nullopt;
		const auto found = m_index.find(value.Instruction());
		if (found == m_index.end()) return std::nullopt;
		return (found->second << 1u) | (positive ? 0u : 1u);
	}

	// term ∧ (value == positive). Positive ANDs and negated ORs flatten into their operands;
	// anything else is one literal. Constants and unknown values add nothing (more lanes).
	void Restrict(Conjunction& term, Value value, bool positive, uint32_t depth = 0) const {
		value = value.Resolve();
		if (value.IsImmediate() || depth > 64u) return;
		const auto* inst   = value.Instruction();
		const auto  opcode = inst->GetOpcode();
		if ((opcode == ValueOpcode::LogicalAnd && positive) || (opcode == ValueOpcode::LogicalOr && !positive)) {
			Restrict(term, inst->Arg(0), positive, depth + 1u);
			Restrict(term, inst->Arg(1), positive, depth + 1u);
			return;
		}
		if (opcode == ValueOpcode::LogicalNot) {
			Restrict(term, inst->Arg(0), !positive, depth + 1u);
			return;
		}
		if (const auto literal = LiteralOf(value, positive)) {
			const auto at = std::ranges::lower_bound(term, *literal);
			if (at == term.end() || *at != *literal) term.insert(at, *literal);
		}
	}

	Lanes Restricted(const Lanes& lanes, Value value, bool positive) const {
		if (lanes.None()) return lanes;
		if (const auto resolved = value.Resolve(); resolved.IsImmediate()) {
			return resolved.U1() == positive ? lanes : Lanes {}; // A false constant leaves no lane.
		}
		Lanes result;
		if (lanes.all) {
			Conjunction term;
			Restrict(term, value, positive);
			result.Add(std::move(term));
			return result;
		}
		for (auto term: lanes.terms) {
			// Lanes where the value is known to be the other way leave nothing, e.g. the old value
			// of Select(exec, new, old) seen by lanes that all have exec's leaves.
			if (Implies(term, value, !positive, 0)) continue;
			Restrict(term, value, positive);
			result.Add(std::move(term));
		}
		return result;
	}

	// Whether every lane of `lanes` has value == positive, by the structure of the value.
	bool Implies(const Lanes& lanes, Value value, bool positive) const {
		if (lanes.None()) return true;
		if (lanes.all) return false;
		return std::ranges::all_of(lanes.terms, [&](const Conjunction& term) { return Implies(term, value, positive, 0); });
	}

	bool Implies(const Conjunction& term, Value value, bool positive, uint32_t depth) const {
		value = value.Resolve();
		if (value.IsImmediate()) return value.U1() == positive;
		if (depth > 64u) return false;
		if (const auto literal = LiteralOf(value, positive); literal && std::ranges::binary_search(term, *literal))
			return true;
		const auto* inst = value.Instruction();
		switch (inst->GetOpcode()) {
			case ValueOpcode::LogicalAnd:
				return positive ? Implies(term, inst->Arg(0), true, depth + 1u) && Implies(term, inst->Arg(1), true, depth + 1u)
				                : Implies(term, inst->Arg(0), false, depth + 1u) || Implies(term, inst->Arg(1), false, depth + 1u);
			case ValueOpcode::LogicalOr:
				return positive ? Implies(term, inst->Arg(0), true, depth + 1u) || Implies(term, inst->Arg(1), true, depth + 1u)
				                : Implies(term, inst->Arg(0), false, depth + 1u) && Implies(term, inst->Arg(1), false, depth + 1u);
			case ValueOpcode::LogicalNot: return Implies(term, inst->Arg(0), !positive, depth + 1u);
			default: return false;
		}
	}

	// The lanes in which `user` observes its operand `operand`, given the lanes observing `user`.
	Lanes Contribution(const Inst& user, size_t operand) const {
		const auto found = m_index.find(&user);
		if (found == m_index.end()) return Lanes::All();
		const auto& lanes  = m_observed[found->second];
		const auto  opcode = user.GetOpcode();
		if (opcode == ValueOpcode::Phi) {
			// Across a back edge the lanes and conditions are another iteration's: assume all.
			if (m_retreating.contains(Edge(user.PhiBlock(operand), user.Parent())))
				return lanes.None() ? Lanes {} : Lanes::All();
			return lanes;
		}
		if (IsSelect(opcode)) {
			if (operand == 0u) return lanes;
			return Restricted(lanes, user.Arg(0), operand == 1u);
		}
		switch (opcode) {
			// The second operand matters only where the first one is true (AND) or false (OR). The
			// first is observed in full, so the guard keeps its value wherever it decides; refining
			// both would let both change in a lane where each hid the other. The translator puts
			// EXEC first (S_SAVEEXEC, VOPC masks), so compares are refined to the active lanes.
			case ValueOpcode::LogicalAnd: return operand == 0u ? lanes : Restricted(lanes, user.Arg(0), true);
			case ValueOpcode::LogicalOr: return operand == 0u ? lanes : Restricted(lanes, user.Arg(0), false);
			case ValueOpcode::LogicalXor:
			case ValueOpcode::LogicalNot: return lanes;
			default: break;
		}
		if (IsLaneLocal(opcode)) return lanes;
		// Outside pixel shaders samples take an explicit LOD (no derivatives from other lanes), so
		// image reads depend only on their own lane's operands.
		if (m_program.stage != ShaderType::Pixel &&
		    (opcode == ValueOpcode::ImageSampleRaw || opcode == ValueOpcode::ImageGatherRaw ||
		     opcode == ValueOpcode::ImageRead || opcode == ValueOpcode::ImageQueryDimensions))
			return lanes;
		if (IsPredicatedAccess(user)) {
			const auto predicate = user.NumArgs() - 1u;
			return operand == predicate ? Lanes::All() : Restricted(Lanes::All(), user.Arg(predicate), true);
		}
		// Cross-lane operations, votes, branch conditions, resources, exports and anything not
		// known to be lane-local read their operands in every lane.
		return Lanes::All();
	}

	Program&                                  m_program;
	std::vector<Inst*>                        m_insts;
	std::unordered_map<const Inst*, uint32_t> m_index;
	std::vector<Lanes>                        m_observed;
	std::unordered_set<uint64_t>              m_retreating;
};

} // namespace

ExecLivenessStats ResolveUnobservedSelects(Program& program) {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_EXEC_LIVENESS");
		return value == nullptr || value[0] != '0';
	}();
	if (!enabled) return {};
	return Analysis(program).Run();
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
