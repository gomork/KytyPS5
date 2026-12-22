#include "graphics/shader/recompiler/ShaderCalls.h"

#include "common/assert.h"
#include "common/diagSwitch.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/frontend/cfg/ShaderCFG.h"
#include "graphics/shader/recompiler/frontend/decode/ShaderDecoder.h"
#include "graphics/shader/recompiler/frontend/translate/Translator.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ConstantPropagation.h"
#include "graphics/shader/recompiler/ir/passes/DeadCodeElimination.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/shader/recompiler/ir/passes/SsaRewrite.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <ranges>
#include <tuple>
#include <unordered_map>
#include <mutex>
#include <unordered_set>
#include <atomic>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <functional>
#include <string>
#include <map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler {

namespace {

// [diag] Prints an IR value as a tree: opcodes with their arguments, immediates by value.
void DiagPrintValue(IR::Value value, int depth, std::string& out) {
	value = value.Resolve();
	out.append(static_cast<size_t>(depth) * 2u, ' ');
	if (auto* inst = value.TryInstruction()) {
		out += fmt::format("{}\n", IR::ValueOpcodeName(inst->GetOpcode()));
		if (depth >= 10) {
			out.append(static_cast<size_t>(depth + 1) * 2u, ' ');
			out += "...\n";
			return;
		}
		for (size_t i = 0; i < inst->NumArgs(); ++i) DiagPrintValue(inst->Arg(i), depth + 1, out);
		return;
	}
	switch (value.GetType()) {
		case IR::Type::U32: out += fmt::format("u32 0x{:x}\n", value.U32()); break;
		case IR::Type::U64: out += fmt::format("u64 0x{:x}\n", value.U64()); break;
		case IR::Type::Void: out += "void\n"; break;
		default: out += fmt::format("imm(type=0x{:x})\n", static_cast<uint32_t>(value.GetType())); break;
	}
}

// [diag] Reports a call whose target KytyPS5 cannot resolve before the dispatch, and writes the
// shader's disassembly to _diag/cs_<hash>.txt next to the emulator.
void DiagReportUnsupportedCall(const ShaderSource& source, const CompileOptions& options, uint32_t call_index,
                               uint32_t half, IR::Value value) {
	const auto& instructions = source.decoded.instructions;
	std::string tree;
	DiagPrintValue(value, 1, tree);
	std::string context;
	const uint32_t first = call_index > 40u ? call_index - 40u : 0u;
	for (uint32_t i = first; i <= call_index && i < instructions.size(); ++i) {
		context += fmt::format("  {}{:08x}: {}\n", i == call_index ? ">" : " ", instructions[i].pc,
		                       Decoder::InstructionToString(instructions[i]));
	}
	std::fprintf(stderr,
	             "[diag] unsupported call: shader=0x%016llx call pc=0x%08x target dword %u failed validation\n"
	             "[diag] target value tree:\n%s[diag] instructions before the call:\n%s",
	             static_cast<unsigned long long>(options.shader_hash), instructions[call_index].pc, half,
	             tree.c_str(), context.c_str());
	std::error_code ec;
	std::filesystem::create_directories("_diag", ec);
	const auto path = fmt::format("_diag/cs_{:016x}.txt", options.shader_hash);
	if (auto* file = std::fopen(path.c_str(), "w")) {
		for (const auto& inst: instructions) {
			std::fprintf(file, "%08x: %s\n", inst.pc, Decoder::InstructionToString(inst).c_str());
		}
		std::fclose(file);
		std::fprintf(stderr, "[diag] full disassembly written to %s\n", path.c_str());
	}
	std::fflush(stderr);
}

// Folds a constant integer expression (immediates combined by add, and, or and shift).
bool ConstantU32(IR::Value value, uint32_t& result) {
	using IR::ValueOpcode;
	value = value.Resolve();
	if (value.IsImmediate()) {
		if (value.GetType() != IR::Type::U32) return false;
		result = value.U32();
		return true;
	}
	const auto* inst = value.Instruction();
	uint32_t    a = 0, b = 0;
	if (inst->NumArgs() != 2 || !ConstantU32(inst->Arg(0), a) || !ConstantU32(inst->Arg(1), b)) return false;
	switch (inst->GetOpcode()) {
		case ValueOpcode::IAdd32: result = a + b; return true;
		case ValueOpcode::BitwiseAnd32: result = a & b; return true;
		case ValueOpcode::BitwiseOr32: result = a | b; return true;
		case ValueOpcode::ShiftLeftLogical32: result = a << (b & 31u); return true;
		default: return false;
	}
}

// Splits a byte offset into a GPU-chosen part and a constant added to it.
void SplitOffset(IR::Value value, IR::Value& dynamic, uint32_t& constant) {
	value = value.Resolve();
	constant = 0;
	dynamic  = value;
	if (ConstantU32(value, constant)) {
		dynamic = {};
		return;
	}
	auto* inst = value.Instruction();
	if (inst->GetOpcode() != IR::ValueOpcode::IAdd32) return;
	uint32_t part = 0;
	for (uint32_t i = 0; i < 2u; ++i) {
		if (ConstantU32(inst->Arg(i), part)) {
			SplitOffset(inst->Arg(1u - i), dynamic, constant);
			constant += part;
			return;
		}
	}
}

// Recognizes a call target read from a function table: both target dwords come from one
// buffer whose descriptor is known before the dispatch, at offset (id << n) + constant, where
// only id is chosen on the GPU. Every table entry then becomes a candidate target.
// The table read a value comes from: ReadConstBuffer(table, (id << n) + constant).
struct TableRead {
	const IR::Inst* resource = nullptr;
	IR::Value       index;
	uint32_t        stride = 0;
	uint32_t        offset = 0; // Byte offset within the entry's load, including the component.
};

// Describes `value` as a table read, or returns why it is not one.
std::string MatchTableRead(const IR::ResourcePlan& plan, IR::Value value, TableRead& result) {
	using IR::ValueOpcode;
	auto* read = value.Resolve().TryInstruction();
	if (read == nullptr || read->GetOpcode() != ValueOpcode::ReadConstBuffer) return "not a ReadConstBuffer";
	auto* buffer = read->Arg(0).Resolve().TryInstruction();
	if (buffer == nullptr || buffer->GetOpcode() != ValueOpcode::GetBufferResource)
		return "buffer is not a GetBufferResource";
	IR::Value dynamic;
	SplitOffset(read->Arg(1), dynamic, result.offset);
	// A multi-dword scalar load keeps each component's byte position (and the instruction's
	// immediate offset) in its memory info, not in the offset operand.
	const auto memory = read->Flags<IR::MemoryFlags>().index;
	if (memory >= plan.memory_info.size()) return "no memory info";
	result.offset += plan.memory_info[memory].offset;
	auto*    shift  = dynamic.TryInstruction();
	uint32_t amount = 0;
	if (shift == nullptr) return fmt::format("offset has no GPU-chosen part (constant {})", result.offset);
	if (shift->GetOpcode() != ValueOpcode::ShiftLeftLogical32)
		return fmt::format("dynamic offset is {}, not ShiftLeftLogical32", IR::ValueOpcodeName(shift->GetOpcode()));
	if (!ConstantU32(shift->Arg(1), amount)) return "shift amount is not constant";
	result.resource = buffer;
	result.index    = shift->Arg(0).Resolve();
	result.stride   = 1u << (amount & 31u);
	return {};
}

// Whether two table reads use the same table and entry.
bool SameTableEntry(const TableRead& a, const TableRead& b) {
	if (!(a.index == b.index) || a.stride != b.stride) return false;
	if (a.resource == b.resource) return true;
	for (size_t i = 0; i < 4u; ++i)
		if (!(a.resource->Arg(i).Resolve() == b.resource->Arg(i).Resolve())) return false;
	return true;
}

bool RecognizeTableCall(const IR::ResourcePlan& plan, const std::array<IR::Value, 2>& values,
                        const std::function<IR::Value(uint32_t)>& read_register, uint32_t target_reg,
                        ShaderSource::Call& site, std::string& reason) {
	const auto fail = [&](std::string text) {
		reason = std::move(text);
		return false;
	};
	std::array<TableRead, 2> halves;
	for (uint32_t half = 0; half < 2u; ++half) {
		if (auto error = MatchTableRead(plan, values[half], halves[half]); !error.empty())
			return fail(fmt::format("half {}: {}", half, error));
		site.table_dword_offset[half] = halves[half].offset;
	}
	if (!SameTableEntry(halves[0], halves[1])) return fail("halves read different tables or entries");
	const auto* resource = halves[0].resource;
	const auto  stride   = halves[0].stride;
	if (stride < 8u || stride > 4096u || site.table_dword_offset[1] != site.table_dword_offset[0] + 4u ||
	    site.table_dword_offset[1] + 4u > stride || (site.table_dword_offset[0] & 3u) != 0u)
		return fail(fmt::format("unexpected layout: stride {}, target dwords at +{}/+{}", stride,
		                        site.table_dword_offset[0], site.table_dword_offset[1]));
	for (size_t i = 0; i < 4u; ++i) {
		if (!IR::ValidateRuntimeValue(plan, resource->Arg(i), IR::RuntimeValueType::Integer))
			return fail(fmt::format("table descriptor dword {} is not known before the dispatch", i));
		site.table_descriptor[i] = resource->Arg(i);
	}
	// The registers after the target pair often carry the rest of the entry (a data pointer for
	// the function). They stay as loaded: each function is linked once, and resource tracking
	// plans descriptors read through that pointer as pointer-selected candidates, so changes to
	// the entries' data neither relink nor recompile. (Per-entry constants, table_data, made
	// every new material mix a new program.)
	static_cast<void>(read_register);
	static_cast<void>(target_reg);
	site.table_data.clear();
	site.table        = true;
	site.table_stride = stride;
	return true;
}

// KYTY_SPLIT_GROUP=N links N consecutive functions (by address) per pass: fewer passes, larger
// programs. A pass is named by its group's first function.
size_t SplitGroup() {
	static const size_t group = [] {
		const char* value = std::getenv("KYTY_SPLIT_GROUP");
		const auto  size  = value != nullptr ? std::strtoul(value, nullptr, 10) : 1ul;
		return static_cast<size_t>(std::clamp<unsigned long>(size, 1ul, 64ul));
	}();
	return group;
}

// Whether call site i still has the table entries it was linked with. A split pass after the
// first links only its own function (the other targets' lanes die), so only that function's
// rows matter once it is linked; its code is compared separately.
bool SameLinkedEntries(const ShaderSource& source, const ShaderSource::Linked& linked, size_t i) {
	const auto& now    = source.calls[i].table_entries;
	const auto& then   = linked.table_entries[i];
	const auto  target = source.split_target;
	if (!source.calls[i].table || target == UINT64_MAX || target == 0u || SplitGroup() != 1u ||
	    std::ranges::find(linked.functions, target, &ShaderSource::Linked::Function::address) == linked.functions.end())
		return now == then;
	const auto own = [&](const ShaderSource::Call::TableEntry& entry) { return entry.address == target; };
	if (now == then) return true; // the same list, or equal ones
	return std::ranges::equal(now.Get() | std::views::filter(own), then.Get() | std::views::filter(own));
}

} // namespace

