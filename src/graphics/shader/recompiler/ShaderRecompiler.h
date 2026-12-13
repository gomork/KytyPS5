#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_

#include "common/common.h"
#include "common/stringUtils.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/frontend/decode/ShaderDecoder.h"
#include "graphics/shader/shader.h"

#include <array>
#include <bitset>
#include <optional>
#include <span>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler {

struct CompileOptions {
	ShaderType                  stage           = ShaderType::Compute;
	uint32_t                    wave_size       = 64;
	uint32_t                    user_data_base  = 0;
	uint64_t                    shader_hash     = 0;
	bool                        dump_ir                    = true;
	bool                        emit_debug_info            = false;
	const Spirv::Profile*       profile                    = &Spirv::DefaultProfile;
	std::span<const uint32_t>   user_data;
	std::span<const uint32_t>   back_code;
	ShaderStageInputInfo        input_info;
};

struct TranslateResult {
	IR::Program program;
	std::string decoded_dump;
	std::string cfg_dump;
};

struct CompileResult {
	std::vector<uint32_t>  spirv;
	std::string            decoded_dump;
	std::string            ir_dump;
	IR::Program            program;
};

// Decoded source and typed scalar call queries are retained once per cache source.
struct ShaderSource {
	struct Call {
		// One target dword pair read from a CPU-reachable table at a GPU-chosen entry
		// (target = table[id * stride + dword_offset]): every entry is a candidate.
		struct TableEntry {
			uint32_t              low;
			uint32_t              high;
			uint64_t              address;
			std::vector<uint32_t> data; // Values of table_data registers for this entry.
			bool                  operator==(const TableEntry& other) const = default;
		};
		uint32_t instruction;
		std::array<IR::Value, 2> target;
		std::bitset<128> preserved_registers;
		uint64_t address = 0;
		bool                     table = false;
		std::array<IR::Value, 4> table_descriptor;
		uint32_t                 table_stride = 0;
		std::array<uint32_t, 2>  table_dword_offset {};
		// Other registers loaded from the same entry (scalar register, byte offset in the entry),
		// such as a data pointer passed to the function; each case sets them to its entry's values.
		std::vector<std::pair<uint32_t, uint32_t>> table_data;
		std::vector<TableEntry>  table_entries;
	};
	struct Linked {
		struct Function { uint32_t offset; uint32_t size; uint64_t address = 0; };
		std::vector<uint32_t> code;
		Decoder::Program decoded;
		std::vector<Function> functions;
		std::vector<uint32_t> observed_function;
		// Per call site, the table entries the link used (empty for single-target calls).
		std::vector<std::vector<Call::TableEntry>> table_entries;
		// Per call site, the single target the link used (0 for table calls).
		std::vector<uint64_t> call_addresses;
		// Values of decoded.link_operands' link constants, passed as extra user data.
		std::vector<uint32_t> link_constants;
	};
	std::vector<uint32_t> code;
	Decoder::Program decoded;
	IR::ResourcePlan call_targets;
	std::vector<Call> calls;
	uint32_t unsupported_call_pc = UINT32_MAX;
	uint32_t wave_size = 64;
	ShaderType stage = ShaderType::Compute;
	std::optional<Linked> linked;
	uint64_t revision = 0;
	std::vector<std::pair<uint64_t, uint64_t>> reads;
	// Split table calls: the dispatch runs once per group of linked functions (KYTY_SPLIT_GROUP
	// functions, consecutive by address), and lanes whose target belongs to another pass are
	// killed. UINT64_MAX links every function (no split); 0 is the first pass (the first group,
	// plus lanes whose target cannot be linked); otherwise the group starting at this function.
	uint64_t split_target = UINT64_MAX;
	// Filled when linking a split source: the first functions of the later passes' groups, sorted.
	std::vector<uint64_t> split_functions;
};

[[nodiscard]] const char* StageName(ShaderType stage);
[[nodiscard]] ShaderSource PrepareShaderSource(std::span<const uint32_t> code,
	                                           const CompileOptions& options);
const Decoder::Program& RefreshShaderSource(ShaderSource& source, const IR::SrtRuntime& runtime);

// [diag] KYTY_DIAG_MESH_COUNT: device address of four counters that mesh shaders add to from
// their epilogue (primitives, workgroups, workgroups without output, vertices); 0 disables it.
void     SetDiagMeshCounterAddress(uint64_t address);
uint64_t DiagMeshCounterAddress();
[[nodiscard]] TranslateResult TranslateProgram(const Decoder::Program& decoded,
	                                           const CompileOptions& options);

[[nodiscard]] TranslateResult TranslateProgram(std::span<const uint32_t> code,
                                               const CompileOptions& options);
[[nodiscard]] CompileResult CompileProgram(TranslateResult translated,
                                           const CompileOptions& options,
                                           const IR::ResourceSpecialization& specialization,
	                                       IR::PushData::Window push_data = {});

} // namespace Libs::Graphics::ShaderRecompiler

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_ */
