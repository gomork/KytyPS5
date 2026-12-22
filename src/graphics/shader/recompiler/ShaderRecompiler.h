#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_

#include <memory>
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
		// A parsed table's entries, immutable once made: the passes of one split dispatch read the same
		// call table and share one list (copying it into every pass's source cost ~35 us per pass).
		class TableEntryList {
		public:
			using List = std::vector<TableEntry>;
			TableEntryList() = default;
			explicit TableEntryList(List&& list): m_list(std::make_shared<const List>(std::move(list))) {}
			[[nodiscard]] const List& Get() const noexcept {
				static const List empty;
				return m_list != nullptr ? *m_list : empty;
			}
			[[nodiscard]] size_t            size() const noexcept { return Get().size(); }
			[[nodiscard]] bool              empty() const noexcept { return Get().empty(); }
			[[nodiscard]] const TableEntry& operator[](size_t index) const noexcept { return Get()[index]; }
			[[nodiscard]] auto              begin() const noexcept { return Get().begin(); }
			[[nodiscard]] auto              end() const noexcept { return Get().end(); }
			[[nodiscard]] bool              operator==(const TableEntryList& other) const {
				return m_list == other.m_list || Get() == other.Get();
			}

		private:
			std::shared_ptr<const List> m_list;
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
		TableEntryList           table_entries;
	};
	struct Linked {
		struct Function { uint32_t offset; uint32_t size; uint64_t address = 0; };
		std::vector<uint32_t> code;
		Decoder::Program decoded;
		std::vector<Function> functions;
		std::vector<uint32_t> observed_function;
		// Per call site, the table entries the link used (empty for single-target calls).
		std::vector<Call::TableEntryList> table_entries;
		// Per call site, the single target the link used (0 for table calls).
		std::vector<uint64_t> call_addresses;
		// Values of decoded.link_operands' link constants, passed as extra user data.
		std::vector<uint32_t> link_constants;
		// The source's split_functions as this link left them, and how many functions were
		// known as unlinkable when it was made (a link kept aside is reused only if none came since).
		std::vector<uint64_t> split_functions;
		uint64_t              unlinkable_generation = 0;
	};
	std::vector<uint32_t> code;
	Decoder::Program decoded;
	IR::ResourcePlan call_targets;
	std::vector<Call> calls;
	uint32_t unsupported_call_pc = UINT32_MAX;
	uint32_t wave_size = 64;
	ShaderType stage = ShaderType::Compute;
	std::optional<Linked> linked;
	// Earlier links, newest first: a game that alternates two call tables frame by frame (this
	// frame's and the last one's) gets its link back instead of linking again every dispatch.
	std::vector<Linked> other_links;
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
// Material functions that failed resource tracking this run: table calls leave them out (their
// lanes die like unlinkable ones) and a linked program containing one relinks.
void MarkFunctionUnlinkable(uint64_t address);
bool IsFunctionUnlinkable(uint64_t address);

// [diag] KYTY_DIAG_MESH_COUNT: device address of four counters that mesh shaders add to from
// their epilogue (primitives, workgroups, workgroups without output, vertices); 0 disables it.
void     SetDiagMeshCounterAddress(uint64_t address);
// Split-pass workgroup fingerprints: SplitFingerprintWords dwords (256 bits) per workgroup for up to
// SplitFingerprintWorkgroups workgroups at this device address (0: off), followed by the bit table:
// one dword per key (target address >> 8) & 0xFFFF holding the target's bit (0..255), filled by the
// renderer for the targets of split passes. KYTY_SPLIT_FINGERPRINT=0 disables linking them.
inline constexpr uint32_t SplitFingerprintWorkgroups   = 1u << 17u;
inline constexpr uint32_t SplitFingerprintWords        = 8u;
inline constexpr uint64_t SplitFingerprintTableOffset  = uint64_t {SplitFingerprintWorkgroups} * SplitFingerprintWords * 4u;
inline constexpr uint32_t SplitFingerprintTableEntries = 1u << 16u;
inline constexpr uint64_t SplitFingerprintBytes = SplitFingerprintTableOffset + uint64_t {SplitFingerprintTableEntries} * 4u;
void     SetSplitFingerprintAddress(uint64_t address);
uint64_t SplitFingerprintAddress();
bool     SplitFingerprintEnabled();

// Write tracking: a shader that may write a large storage buffer sets one bit per 4 KB guest page
// it really writes, in a device-local bitmap over the first WriteTrackCoverage bytes of guest
// memory. A CPU read of a page the GPU only might have written then needs no download.
inline constexpr uint64_t WriteTrackCoverage = uint64_t {1} << 40u; // 2^28 pages, 32 MB bitmap
inline constexpr uint64_t WriteTrackMinBytes = uint64_t {16} << 20u;
bool WriteTrackingEnabled(); // KYTY_WRITE_TRACK=0 compiles without it
// The device reads 0 from null-bound buffers (robustBufferAccess2 with nullDescriptor): an empty
// scalar buffer then need not fold its reads to 0, it can keep the layout it was last bound with.
void SetNullBufferReadsZero(bool value);
bool EmptyScalarBufferKeepsLayout(); // false without null reads, or with the file C:/Dev/kyty_emptykeep_off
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