void PrepareCallTargets(ShaderSource& source, const CompileOptions& options) {
	using namespace IR;
	EXIT_NOT_IMPLEMENTED(options.stage != ShaderType::Compute);
	source.wave_size = options.wave_size;
	source.stage     = options.stage;
	for (uint32_t i = 0; i < source.decoded.instructions.size(); ++i) {
		if (source.decoded.instructions[i].opcode != Decoder::Opcode::S_SWAPPC_B64) continue;
		source.calls.push_back({.instruction = i});
	}
	const auto graph = CFG::BuildGraph(source.decoded);
	Program query;
	query.stage = options.stage;
	query.user_data_base = options.user_data_base;
	query.user_data_count = static_cast<uint32_t>(options.user_data.size());
	query.wave_size = options.wave_size;
	auto& block = *query.block_storage.emplace_back(std::make_unique<Block>());
	query.blocks.push_back(&block);
	struct Producer { bool ready = false; std::map<uint32_t, Value> values; };
	std::map<uint32_t, Producer> producers;
	std::function<Value(uint32_t, uint32_t)> Register;
	std::function<Value(uint32_t, Value)> Resolve = [&](uint32_t before, Value value) -> Value {
		value = value.Resolve();
		auto* inst = value.TryInstruction();
		if (inst == nullptr) return value;
		uint32_t code = UINT32_MAX;
		switch (inst->GetOpcode()) {
			case ValueOpcode::GetScalarRegister: code = static_cast<uint32_t>(inst->Arg(0).ScalarRegister()); break;
			case ValueOpcode::GetVccLo: code = 106u; break;
			case ValueOpcode::GetVccHi: code = 107u; break;
			default: break;
		}
		if (code != UINT32_MAX) {
			const auto result = Register(before, code);
			inst->ReplaceUsesWith(result);
			return result;
		}
		for (size_t i = 0; i < inst->NumArgs(); ++i) inst->SetArg(i, Resolve(before, inst->Arg(i)));
		return value;
	};
	Register = [&](uint32_t before, uint32_t code) -> Value {
		std::vector<uint32_t> crossed_calls;
		const auto definition = CFG::FindScalarDefinition(source.decoded, graph, before, code,
		                                                  source.wave_size, crossed_calls);
		// Several reaching definitions select the value on the GPU, so no SRT walk evaluates it.
		if (!definition) return Value(&block.AppendNewInst(ValueOpcode::UndefU32));
		const auto index = *definition;
		for (const auto crossed: crossed_calls) {
			std::ranges::find(source.calls, crossed, &ShaderSource::Call::instruction)->preserved_registers.set(code);
		}
		if (index == UINT32_MAX) {
			EXIT_IF(code < query.user_data_base || code - query.user_data_base >= query.user_data_count);
			return IREmitter(&block).GetUserData(static_cast<ScalarReg>(code));
		}
		auto [entry, inserted] = producers.try_emplace(index);
		auto& producer = entry->second;
		if (inserted) {
			Block translated;
			Frontend::Translator translator(query, &translated, 1u, Frontend::NoLaneSpills,
			    options.input_info.compute->float_mode);
			translator.TranslateInstruction(source.decoded.instructions[index]);
			for (const auto& inst: translated) {
				uint32_t destination = UINT32_MAX;
				Value value;
				switch (inst.GetOpcode()) {
					case ValueOpcode::SetScalarRegister:
						destination = static_cast<uint32_t>(inst.Arg(0).ScalarRegister()); value = inst.Arg(1); break;
					case ValueOpcode::SetVccLo: destination = 106u; value = inst.Arg(0); break;
					case ValueOpcode::SetVccHi: destination = 107u; value = inst.Arg(0); break;
					default: break;
				}
				if (destination != UINT32_MAX) producer.values.insert_or_assign(destination, value);
			}
			for (auto& [destination, value]: producer.values) value = Resolve(index, value);
			for (auto& inst: translated) inst.SetParent(&block);
			block.Instructions().splice(block.end(), translated.Instructions());
			producer.ready = true;
		}
		EXIT_IF(!producer.ready || !producer.values.contains(code));
		return producer.values.at(code).Resolve();
	};
	const auto keep = [&](Value value) {
		auto& root = query.value_storage.emplace_back(ValueOpcode::ReferenceU32);
		root.SetArg(0, value);
		return Value(&root);
	};
	for (auto& site: source.calls) {
		const auto& call = source.decoded.instructions[site.instruction];
		EXIT_NOT_IMPLEMENTED(call.src0.kind != Decoder::OperandKind::Sgpr ||
		                     call.dst.kind != Decoder::OperandKind::Sgpr ||
		                     call.src0.reg != call.dst.reg || call.dst.reg >= 105u);
		std::array<Value, 2> values;
		bool                 valid = true;
		for (uint32_t i = 0; i < 2u; ++i) {
			values[i] = Register(site.instruction, call.src0.reg + i);
			valid     = valid && ValidateRuntimeValue(query, values[i], RuntimeValueType::Integer);
		}
		if (valid) {
			for (uint32_t i = 0; i < 2u; ++i) site.target[i] = keep(values[i]);
			continue;
		}
		std::string table_reason;
		const auto read_register = [&](uint32_t reg) { return Register(site.instruction, reg); };
		if (RecognizeTableCall(query, values, read_register, call.src0.reg, site, table_reason)) {
			for (auto& dword: site.table_descriptor) dword = keep(dword);
			std::string data;
			for (const auto& [reg, offset]: site.table_data) data += fmt::format(" s{}=+{}", reg, offset);
			std::fprintf(stderr,
			             "[diag] table call: shader=0x%016llx pc=0x%08x entry stride %u, target dwords at +%u/+%u, "
			             "data registers:%s\n",
			             static_cast<unsigned long long>(options.shader_hash), call.pc, site.table_stride,
			             site.table_dword_offset[0], site.table_dword_offset[1], data.empty() ? " none" : data.c_str());
			std::fflush(stderr);
			continue;
		}
		const auto failed = ValidateRuntimeValue(query, values[0], RuntimeValueType::Integer) ? 1u : 0u;
		{
			std::string high_tree;
			DiagPrintValue(values[1], 1, high_tree);
			std::fprintf(stderr, "[diag] table call not recognized: %s\n[diag] high half (dword 1) value tree:\n%s",
			             table_reason.c_str(), high_tree.c_str());
		}
		DiagReportUnsupportedCall(source, options, site.instruction, failed, values[failed]);
		EXIT_IF(values[failed].Instruction()->GetOpcode() != ValueOpcode::ReadConstBuffer);
		source.unsupported_call_pc = call.pc;
		source.calls.clear();
		return;
	}
	RewriteToSsa(query.blocks);
	ConstantPropagationPass(query.blocks, query.wave_size);
	RemoveIdentities(query);
	EliminateDeadCode(query.blocks);
	for (auto& site: source.calls) {
		const auto roots = site.table ? std::span<Value>(site.table_descriptor) : std::span<Value>(site.target);
		for (auto& value: roots) value = value.Instruction()->Arg(0).Resolve();
	}
	query.value_storage.clear();
	for (auto& inst: block) {
		inst.SetParent(nullptr);
		if (inst.GetOpcode() == ValueOpcode::LoadAddressU32 || inst.GetOpcode() == ValueOpcode::ReadConstBuffer)
			inst.SetFlags(MemoryFlags {.index = inst.Flags<MemoryFlags>().index});
	}
	query.value_storage.splice(query.value_storage.end(), block.Instructions());
	source.call_targets = std::move(static_cast<ResourcePlan&>(query));
	std::vector<Value> targets;
	for (const auto& site: source.calls) {
		if (site.table) {
			targets.insert(targets.end(), site.table_descriptor.begin(), site.table_descriptor.end());
		} else {
			targets.insert(targets.end(), site.target.begin(), site.target.end());
		}
	}
	CompileSrtWalker(source.call_targets, targets);
}

namespace {
std::mutex                   g_unlinkable_mutex;
std::unordered_set<uint64_t> g_unlinkable_functions;
std::atomic<uint64_t>        g_unlinkable_generation {0};

// Run-time A/B switch: off while the file C:/Dev/kyty_linkversions_off exists (polled every 2 s).
bool LinkVersionsEnabled() {
	static std::atomic<bool>    enabled {true};
	static std::atomic<int64_t> next {0};
	const auto now = Common::CoarseNowNs();
	if (now >= next.load(std::memory_order_relaxed)) {
		next.store(now + 2'000'000'000ll, std::memory_order_relaxed);
		enabled.store(!std::filesystem::exists("C:/Dev/kyty_linkversions_off"), std::memory_order_relaxed);
	}
	return enabled.load(std::memory_order_relaxed);
}
} // namespace

void MarkFunctionUnlinkable(uint64_t address) {
	std::scoped_lock lock {g_unlinkable_mutex};
	if (g_unlinkable_functions.insert(address).second) g_unlinkable_generation++;
}

bool IsFunctionUnlinkable(uint64_t address) {
	std::scoped_lock lock {g_unlinkable_mutex};
	return !g_unlinkable_functions.empty() && g_unlinkable_functions.contains(address);
}

namespace {
std::atomic<uint64_t> g_split_fingerprint_address {0};
} // namespace

void SetSplitFingerprintAddress(uint64_t address) {
	g_split_fingerprint_address = address;
}

uint64_t SplitFingerprintAddress() {
	return g_split_fingerprint_address;
}

namespace {
std::atomic<bool> g_null_buffer_reads_zero {false};
} // namespace

void SetNullBufferReadsZero(bool value) {
	g_null_buffer_reads_zero = value;
}

bool EmptyScalarBufferKeepsLayout() {
	static const bool off = std::filesystem::exists("C:/Dev/kyty_emptykeep_off");
	return g_null_buffer_reads_zero && !off;
}

bool WriteTrackingEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_WRITE_TRACK");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

bool SplitFingerprintEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SPLIT_FINGERPRINT");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

namespace {
// [diag] Where a source refresh goes ("[diag] source refresh 2s"), per thread.
struct DiagRefresh {
	uint64_t calls = 0, table_reads = 0, table_shared = 0, unchanged = 0, relinks = 0,
	         relinks_pass0 = 0, code_reads = 0, code_words = 0, switched = 0;
	double   walk = 0, table_read = 0, table_parse = 0, table_copy = 0, check = 0, relink = 0;
	int64_t  last = 0;
};
thread_local DiagRefresh t_diag_refresh;
double DiagMs(std::chrono::steady_clock::time_point from) {
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}
struct DiagRefreshReport {
	~DiagRefreshReport() {
		auto& d = t_diag_refresh;
		const auto now = Common::CoarseNowNs();
		if (now - d.last < 2'000'000'000ll) return;
		if (d.last != 0 && d.calls != 0)
			std::fprintf(stderr,
			             "[diag] source refresh 2s: %llu calls: walk %.1f ms, table read %.1f ms in %llu (%llu shared), "
			             "parse %.1f, shared copy %.1f, "
			             "linked check %.1f (%llu unchanged, %llu earlier links reused), relink %.1f in %llu (%llu pass 0); code reads %llu (%llu KB)\n",
			             (unsigned long long)d.calls, d.walk, d.table_read, (unsigned long long)d.table_reads,
			             (unsigned long long)d.table_shared,
			             d.table_parse, d.table_copy, d.check, (unsigned long long)d.unchanged,
			             (unsigned long long)d.switched, d.relink,
			             (unsigned long long)d.relinks, (unsigned long long)d.relinks_pass0,
			             (unsigned long long)d.code_reads, (unsigned long long)(d.code_words * 4u / 1024u));
		d      = {};
		d.last = now;
	}
};
} // namespace

const Decoder::Program& RefreshShaderSource(ShaderSource& source, const IR::SrtRuntime& runtime) {
	EXIT_IF(source.unsupported_call_pc != UINT32_MAX);
	const DiagRefreshReport diag_report;
	auto&                   diag = t_diag_refresh;
	diag.calls++;
	auto  diag_at = std::chrono::steady_clock::now();
	auto& reads = source.reads;
	reads.clear();
	std::vector<uint32_t> flat;
	const bool walked = IR::WalkSrt(source.call_targets, runtime, flat, &reads);
	diag.walk += DiagMs(diag_at);
	const auto read_code = [&](uint64_t address, std::span<uint32_t> words) {
		if (runtime.read_specialization_memory == nullptr ||
		    !runtime.read_specialization_memory(runtime.userdata, address, words)) return false;
		reads.emplace_back(address, words.size_bytes());
		diag.code_reads++;
		diag.code_words += words.size();
		return true;
	};
	for (auto& site: source.calls) {
		const auto& call = source.decoded.instructions[site.instruction];
		if (site.table) {
			// Every entry of the function table is a candidate; the GPU picks one per wave.
			ShaderBufferResource table;
			for (uint32_t i = 0; i < 4u; ++i) {
				if (!walked || !IR::WalkedValue(source.call_targets, site.table_descriptor[i], table.fields[i]))
					EXIT("shader call at pc 0x%08x has an unavailable function table", call.pc);
			}
			// The whole table: rows past a smaller clamp would be unknown targets, whose lanes the
			// split passes kill (Wolverine's material table has 360000 rows, 5.76 MB).
			constexpr uint64_t MaxTableBytes = 16u * 1024u * 1024u;
			const auto         size          = std::min<uint64_t>(table.GetSize(), MaxTableBytes);
			const auto         entries       = size / site.table_stride;
			// The passes of one split dispatch read the same table: parse it once per dispatch.
			struct TableCache {
				uint64_t generation = 0, base = 0, bytes = 0;
				uint32_t stride = 0, low = 0, high = 0;
				ShaderSource::Call::TableEntryList entries;
			};
			thread_local TableCache table_cache;
			const auto bytes     = entries * site.table_stride;
			const bool shareable = runtime.call_table_generation != 0 && site.table_data.empty();
			if (shareable && table_cache.generation == runtime.call_table_generation &&
			    table_cache.base == table.Base48() && table_cache.bytes == bytes &&
			    table_cache.stride == site.table_stride && table_cache.low == site.table_dword_offset[0] &&
			    table_cache.high == site.table_dword_offset[1]) {
				if (bytes != 0u) reads.emplace_back(table.Base48(), bytes);
				const auto diag_copy = std::chrono::steady_clock::now();
				site.table_entries = table_cache.entries;
				site.address       = 0;
				diag.table_copy += DiagMs(diag_copy);
				diag.table_shared++;
				continue;
			}
			const auto diag_read = std::chrono::steady_clock::now();
			// Kept between calls: a fresh 5.76 MB vector per dispatch is a VirtualAlloc, 1400 page
			// faults and a VirtualFree each time. Every word is overwritten by the read below.
			thread_local std::vector<uint32_t> words;
			words.resize(entries * site.table_stride / sizeof(uint32_t));
			if (!words.empty() && !read_code(table.Base48(), words))
				EXIT("shader call at pc 0x%08x cannot read its function table at 0x%016llx",
				     call.pc, static_cast<unsigned long long>(table.Base48()));
			diag.table_read += DiagMs(diag_read);
			diag.table_reads++;
			const auto diag_parse = std::chrono::steady_clock::now();
			std::vector<ShaderSource::Call::TableEntry> parsed;
			// (high, low) of entries without data registers, in an open-addressed set: the table has
			// ~60,000 used rows for ~200 targets, and a node-based set cost a third of a ms per parse.
			// Keys are never 0 (rows with a null target are skipped); 4096 targets at most (below).
			constexpr size_t SeenSlots = size_t {1} << 14u;
			thread_local std::vector<uint64_t> seen;
			seen.assign(SeenSlots, 0u);
			const auto first_sight = [&](uint64_t key) {
				for (size_t slot = (key * 0x9E3779B97F4A7C15ull) >> 50u;; slot = (slot + 1u) & (SeenSlots - 1u)) {
					if (seen[slot] == key) return false;
					if (seen[slot] == 0u) {
						seen[slot] = key;
						return true;
					}
				}
			};
			uint64_t used_rows = 0, last_key = 0;
			for (uint64_t entry = 0; entry < entries; ++entry) {
				const auto first = entry * site.table_stride / sizeof(uint32_t);
				const auto low   = words[first + site.table_dword_offset[0] / sizeof(uint32_t)];
				const auto high  = words[first + site.table_dword_offset[1] / sizeof(uint32_t)];
				// SWAPPC ignores the target's low two bits.
				const auto address = ((uint64_t {high} << 32u) | low) & ~uint64_t {3};
				if (address == 0u) continue;
				++used_rows;
				if (site.table_data.empty()) {
					// Runs of rows share a target: only a change of target goes to the set.
					const auto key = (uint64_t {high} << 32u) | low;
					if (key == last_key) continue;
					last_key = key;
					if (first_sight(key)) {
						parsed.push_back({low, high, address, {}});
						if (parsed.size() > 4096u) break; // refused below
					}
					continue;
				}
				ShaderSource::Call::TableEntry candidate {low, high, address, {}};
				for (const auto& [reg, offset]: site.table_data)
					candidate.data.push_back(words[first + offset / sizeof(uint32_t)]);
				if (std::ranges::find(parsed, candidate) == parsed.end())
					parsed.push_back(candidate);
			}
			EXIT_NOT_IMPLEMENTED(parsed.size() > 4096u);
			{
				// [diag] The table's shape, whenever it changes.
				thread_local std::tuple<uint64_t, uint64_t, size_t> last_shape {};
				const std::tuple<uint64_t, uint64_t, size_t> shape {entries, used_rows, parsed.size()};
				if (shape != last_shape) {
					last_shape = shape;
					std::fprintf(stderr, "[diag] call table at 0x%016llx: %llu rows (%llu bytes of %llu), %llu used, %zu distinct targets\n",
					             static_cast<unsigned long long>(table.Base48()), static_cast<unsigned long long>(entries),
					             static_cast<unsigned long long>(size), static_cast<unsigned long long>(table.GetSize()),
					             static_cast<unsigned long long>(used_rows), parsed.size());
				}
			}
			// Row order does not matter to the chain; a stable order keeps the linked program
			// unchanged while only the table's rows or data move.
			std::ranges::sort(parsed, {}, [](const ShaderSource::Call::TableEntry& entry) {
				return std::pair {entry.address, entry.low};
			});
			site.table_entries = ShaderSource::Call::TableEntryList(std::move(parsed));
			if (shareable)
				table_cache = {runtime.call_table_generation, table.Base48(), bytes, site.table_stride,
				               site.table_dword_offset[0], site.table_dword_offset[1], site.table_entries};
			site.address = 0;
			diag.table_parse += DiagMs(diag_parse);
			continue;
		}
		uint32_t low = 0, high = 0;
		if (!walked || !IR::WalkedValue(source.call_targets, site.target[0], low) ||
		    !IR::WalkedValue(source.call_targets, site.target[1], high))
			EXIT("shader call at pc 0x%08x has an unavailable scalar target", call.pc);
		// SWAPPC reads the old aliased pair and ignores the target's low two bits.
		const auto address = ((uint64_t {high} << 32u) | low) & ~uint64_t {3};
		EXIT_IF(address == 0u);
		site.address = address;
	}
	const auto query_reads = reads.size();
	diag_at = std::chrono::steady_clock::now();
	struct DiagTail {
		DiagRefresh&                            diag;
		std::chrono::steady_clock::time_point& at;
		bool                                    relinking = false;
		~DiagTail() { (relinking ? diag.relink : diag.check) += DiagMs(at); }
	} diag_tail {diag, diag_at};
	// A link still holds when every call site resolves as it did and no linked function's code changed.
	const auto same_link = [&](ShaderSource::Linked& linked) {
		bool  unchanged = linked.table_entries.size() == source.calls.size() &&
		                 linked.call_addresses.size() == source.calls.size();
		for (size_t i = 0; unchanged && i < source.calls.size(); ++i) {
			unchanged = SameLinkedEntries(source, linked, i) && source.calls[i].address == linked.call_addresses[i];
		}
		for (size_t i = 0; unchanged && i < linked.functions.size(); ++i) {
			const auto& function  = linked.functions[i];
			if (IsFunctionUnlinkable(function.address)) {
				unchanged = false;
				break;
			}
			const auto  preceding = std::span(linked.functions).first(i);
			if (std::ranges::find(preceding, function.address, &ShaderSource::Linked::Function::address) !=
			    preceding.end())
				continue;
			const auto expected = std::span(linked.code).subspan(function.offset, function.size);
			linked.observed_function.resize(function.size);
			unchanged = read_code(function.address, linked.observed_function) &&
			            std::ranges::equal(expected, linked.observed_function);
		}
		if (!unchanged) reads.resize(query_reads);
		return unchanged;
	};
	if (source.linked) {
		if (same_link(*source.linked)) {
			diag.unchanged++;
			return source.linked->decoded;
		}
		// An earlier link whose entries are back takes the current one's place (and the reverse).
		const auto generation = g_unlinkable_generation.load();
		for (size_t i = 0; LinkVersionsEnabled() && i < source.other_links.size(); ++i) {
			auto& other = source.other_links[i];
			if (other.unlinkable_generation != generation || !same_link(other)) continue;
			std::swap(*source.linked, other);
			source.split_functions = source.linked->split_functions;
			++source.revision;
			diag.switched++;
			return source.linked->decoded;
		}
	}
	const auto link_generation = g_unlinkable_generation.load();
	diag.check += DiagMs(diag_at);
	diag_at             = std::chrono::steady_clock::now();
	diag_tail.relinking = true;
	diag.relinks++;
	diag.relinks_pass0 += source.split_target == 0u ? 1u : 0u;
	ShaderSource::Linked linked {.code = source.code, .decoded = source.decoded};
	const auto& last = source.decoded.instructions.back();
	EXIT_NOT_IMPLEMENTED(last.opcode != Decoder::Opcode::S_ENDPGM);
	// Keep the caller's data/footer at native offsets. Expand leaf CFGs per call site
	// before SSA, so return edges neither require a dispatcher nor merge resource roots.
	uint32_t function_pc = last.pc + last.word_count * sizeof(uint32_t);
	std::map<uint64_t, std::vector<Decoder::Instruction>> functions;
	// Decodes the leaf function at `address` up to its S_SETPC_B64, or returns why it cannot.
	uint32_t   decoded_words = 0; // Words the last try_decode_function read.
	const auto try_decode_function = [&](uint64_t address, std::vector<Decoder::Instruction>& function) -> std::string {
		constexpr uint32_t MaxFunctionWords = 1u << 20u;
		function.clear();
		decoded_words = 0;
		for (uint32_t index = 0;;) {
			std::array<uint32_t, Decoder::MaxInstructionRawWords> words {};
			if (index > MaxFunctionWords ||
			    address > UINT64_MAX - (uint64_t {index} + words.size()) * sizeof(uint32_t))
				return fmt::format("no S_SETPC_B64 within {} words", MaxFunctionWords);
			uint32_t count = 1;
			Decoder::Instruction inst;
			for (;;) {
				if (!read_code(address + uint64_t {index} * sizeof(uint32_t), std::span(words).first(count)))
					return fmt::format("cannot read code at +0x{:x}", index * sizeof(uint32_t));
				decoded_words = std::max(decoded_words, index + count);
				// A table entry may point to data: leave it out instead of failing to decode (here, or
				// at an instruction the decoder does not support).
				if (Decoder::GetInstructionFamily(words[0]) == Decoder::Family::Unknown)
					return fmt::format("no instruction at +0x{:x} (0x{:08x})", index * sizeof(uint32_t), words[0]);
				inst = {};
				Decoder::DecodeInstruction(words, 0u, inst);
				if (auto failure = Decoder::TakeDecodeFailure(); !failure.empty()) return failure;
				if (inst.word_count <= count) break;
				count = inst.word_count;
			}
			// Checked once all of the instruction's words are read.
			if (inst.opcode == Decoder::Opcode::UNSUPPORTED)
				return fmt::format("unsupported instruction at +0x{:x} (0x{:08x})", index * sizeof(uint32_t),
				                   words[0]);
			inst.pc = index * sizeof(uint32_t);
			if (Decoder::IsDirectBranch(inst.opcode)) inst.branch_target += inst.pc;
			index += inst.word_count;
			if (inst.opcode == Decoder::Opcode::S_SWAPPC_B64 || inst.opcode == Decoder::Opcode::S_ENDPGM) {
				// [diag] The code of the first functions left out this way, to see how they end.
				static std::atomic<uint32_t> diag_dumps {0};
				if (diag_dumps.fetch_add(1) < 4u) {
					std::error_code ec;
					std::filesystem::create_directories("_diag", ec);
					if (auto* file = std::fopen(fmt::format("_diag/leftout_{:x}.txt", address).c_str(), "w")) {
						for (const auto& decoded: function)
							std::fprintf(file, "%08x: %s%s\n", decoded.pc, Decoder::InstructionToString(decoded).c_str(),
							             Decoder::IsDirectBranch(decoded.opcode)
							                 ? fmt::format("  -> {:08x}", decoded.branch_target).c_str() : "");
						std::fprintf(file, "%08x: %s  <- stop\n", inst.pc, Decoder::InstructionToString(inst).c_str());
						std::fclose(file);
					}
				}
				return fmt::format("{} at +0x{:x} before the return", Decoder::InstructionToString(inst), inst.pc);
			}
			// S_GETPC_B64 is linked as a constant load of the function's real address (below).
			if (inst.opcode == Decoder::Opcode::S_GETPC_B64 &&
			    (inst.dst.kind != Decoder::OperandKind::Sgpr || inst.dst.reg + 1u >= 105u))
				return fmt::format("{} at +0x{:x} writes a special register", Decoder::InstructionToString(inst),
				                   inst.pc);
			function.push_back(inst);
			if (inst.opcode == Decoder::Opcode::S_SETPC_B64) return {};
		}
	};
	const auto decode_function = [&](uint64_t address, const Decoder::Instruction& call)
	    -> const std::vector<Decoder::Instruction>& {
		auto [entry, inserted] = functions.try_emplace(address);
		auto& function = entry->second;
		if (!inserted) return function;
		if (const auto error = try_decode_function(address, function); !error.empty())
			EXIT("shader call at pc 0x%08x cannot link leaf code at 0x%016llx: %s", call.pc,
			     static_cast<unsigned long long>(address), error.c_str());
		return function;
	};
	// Checks that the function at `address` can be linked at `site`, without exiting.
	const auto check_function = [&](const ShaderSource::Call& site, const Decoder::Instruction& call,
	                                uint64_t address) -> std::string {
		std::vector<Decoder::Instruction> function;
		if (auto error = try_decode_function(address, function); !error.empty()) return error;
		const uint32_t function_size = function.back().pc + function.back().word_count * sizeof(uint32_t);
		for (const auto& inst: function) {
			// Stale table rows can point into other shaders' code: a compute function never exports
			// or interpolates.
			if (source.stage == ShaderType::Compute &&
			    (inst.family == Decoder::Family::EXP || inst.family == Decoder::Family::VINTRP))
				return fmt::format("{} at +0x{:x} cannot run in a compute shader",
				                   Decoder::InstructionToString(inst), inst.pc);
			if (CFG::MayWriteScalarRegister(inst, call.dst.reg, source.wave_size) ||
			    CFG::MayWriteScalarRegister(inst, call.dst.reg + 1u, source.wave_size))
				return fmt::format("writes the target registers at +0x{:x}", inst.pc);
			for (uint32_t code = 0; code < site.preserved_registers.size(); ++code) {
				if (site.preserved_registers[code] && CFG::MayWriteScalarRegister(inst, code, source.wave_size))
					return fmt::format("clobbers scalar target dependency s{} at +0x{:x}", code, inst.pc);
			}
			if (inst.opcode == Decoder::Opcode::S_SETPC_B64 &&
			    (inst.src0.kind != Decoder::OperandKind::Sgpr || inst.src0.reg != call.dst.reg))
				return "returns through other registers";
			if (Decoder::IsDirectBranch(inst.opcode) && inst.branch_target >= function_size)
				return fmt::format("branches outside itself at +0x{:x}", inst.pc);
		}
		functions.try_emplace(address, std::move(function));
		return {};
	};
	// Appends one synthesized instruction (encoded words) and returns its index.
	const auto append_synthetic = [&](std::span<const uint32_t> words, Decoder::Opcode expected,
	                                  uint32_t branch_target) {
		Decoder::Instruction inst;
		Decoder::DecodeInstruction(words, 0u, inst);
		EXIT_IF(inst.opcode != expected || inst.word_count != words.size());
		inst.pc            = function_pc;
		inst.branch_target = branch_target;
		linked.code.insert(linked.code.end(), words.begin(), words.end());
		linked.decoded.instructions.push_back(inst);
		function_pc += inst.word_count * sizeof(uint32_t);
		return linked.decoded.instructions.size() - 1u;
	};
	// Appends a private copy of the function at `address`, returning to after `call`.
	const auto append_function = [&](const ShaderSource::Call& site, const Decoder::Instruction& call,
	                                 uint64_t address) {
		const auto& function = decode_function(address, call);
		const uint32_t function_size = function.back().pc + function.back().word_count * sizeof(uint32_t);
		EXIT_IF(function_pc > UINT32_MAX - function_size);
		const auto function_offset = static_cast<uint32_t>(linked.code.size());
		const auto start           = function_pc;
		// Each S_GETPC_B64 becomes a same-size branch to a trampoline that loads the function's
		// real guest address (pc-relative data is read from there) and branches back. The raw
		// code keeps the original word, so change detection still compares guest code.
		struct GetPc {
			size_t   branch;      // Decoded index of the replacing S_BRANCH.
			uint32_t reg;         // Destination pair's low register.
			uint64_t value;       // Guest address of the following instruction.
			uint32_t return_pc;   // Linked pc of the following instruction.
		};
		std::vector<GetPc> getpcs;
		for (auto inst: function) {
			if (inst.opcode == Decoder::Opcode::S_GETPC_B64) {
				const auto next = inst.pc + inst.word_count * sizeof(uint32_t);
				getpcs.push_back({linked.decoded.instructions.size(), inst.dst.reg, address + next,
				                  static_cast<uint32_t>(function_pc + next)});
				linked.code.insert(linked.code.end(), inst.raw, inst.raw + inst.word_count);
				inst.opcode        = Decoder::Opcode::S_BRANCH;
				inst.branch_target = 0u; // Patched to the trampoline below.
				inst.pc += function_pc;
				linked.decoded.instructions.push_back(std::move(inst));
				continue;
			}
			EXIT_IF(CFG::MayWriteScalarRegister(inst, call.dst.reg, source.wave_size) ||
			        CFG::MayWriteScalarRegister(inst, call.dst.reg + 1u, source.wave_size));
			for (uint32_t code = 0; code < site.preserved_registers.size(); ++code) {
				if (site.preserved_registers[code] &&
				    CFG::MayWriteScalarRegister(inst, code, source.wave_size))
					EXIT("shader call at pc 0x%08x clobbers scalar target dependency s%u", call.pc, code);
			}
			linked.code.insert(linked.code.end(), inst.raw, inst.raw + inst.word_count);
			if (inst.opcode == Decoder::Opcode::S_SETPC_B64) {
				EXIT_NOT_IMPLEMENTED(inst.src0.kind != Decoder::OperandKind::Sgpr || inst.src0.reg != call.dst.reg);
				inst.opcode = Decoder::Opcode::S_BRANCH;
				inst.branch_target = call.pc + call.word_count * sizeof(uint32_t);
			} else if (Decoder::IsDirectBranch(inst.opcode)) {
				EXIT_IF(inst.branch_target >= function_size);
				inst.branch_target += function_pc;
			}
			inst.pc += function_pc;
			linked.decoded.instructions.push_back(std::move(inst));
		}
		linked.functions.push_back({function_offset, function_size / 4u, address});
		function_pc += function_size;
		for (const auto& getpc: getpcs) {
			constexpr uint32_t MovB32Literal = 0xBE8003FFu; // S_MOV_B32 sN (bits 16-22), literal
			constexpr uint32_t Branch        = 0xBF820000u;
			linked.decoded.instructions[getpc.branch].branch_target = function_pc;
			const std::array<uint32_t, 2> low {MovB32Literal | (getpc.reg << 16u), static_cast<uint32_t>(getpc.value)};
			const std::array<uint32_t, 2> high {MovB32Literal | ((getpc.reg + 1u) << 16u),
			                                    static_cast<uint32_t>(getpc.value >> 32u)};
			const std::array<uint32_t, 1> back {Branch};
			append_synthetic(low, Decoder::Opcode::S_MOV_B32, UINT32_MAX);
			append_synthetic(high, Decoder::Opcode::S_MOV_B32, UINT32_MAX);
			append_synthetic(back, Decoder::Opcode::S_BRANCH, getpc.return_pc);
		}
		return start;
	};
	linked.table_entries.resize(source.calls.size());
	linked.call_addresses.resize(source.calls.size());
	for (size_t i = 0; i < source.calls.size(); ++i) {
		const auto& site = source.calls[i];
		const auto  call = source.decoded.instructions[site.instruction];
		linked.call_addresses[i] = site.address;
		if (!site.table) {
			const auto start = append_function(site, call, site.address);
			linked.decoded.instructions[site.instruction].branch_target = start;
			continue;
		}
		// Table call: the call becomes a branch into a compare chain on the loaded entry
		// (s[n:n+1] and the data registers still hold it there). Each matching entry sets its
		// data registers to constants and runs a copy of the original SWAPPC into its own linked
		// function; no match skips the call, as an unknown target cannot run.
		linked.table_entries[i] = site.table_entries;
		const auto return_pc     = call.pc + call.word_count * sizeof(uint32_t);
		const auto low_reg       = call.src0.reg;
		auto&      redirected    = linked.decoded.instructions[site.instruction];
		redirected.opcode        = Decoder::Opcode::S_BRANCH;
		redirected.branch_target = function_pc;
		constexpr uint32_t CmpEqU32Literal = 0xBF06FF00u; // S_CMP_EQ_U32 sN, literal
		constexpr uint32_t MovB32Literal   = 0xBE8003FFu; // S_MOV_B32 sN (bits 16-22), literal
		constexpr uint32_t CbranchScc0     = 0xBF840000u;
		constexpr uint32_t Branch          = 0xBF820000u;
		// Entries whose code is not a linkable leaf function (a table still being filled, or
		// data that is not code) are left out; the chain then skips the call for them.
		std::vector<size_t> usable;
		// Checks are kept across dispatches: a pass 0 relinks whenever the table changes, and
		// checking every entry again (decoding each function through guest memory) cost tens of
		// ms per dispatch. A result is reused while the code it decoded is unchanged: within one
		// dispatch without reading it, after that by reading those words again.
		struct CheckKey {
			uint64_t address, site;
			bool     operator==(const CheckKey&) const = default;
		};
		struct CheckKeyHash {
			size_t operator()(const CheckKey& key) const {
				return std::hash<uint64_t> {}(key.address * 0x9E3779B97F4A7C15ull ^ key.site);
			}
		};
		struct CheckResult {
			std::vector<uint32_t> code;
			std::string           error;
			uint64_t              generation = 0;
		};
		thread_local std::unordered_map<CheckKey, CheckResult, CheckKeyHash> check_cache;
		if (check_cache.size() > 16384u) check_cache.clear();
		uint64_t site_key = (uint64_t {call.pc} << 32u) ^ (uint64_t {call.dst.reg} << 24u) ^
		                    (uint64_t {source.wave_size} << 16u) ^ static_cast<uint64_t>(source.stage);
		for (uint32_t code = 0; code < site.preserved_registers.size(); ++code) {
			if (site.preserved_registers[code]) site_key ^= 0x9E3779B97F4A7C15ull * (code + 1u);
		}
		for (size_t e = 0; e < site.table_entries.size(); ++e) {
			const auto address = site.table_entries[e].address;
			const auto generation = runtime.call_table_generation;
			auto&      cached     = check_cache[CheckKey {address, site_key}];
			bool       valid      = !cached.code.empty() && generation != 0 && cached.generation == generation;
			if (!valid && !cached.code.empty()) {
				std::vector<uint32_t> current(cached.code.size());
				valid = read_code(address, current) && current == cached.code;
			}
			const bool computed = !valid;
			if (computed) {
				cached.error = check_function(site, call, address);
				cached.code.assign(decoded_words, 0u);
				if (decoded_words == 0u || !read_code(address, cached.code)) cached.code.clear();
			}
			cached.generation  = generation;
			const auto& error  = IsFunctionUnlinkable(address) ? std::string("resource tracking failed for it")
			                                                   : cached.error;
			if (error.empty()) {
				usable.push_back(e);
				continue;
			}
			if (computed)
				std::fprintf(stderr, "[diag] table call at pc 0x%08x: entry %zu target 0x%016llx left out: %s\n", call.pc,
				             e, static_cast<unsigned long long>(site.table_entries[e].address), error.c_str());
		}
		// [diag] KYTY_DIAG_TABLE_FUNCTIONS=N links only the first N distinct functions (by address);
		// calls to the others are skipped. Measures how the driver's compile time grows with N.
		// Split source: this pass links only its own function and kills the lanes of every other
		// target. Pass 0 links the first function and also keeps lanes whose target cannot be
		// linked (a pass without any function leaves values the caller reads after the call
		// without a source); split_functions lists the targets of the passes after it.
		std::vector<size_t> kept_alive;          // entries whose lanes skip the call and stay alive
		bool                kill_others = false; // the chain's no-match path kills
		if (source.split_target != UINT64_MAX) {
			EXIT_NOT_IMPLEMENTED(std::ranges::count_if(source.calls, &ShaderSource::Call::table) != 1);
			const size_t group = SplitGroup();
			std::vector<uint64_t> functions;
			for (const auto e: usable) functions.push_back(site.table_entries[e].address);
			std::ranges::sort(functions);
			functions.erase(std::ranges::unique(functions).begin(), functions.end());
			size_t first = functions.size();
			if (source.split_target == 0u) {
				// Unlinkable entries (whole shaders ending in S_ENDPGM, or not code) end the wave
				// on hardware, so their lanes die like unmatched ones. Keeping them alive compared
				// against their addresses as literals, which change between runs, so pass 0 never
				// reached the driver cache; without them it equals its function's own pass.
				// KYTY_SPLIT_KEEP_UNLINKABLE=1 restores the old behavior.
				static const bool keep_unlinkable = [] {
					const char* value = std::getenv("KYTY_SPLIT_KEEP_UNLINKABLE");
					return value != nullptr && value[0] == '1';
				}();
				for (size_t e = 0; keep_unlinkable && e < site.table_entries.size(); ++e)
					if (std::ranges::find(usable, e) == usable.end()) kept_alive.push_back(e);
				first = 0;
				source.split_functions.clear();
				for (size_t i = group; i < functions.size(); i += group) source.split_functions.push_back(functions[i]);
			} else if (const auto found = std::ranges::find(functions, source.split_target); found != functions.end()) {
				first = static_cast<size_t>(found - functions.begin());
			}
			const auto linked_targets =
			    std::span(functions).subspan(first, std::min(group, functions.size() - first));
			std::erase_if(usable, [&](size_t e) {
				return std::ranges::find(linked_targets, site.table_entries[e].address) == linked_targets.end();
			});
			kill_others = true;
		}
		// With KYTY_DIAG_LANE_KILL=1 the left-out entries kill their lanes instead (one pass of a
		// split dispatch): those lanes then store nothing.
		std::vector<size_t> killed;
		if (const char* limit_text = std::getenv("KYTY_DIAG_TABLE_FUNCTIONS"); limit_text != nullptr) {
			const auto        limit = static_cast<size_t>(std::strtoul(limit_text, nullptr, 10));
			const char*       kill_text = std::getenv("KYTY_DIAG_LANE_KILL");
			const bool        kill      = kill_text != nullptr && kill_text[0] == '1';
			std::vector<uint64_t> kept;
			std::erase_if(usable, [&](size_t e) {
				const auto address = site.table_entries[e].address;
				if (std::ranges::find(kept, address) != kept.end()) return false;
				if (kept.size() >= limit) {
					if (kill) killed.push_back(e);
					return true;
				}
				kept.push_back(address);
				return false;
			});
			std::fprintf(stderr, "[diag] table call at pc 0x%08x: KYTY_DIAG_TABLE_FUNCTIONS=%zu keeps %zu functions\n",
			             call.pc, limit, kept.size());
		}
		// In split passes the target tests read their address words from link constants.
		const auto link_compare = [&](size_t instruction, uint32_t value) {
			if (source.split_target == UINT64_MAX) return;
			const auto found = std::ranges::find(linked.link_constants, value);
			const auto index = static_cast<uint32_t>(found - linked.link_constants.begin());
			if (found == linked.link_constants.end()) linked.link_constants.push_back(value);
			linked.decoded.link_operands.push_back({linked.decoded.instructions[instruction].pc, index});
		};
		std::vector<std::pair<size_t, size_t>> case_branches; // chain branch index, entry index
		std::vector<size_t>                    next_entry;    // branches to the following entry's tests
		uint32_t fingerprint_pc  = UINT32_MAX; // the chain's first target test (low word)
		uint32_t fingerprint_low = UINT32_MAX; // its link constant
		for (const auto e: usable) {
			const auto& entry = site.table_entries[e];
			for (const auto index: next_entry) linked.decoded.instructions[index].branch_target = function_pc;
			next_entry.clear();
			std::vector<std::pair<uint32_t, uint32_t>> tests {{low_reg, entry.low}, {low_reg + 1u, entry.high}};
			for (size_t d = 0; d < site.table_data.size(); ++d) tests.emplace_back(site.table_data[d].first, entry.data[d]);
			for (size_t t = 0; t < tests.size(); ++t) {
				const auto [reg, value] = tests[t];
				const std::array<uint32_t, 2> compare {CmpEqU32Literal | reg, value};
				const std::array<uint32_t, 1> mismatch {CbranchScc0};
				const auto compare_index = append_synthetic(compare, Decoder::Opcode::S_CMP_EQ_U32, UINT32_MAX);
				if (t < 2u) link_compare(compare_index, value);
				if (t == 0u && fingerprint_pc == UINT32_MAX && source.split_target != UINT64_MAX) {
					fingerprint_pc  = linked.decoded.instructions[compare_index].pc;
					fingerprint_low = linked.decoded.link_operands.back().index;
				}
				next_entry.push_back(append_synthetic(mismatch, Decoder::Opcode::S_CBRANCH_SCC0, 0u));
			}
			const std::array<uint32_t, 1> take {Branch};
			case_branches.emplace_back(append_synthetic(take, Decoder::Opcode::S_BRANCH, 0u), e);
		}
		std::vector<size_t> kill_branches; // chain branches into the kill block
		for (const auto e: killed) {
			const auto& entry = site.table_entries[e];
			for (const auto index: next_entry) linked.decoded.instructions[index].branch_target = function_pc;
			next_entry.clear();
			const std::array<std::pair<uint32_t, uint32_t>, 2> tests {{{low_reg, entry.low}, {low_reg + 1u, entry.high}}};
			for (const auto& [reg, value]: tests) {
				const std::array<uint32_t, 2> compare {CmpEqU32Literal | reg, value};
				const std::array<uint32_t, 1> mismatch {CbranchScc0};
				append_synthetic(compare, Decoder::Opcode::S_CMP_EQ_U32, UINT32_MAX);
				next_entry.push_back(append_synthetic(mismatch, Decoder::Opcode::S_CBRANCH_SCC0, 0u));
			}
			const std::array<uint32_t, 1> take {Branch};
			kill_branches.push_back(append_synthetic(take, Decoder::Opcode::S_BRANCH, 0u));
		}
		for (const auto e: kept_alive) {
			const auto& entry = site.table_entries[e];
			for (const auto index: next_entry) linked.decoded.instructions[index].branch_target = function_pc;
			next_entry.clear();
			const std::array<std::pair<uint32_t, uint32_t>, 2> tests {{{low_reg, entry.low}, {low_reg + 1u, entry.high}}};
			for (const auto& [reg, value]: tests) {
				const std::array<uint32_t, 2> compare {CmpEqU32Literal | reg, value};
				const std::array<uint32_t, 1> mismatch {CbranchScc0};
				// Literal: the unlinkable entries could need more link constants than push data holds.
				append_synthetic(compare, Decoder::Opcode::S_CMP_EQ_U32, UINT32_MAX);
				next_entry.push_back(append_synthetic(mismatch, Decoder::Opcode::S_CBRANCH_SCC0, 0u));
			}
			const std::array<uint32_t, 1> skip {Branch};
			append_synthetic(skip, Decoder::Opcode::S_BRANCH, return_pc);
		}
		for (const auto index: next_entry) linked.decoded.instructions[index].branch_target = function_pc;
		const std::array<uint32_t, 1> fallthrough {Branch};
		const auto fallthrough_index = append_synthetic(fallthrough, Decoder::Opcode::S_BRANCH, return_pc);
		if (kill_others) kill_branches.push_back(fallthrough_index);
		if (!kill_branches.empty()) {
			// Kill block: clear the active lanes' alive flag (the translator moves this VGPR to
			// its own), drop them from EXEC at once, and return.
			constexpr uint32_t VMovB32Zero = 0x7FFE0280u; // V_MOV_B32 v255, 0
			constexpr uint32_t SMovB64Exec = 0xBEFE047Eu; // S_MOV_B64 exec, exec
			for (const auto index: kill_branches) linked.decoded.instructions[index].branch_target = function_pc;
			linked.decoded.lane_kill_pcs.push_back(function_pc);
			const std::array<uint32_t, 1> clear {VMovB32Zero};
			const std::array<uint32_t, 1> mask {SMovB64Exec};
			const std::array<uint32_t, 1> back {Branch};
			append_synthetic(clear, Decoder::Opcode::V_MOV_B32, UINT32_MAX);
			append_synthetic(mask, Decoder::Opcode::S_MOV_B64, UINT32_MAX);
			append_synthetic(back, Decoder::Opcode::S_BRANCH, return_pc);
		}
		std::vector<uint32_t> case_pcs(site.table_entries.size());
		for (const auto e: usable) {
			const auto& entry = site.table_entries[e];
			case_pcs[e]       = function_pc;
			for (size_t d = 0; d < site.table_data.size(); ++d) {
				const std::array<uint32_t, 2> set {MovB32Literal | (site.table_data[d].first << 16u), entry.data[d]};
				append_synthetic(set, Decoder::Opcode::S_MOV_B32, UINT32_MAX);
			}
			auto stub = call;
			stub.pc   = function_pc;
			// The function's S_SETPC is already a direct branch back, so the stub writes no
			// return address: inside the caller's waterfall loop that value would survive as a
			// loop-carried phi and leak the native shader base. s[n:n+1] keeps the target.
			stub.dst.kind = Decoder::OperandKind::Null;
			linked.code.insert(linked.code.end(), stub.raw, stub.raw + stub.word_count);
			function_pc += stub.word_count * sizeof(uint32_t);
			const auto stub_index = linked.decoded.instructions.size();
			linked.decoded.instructions.push_back(stub);
			const auto function_start = append_function(site, call, entry.address);
			linked.decoded.instructions[stub_index].branch_target = function_start;
			// Resource tracking selects table rows by this function's address.
			linked.decoded.linked_functions.push_back(
			    {.begin_pc      = function_start,
			     .end_pc        = function_start + linked.functions.back().size * static_cast<uint32_t>(sizeof(uint32_t)),
			     .address       = entry.address,
			     .target_offset = site.table_dword_offset[0],
			     .table_stride  = site.table_stride});
		}
		for (const auto& [index, entry]: case_branches)
			linked.decoded.instructions[index].branch_target = case_pcs[entry];
		// Split passes: pass 0 records each workgroup's call targets, later passes skip workgroups
		// without their own. The buffer address follows as two link constants, set per dispatch.
		{
			static std::atomic<uint32_t> diag_fp {0};
			if (source.split_target != UINT64_MAX && diag_fp.fetch_add(1) < 8u)
				std::fprintf(stderr, "[diag] fingerprint link: split target 0x%llx, first test pc 0x%x, enabled %d, usable %zu\n",
				             static_cast<unsigned long long>(source.split_target), fingerprint_pc,
				             SplitFingerprintEnabled() ? 1 : 0, usable.size());
		}
		if (fingerprint_pc != UINT32_MAX && SplitFingerprintEnabled()) {
			linked.decoded.split_fingerprint         = source.split_target == 0u ? 1u : 2u;
			linked.decoded.split_fingerprint_pc      = fingerprint_pc;
			linked.decoded.split_fingerprint_target  = fingerprint_low;
			linked.decoded.split_fingerprint_address = static_cast<uint32_t>(linked.link_constants.size());
			linked.link_constants.push_back(0u);
			linked.link_constants.push_back(0u);
		}
		std::fprintf(stderr,
		             "[diag] table call at pc 0x%08x linked %zu of %zu entries (%zu data registers each), %zu kill, split target 0x%llx\n",
		             call.pc, usable.size(), site.table_entries.size(), site.table_data.size(), killed.size(),
		             static_cast<unsigned long long>(source.split_target));
		std::fflush(stderr);
	}
	reads.resize(query_reads);
	for (size_t i = 0; i < linked.functions.size(); ++i) {
		const auto& function  = linked.functions[i];
		const auto  preceding = std::span(linked.functions).first(i);
		if (std::ranges::find(preceding, function.address, &ShaderSource::Linked::Function::address) ==
		    preceding.end())
			reads.emplace_back(function.address, function.size * sizeof(uint32_t));
	}
	linked.decoded.code = linked.code;
	linked.decoded.link_constant_count = static_cast<uint32_t>(linked.link_constants.size());
	static std::atomic<uint32_t> diag_dumps {0};
	if (std::ranges::any_of(source.calls, &ShaderSource::Call::table) && diag_dumps.fetch_add(1) < 24u) {
		// [diag] The linked program (caller, compare chain, cases and function copies), so a
		// failure at a pc past the caller's end can be traced to its instruction.
		std::error_code ec;
		std::filesystem::create_directories("_diag", ec);
		const auto path = fmt::format("_diag/linked_{:08x}_{}_{:x}.txt",
		                              source.decoded.instructions[source.calls.front().instruction].pc,
		                              source.code.size(), source.split_target);
		if (auto* file = std::fopen(path.c_str(), "w")) {
			for (const auto& inst: linked.decoded.instructions) {
				std::fprintf(file, "%08x: %s%s\n", inst.pc, Decoder::InstructionToString(inst).c_str(),
				             inst.branch_target != UINT32_MAX && inst.branch_target != 0u
				                 ? fmt::format("  -> {:08x}", inst.branch_target).c_str()
				                 : "");
			}
			std::fclose(file);
			std::fprintf(stderr, "[diag] linked disassembly written to %s\n", path.c_str());
		}
	}
	linked.observed_function.resize(
	    linked.functions.empty()
	        ? 0u
	        : std::ranges::max_element(linked.functions, {}, &ShaderSource::Linked::Function::size)->size);

	linked.split_functions       = source.split_functions;
	linked.unlinkable_generation = link_generation;
	if (source.linked && LinkVersionsEnabled()) {
		constexpr size_t MaxOtherLinks = 3;
		if (source.other_links.size() >= MaxOtherLinks) source.other_links.pop_back();
		source.other_links.insert(source.other_links.begin(), std::move(*source.linked));
	}
	source.linked = std::move(linked);
	++source.revision;
	return source.linked->decoded;
}

} // namespace Libs::Graphics::ShaderRecompiler
