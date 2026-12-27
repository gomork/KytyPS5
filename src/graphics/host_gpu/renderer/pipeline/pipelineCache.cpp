#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"

#include "common/diagSwitch.h"
#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/image/imageView.h"
#include "graphics/host_gpu/renderer/image/textureCommon.h"
#include "graphics/host_gpu/renderer/pipeline/blendMapping.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/passes/ResourceTracking.h"
#include "graphics/shader/recompiler/Tessellation.h"
#include "graphics/shader/recompiler/ir/Serialize.h"
#include "graphics/shader/shaderCompiler.h"
#include "kernel/memory.h"
#include "loader/systemContent.h"

#include <thread>
#include <functional>
#include <immintrin.h>
#include <condition_variable>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_set>
#include <mutex>
#include <cstring>
#include <filesystem>
#include <map>
#include <fmt/format.h>
#include <limits>
#include <ranges>
#include <span>
#include <spirv-tools/libspirv.hpp>
#include <utility>
#include <vector>
#include <xxhash.h>

namespace Libs::Graphics::ShaderRecompiler::IR {
// [diag] Selector fallbacks taken on the calling thread (ResourceMaterialization.cpp).
uint32_t DiagSelectorFallbackCount();
} // namespace Libs::Graphics::ShaderRecompiler::IR

namespace Libs::Graphics {

namespace {

// [diag] KYTY_DIAG_REUSE=1: how often a lookup could be answered from an earlier one with the same
// content ("[diag] reuse by content 2s", see DiagReuseRecord).
bool DiagReuseOn();
void DiagReuseRecord(uint32_t kind, const void* program, const ShaderRecompiler::IR::ResourcePlan& plan,
                     const ShaderRecompiler::IR::ResourceSnapshot& resources, const void* module, int64_t find_ns,
                     int64_t search_ns, uint32_t candidates);
void DiagReuseFrame();

// Table-call programs run as one dispatch per linked function (KYTY_SPLIT_TABLE_CALLS=0 links
// every function into one program instead, which AMD's driver may take very long to compile).
bool SplitTableCalls() {
	static const bool split = [] {
		const char* value = std::getenv("KYTY_SPLIT_TABLE_CALLS");
		return value == nullptr || value[0] != '0';
	}();
	return split;
}

constexpr auto DriverCacheSaveInterval = std::chrono::minutes {1};

uint8_t RemapSourceAlphaFactor(uint8_t factor) {
	switch (static_cast<Prospero::BlendFactor>(factor)) {
		case Prospero::BlendFactor::kSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Alpha);
		case Prospero::BlendFactor::kOneMinusSrcAlpha:
			return static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
		default: return factor;
	}
}

vk::PolygonMode ResolvePolygonMode(const HW::ModeControl& mode, bool cull_front, bool cull_back) {
	// PA_SU_SC_MODE_CNTL.POLY_MODE disables both per-face modes when it is zero.
	if (mode.poly_mode == 0) {
		return vk::PolygonMode::eFill;
	}
	EXIT_NOT_IMPLEMENTED(mode.poly_mode != 1);
	if (cull_front && cull_back) {
		return vk::PolygonMode::eFill;
	}
	if (!cull_front && !cull_back && mode.polymode_front_ptype != mode.polymode_back_ptype) {
		EXIT("Pipeline: different polygon modes for two visible faces are unsupported\n");
	}
	// Vulkan has one polygon mode. A culled face does not constrain that mode.
	const auto polygon_mode = cull_front ? mode.polymode_back_ptype : mode.polymode_front_ptype;
	switch (polygon_mode) {
		case 0: return vk::PolygonMode::ePoint;
		case 1: return vk::PolygonMode::eLine;
		case 2: return vk::PolygonMode::eFill;
		default: EXIT("Pipeline: invalid polygon mode %u\n", polygon_mode);
	}
}

std::string DriverCacheSignature(const vk::PhysicalDeviceProperties& properties) {
	constexpr char hex[] = "0123456789abcdef";
	std::string    uuid(VK_UUID_SIZE * 2, '0');
	for (size_t i = 0; i < VK_UUID_SIZE; i++) {
		uuid[i * 2]     = hex[properties.pipelineCacheUUID[i] >> 4u];
		uuid[i * 2 + 1] = hex[properties.pipelineCacheUUID[i] & 0xfu];
	}
	// Driver cache entries already distinguish shader code and pipeline state across builds.
	return fmt::format("KytyPC2:{:08x}:{:08x}:{:08x}:{}\n",
	                   properties.vendorID, properties.deviceID, properties.driverVersion, uuid);
}

std::string PipelineCacheTitleId() {
	std::string title_id;
	if ((!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) || title_id.empty()) &&
	    (!Loader::SystemContentParamSfoGetString("CONTENT_ID", &title_id) || title_id.empty())) {
		return {};
	}
	if (!std::ranges::all_of(title_id, [](unsigned char c) {
		    return std::isalnum(c) != 0 || c == '-' || c == '_';
	    })) {
		return {};
	}
	return title_id;
}

template <typename... Args>
void PipelineCacheLog(fmt::format_string<Args...> format, Args&&... args) {
	auto message = fmt::format(format, std::forward<Args>(args)...);
	message += '\n';
	Log::WriteToConsoleAndLog(message);
}

bool ReadShaderGuestMemory(void*, uint64_t address, std::span<uint32_t> values) {
	// Scalar and unformatted buffer dependencies use the same backing as native raw loads.
	// Image synchronization belongs to formatted buffer bindings, not these reads.
	const Libs::Graphics::BufferCache::DiagReadSite site("emu-shader-scalar-reads");
	return !values.empty() &&
	       Libs::LibKernel::Memory::TryReadBufferBacking(address, values.data(), values.size_bytes());
}

void DumpShader(std::span<const uint32_t> words, const std::string& name) {
	if (!Config::GraphicsDebugDumpEnabled()) {
		return;
	}
	const auto path = Config::GetShaderLogFolder() / name;
	Common::File::CreateDirectories(path.parent_path());
	Common::File file(path);
	if (file.IsInvalid()) {
		const auto path_text = Common::PathToString(path);
		LOGF_COLOR(Log::Color::BrightRed, "Can't create file: %s\n", path_text.c_str());
		return;
	}
	file.Write(words.data(), words.size_bytes());
}

void ValidateShaderSpirv(const char* stage, uint64_t shader_hash,
                         const std::vector<uint32_t>& spirv, bool maintenance8_enabled) {
	if (!Config::ShaderValidationEnabled()) {
		return;
	}
	spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_3);
	std::string          messages;
	tools.SetMessageConsumer([&messages](spv_message_level_t, const char*,
	                                     const spv_position_t& position, const char* message) {
		messages += fmt::format("{}: {} ({}) {}\n", static_cast<int>(position.line),
		                        static_cast<int>(position.column), static_cast<int>(position.index),
		                        message);
	});
	spvtools::ValidatorOptions validator_options;
	validator_options.SetAllowOffsetTextureOperand(maintenance8_enabled);
	if (tools.Validate(spirv.data(), spirv.size(), validator_options)) {
		return;
	}
	spvtools::SpirvTools disassembler(SPV_ENV_VULKAN_1_2);
	std::string          text;
	disassembler.Disassemble(spirv, &text,
	                         static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_NO_HEADER) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COMMENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_INDENT) |
	                             static_cast<uint32_t>(SPV_BINARY_TO_TEXT_OPTION_COLOR));
	LOGF("%s\n", text.c_str());
	EXIT("ShaderRecompiler %s SPIR-V validation failed hash=0x%016" PRIx64 ":\n%s", stage,
	     shader_hash, messages.c_str());
}

} // namespace

// [diag] KYTY_DIAG_DUMP_HASH=<hex program hash>[,<hash>...]: is the program one of them?
bool DiagDumpHashWanted(uint64_t hash) {
	static const std::vector<uint64_t> dump_hashes = [] {
		std::vector<uint64_t> hashes;
		for (const char* value = std::getenv("KYTY_DIAG_DUMP_HASH"); value != nullptr && *value != 0;) {
			char* end = nullptr;
			hashes.push_back(std::strtoull(value, &end, 16));
			value = end != nullptr && *end == ',' ? end + 1 : nullptr;
		}
		return hashes;
	}();
	return std::ranges::find(dump_hashes, hash) != dump_hashes.end();
}

// [diag] SPIR-V text of a module of such a program, _diag/<stage>_<hash>_<id>.spvasm - also for modules that
// come from the shader store (LoadRecord), which are not translated again.
void DiagDumpProgramSpirv(const char* stage, uint64_t hash, uint64_t id, const std::vector<uint32_t>& spirv) {
	std::string text;
	if (!DiagDumpHashWanted(hash) ||
	    !spvtools::SpirvTools(SPV_ENV_VULKAN_1_3).Disassemble(spirv, &text, SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES)) {
		return;
	}
	std::error_code ec;
	std::filesystem::create_directories("_diag", ec);
	const auto path = fmt::format("_diag/{}_{:016x}_{:016x}.spvasm", stage, hash, id);
	if (auto* file = std::fopen(path.c_str(), "w")) {
		std::fputs(text.c_str(), file);
		std::fclose(file);
		std::fprintf(stderr, "[diag] dumped %s (%zu words)\n", path.c_str(), spirv.size());
	}
}

ShaderRecompiler::Spirv::Profile SpirvProfile(const GraphicContext& graphics) {
	// AMD GPUs (vendor 0x1002) run NMin/NMax as v_min/v_max, which give the guest's NaN and
	// signed-zero results; GLSL.std.450 alone does not order -0 below +0.
	return {.maintenance8           = graphics.maintenance8_enabled,
	        .native_float_min_max   = graphics.physical_device_properties.vendorID == 0x1002u,
	        .device_clock_period_ps = graphics.device_clock_period_ps,
	        .robust_buffer_access   = graphics.robust_buffer_access_enabled,
	        .r8_srgb_views          = graphics.r8_srgb_views,
	        .r8g8_srgb_views        = graphics.r8g8_srgb_views,
	        .relaxed_float          = Config::RelaxedShaderFloatEnabled(),
	        .ray_query              = graphics.ray_query_enabled};
}

std::filesystem::path ShaderStorePath() {
	if (KYTY_BUILD != KYTY_BUILD_RELEASE || !Config::ShaderCacheEnabled() ||
	    Config::GraphicsDebugDumpEnabled()) {
		return {};
	}
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return {};
	}
	return std::filesystem::path("_PipelineCache") / (title_id + ".shaders");
}

bool GraphicsPipelineKey::operator==(const GraphicsPipelineKey& other) const {
	return std::memcmp(this, &other, sizeof(*this)) == 0;
}

std::size_t PipelineCache::GraphicsPipelineKeyHash::operator()(const GraphicsPipelineKey& key) const {
	return XXH3_64bits(&key, sizeof(key));
}

std::span<const uint32_t> PipelineCache::Program::FunctionCode() const {
	return call_source
	    ? std::span<const uint32_t>(call_source->linked->code).subspan(call_source->code.size())
	    : std::span<const uint32_t>{};
}

// Marks resource_plan as the plan of the current linked function code.
void PipelineCache::Program::RememberLinkedPlan() {
	const auto code = FunctionCode();
	active_plan_code.assign(code.begin(), code.end());
}

// After a relink: parks the active plan under its code and, if the new code was linked before,
// makes that plan active again. Plans cannot be copied, so they move between the two places.
bool PipelineCache::Program::RestoreLinkedPlan() {
	constexpr size_t MaxLinkedPlans = 16;
	const auto       code           = FunctionCode();
	// A relink that produced the active code again (the call table changed, but not this
	// program's part of it) keeps the active plan.
	if (!active_plan_code.empty() && std::ranges::equal(active_plan_code, code)) {
		resource_plan.source_reads = call_source->reads;
		return true;
	}
	if (!active_plan_code.empty()) {
		std::erase_if(linked_plans, [&](const auto& plan) { return plan.first == active_plan_code; });
		if (linked_plans.size() >= MaxLinkedPlans) linked_plans.erase(linked_plans.begin());
		linked_plans.emplace_back(std::move(active_plan_code), std::move(resource_plan));
		active_plan_code.clear();
	}
	const auto found = std::ranges::find_if(linked_plans, [&](const auto& plan) {
		return std::ranges::equal(plan.first, code);
	});
	if (found == linked_plans.end()) return false;
	resource_plan              = std::move(found->second);
	active_plan_code           = std::move(found->first);
	resource_plan.source_reads = call_source->reads;
	linked_plans.erase(found);
	return true;
}

bool PipelineCache::Program::RefreshCallSource(const ShaderRecompiler::IR::SrtRuntime& runtime) {
	const auto revision = call_source->revision;
	ShaderRecompiler::RefreshShaderSource(*call_source, runtime);
	resource_plan.source_reads = call_source->reads;
	return revision != call_source->revision;
}

// [diag] Set while a split pass (1..N) looks up its program.
thread_local bool g_diag_in_split_pass = false;

template <bool HasCalls>
ShaderModule* PipelineCache::Program::FindModule(const ShaderRecompiler::IR::SrtRuntime& runtime,
                                                 ShaderRecompiler::IR::PushData::Window push_data,
                                                 const ShaderRecompiler::IR::SrtPrewalk* prewalk,
                                                 ShaderRecompiler::IR::ResourcePremat*   premat) {
	// A cached program whose resources no longer materialize (the game changed its tables) goes
	// back through translation, which skips or recovers the dispatch like a first failure does.
	const bool diag_reuse       = DiagReuseOn();
	const auto diag_reuse_start = diag_reuse ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
	uint32_t diag_caller_end = UINT32_MAX;
	if (HasCalls && call_source) {
		const auto& tail = call_source->decoded.instructions.back();
		diag_caller_end  = tail.pc + tail.word_count * 4u;
	}
	ShaderRecompiler::IR::DiagMaterializeLinked(!HasCalls ? (resource_plan.stage == ShaderType::Compute ? 4u : 3u)
	                                                      : g_diag_in_split_pass ? 1u : 2u,
	                                            diag_caller_end);
	if (HasCalls && g_diag_in_split_pass && call_source) {
		// [diag] Resources of split passes by origin: the caller's code, or the linked function's.
		static uint64_t caller[3] {}, function[3] {}, passes = 0;
		static auto     last = std::chrono::steady_clock::now();
		const auto& tail = call_source->decoded.instructions.back();
		const auto  end  = tail.pc + tail.word_count * 4u;
		for (const auto& r: resource_plan.info.buffers) (r.first_use_pc < end ? caller : function)[0]++;
		for (const auto& r: resource_plan.info.images) (r.first_use_pc < end ? caller : function)[1]++;
		for (const auto& r: resource_plan.info.samplers) (r.first_use_pc < end ? caller : function)[2]++;
		passes++;
		if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] split pass resources 2s: %llu passes; caller/function: buffers %llu/%llu, images %llu/%llu, "
			             "samplers %llu/%llu\n", (unsigned long long)passes, (unsigned long long)caller[0],
			             (unsigned long long)function[0], (unsigned long long)caller[1], (unsigned long long)function[1],
			             (unsigned long long)caller[2], (unsigned long long)function[2]);
			for (auto& v: caller) v = 0;
			for (auto& v: function) v = 0;
			passes = 0;
			last   = now;
		}
	}
	const bool materialized =
	    ShaderRecompiler::IR::MaterializeResources(resource_plan, runtime, resources, specialization, prewalk, premat);
	ShaderRecompiler::IR::DiagMaterializeLinked(0u);
	if (materialized && ShaderRecompiler::IR::DiagReaderWanted(resource_plan.shader_hash)) {
		// [diag] What this shader's resources resolved to (first uses).
static int64_t  window = 0;
		static uint32_t in_window = 0;
		if (const auto now = Common::CoarseNowNs(); now - window > 2'000'000'000ll) {
			window    = now;
			in_window = 0;
		}
		if (in_window++ < 6) {
			std::string text = fmt::format("[diag] reader 0x{:016x} resources: user data", resource_plan.shader_hash);
			for (size_t i = 0; i < runtime.user_data.size() && i < 24u; ++i) text += fmt::format(" {:08x}", runtime.user_data[i]);
			text += fmt::format("; flat {} words; gpu fills {}", resources.flattened_srt.size(), resources.gpu_fills.size());
			for (size_t i = 0; i < resources.buffers.size(); ++i) {
				const auto& value = resources.buffers[i];
				const auto  root  = i < resource_plan.info.buffers.size() ? i : specialization.buffers[i].indirect_root;
				const auto& info  = resource_plan.info.buffers[root < resource_plan.info.buffers.size() ? root : 0u];
				ShaderBufferResource descriptor;
				std::copy_n(value.dwords.begin(), 4u, descriptor.fields);
				text += fmt::format("\n[diag]   buffer {}{}: source {} pc {} {}{}{}{}{} extent {} -> base 0x{:x} size {} stride {} words "
				                    "{:08x} {:08x} {:08x} {:08x}",
				                    i, i < resource_plan.info.buffers.size() ? "" : " (child)", info.source, info.first_use_pc,
				                    info.read ? "R" : "", info.written ? "W" : "", info.scalar ? " scalar" : "",
				                    info.formatted ? " formatted" : "", info.atomic ? " atomic" : "", info.max_byte_extent,
				                    descriptor.Base48(), descriptor.GetSize(), descriptor.Stride(), value.dwords[0], value.dwords[1],
				                    value.dwords[2], value.dwords[3]);
			}
			text += fmt::format("\n[diag]   images {}, samplers {}\n", resources.images.size(), resources.samplers.size());
			std::fputs(text.c_str(), stderr);
		}
	}
	if (!materialized) {
		if (ShaderRecompiler::IR::SrtWalkerYielded()) return nullptr;
		static std::atomic<uint32_t> logged {0};
		if (logged.fetch_add(1) < 20u)
			std::fprintf(stderr, "[diag] cached program no longer materializes: retranslating\n");
		return nullptr;
	}
	const auto diag_search_start = diag_reuse ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
	uint32_t   diag_candidates   = 0;
	for (auto& candidate: modules) {
		++diag_candidates;
		const auto& layout = candidate.info.bindings;
		if (layout.push_data_start_dword !=
		        push_data.StartFor(layout.ShaderDataDwords(), candidate.info.stage) ||
		    candidate.specialization != specialization) {
			continue;
		}
		if constexpr (HasCalls) {
			if (!std::ranges::equal(candidate.function_code, FunctionCode())) continue;
		}
		if (diag_reuse) {
			const auto now = std::chrono::steady_clock::now();
			const auto ns  = [](auto span) { return std::chrono::duration_cast<std::chrono::nanoseconds>(span).count(); };
			DiagReuseRecord(!HasCalls ? (resource_plan.stage == ShaderType::Compute ? 1u : 0u) : g_diag_in_split_pass ? 2u : 3u,
			                this, resource_plan, resources, &candidate, ns(now - diag_reuse_start), ns(now - diag_search_start),
			                diag_candidates);
		}
		return &candidate;
	}
	return nullptr;
}

ShaderModule& PipelineCache::CompileModule(Program& program, const ProgramKey& key,
                                           ShaderRecompiler::CompileOptions       options,
                                           ShaderRecompiler::TranslateResult      translated,
                                           ShaderRecompiler::IR::PushData::Window push_data) {
	Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::ShadersCompiled,
	                                         Common::DebugCounters::Counter::ShaderCompileNs,
	                                         Common::DebugCounters::Peak::ShaderCompileNs);
	const auto profile = SpirvProfile(m_graphics);
	options.profile    = &profile;
	auto result = ShaderRecompiler::CompileProgram(std::move(translated), options,
	                                               program.specialization, push_data);
	auto info = std::move(result.program).TakeCompiledInfo();

	// The same inputs give the same module id across runs.
	const auto function_code = program.FunctionCode();
	ShaderRecompiler::IR::Writer inputs;
	ShaderRecompiler::IR::IoAll(inputs, key.stage, key.hash, key.user_data_count, key.static_state,
	                            info.bindings.push_data_start_dword, program.specialization);
	if (key.split_target != UINT64_MAX) inputs.Raw(&key.split_target, sizeof(key.split_target));
	inputs.Raw(function_code.data(), function_code.size_bytes()); // Last, so it needs no size.
	const auto id = XXH3_64bits(inputs.bytes.data(), inputs.bytes.size());

	const auto* stage = ShaderRecompiler::StageName(key.stage);
	DumpShader(result.spirv, fmt::format("{}_{:016x}_{:016x}.spv", stage, key.hash, id));
	{
		// [diag] KYTY_DIAG_DUMP_HASH=<hex program hash>: SPIR-V text of that program's modules,
		// _diag/<stage>_<hash>_<id>.spvasm.
		// A comma-separated list dumps several programs (the other KYTY_DIAG_DUMP_HASH diags use the first).
		static const std::vector<uint64_t> dump_hashes = [] {
			std::vector<uint64_t> hashes;
			for (const char* value = std::getenv("KYTY_DIAG_DUMP_HASH"); value != nullptr && *value != 0;) {
				char* end = nullptr;
				hashes.push_back(std::strtoull(value, &end, 16));
				value = end != nullptr && *end == ',' ? end + 1 : nullptr;
			}
			return hashes;
		}();
		std::string text;
		if (std::ranges::find(dump_hashes, key.hash) != dump_hashes.end() &&
		    spvtools::SpirvTools(SPV_ENV_VULKAN_1_3).Disassemble(result.spirv, &text,
		                                                         SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES)) {
			std::error_code ec;
			std::filesystem::create_directories("_diag", ec);
			if (auto* file = std::fopen(fmt::format("_diag/{}_{:016x}_{:016x}.spvasm", stage, key.hash, id).c_str(), "w")) {
				std::fputs(text.c_str(), file);
				std::fclose(file);
			}
		}
	}
	if (key.stage == ShaderType::Mesh) {
		// [diag] KYTY_DIAG_DUMP_MESH_SPV=1: SPIR-V text of each mesh module, _diag/MS_<hash>_<id>.spvasm.
		static const bool dump_mesh = [] {
			const char* value = std::getenv("KYTY_DIAG_DUMP_MESH_SPV");
			return value != nullptr && value[0] == '1';
		}();
		std::string text;
		if (dump_mesh && spvtools::SpirvTools(SPV_ENV_VULKAN_1_3).Disassemble(
		                     result.spirv, &text, SPV_BINARY_TO_TEXT_OPTION_FRIENDLY_NAMES)) {
			std::error_code ec;
			std::filesystem::create_directories("_diag", ec);
			if (auto* file = std::fopen(fmt::format("_diag/MS_{:016x}_{:016x}.spvasm", key.hash, id).c_str(), "w")) {
				std::fputs(text.c_str(), file);
				std::fclose(file);
			}
		}
	}
	if (program.call_source) {
		// [diag] Linked call programs: SPIR-V size and the instructions that drive driver compile time.
		std::map<uint32_t, uint32_t> opcodes;
		for (size_t word = 5; word < result.spirv.size();) {
			const auto count = result.spirv[word] >> 16u;
			opcodes[result.spirv[word] & 0xffffu]++;
			word += count == 0u ? 1u : count;
		}
		uint32_t samples = 0;
		for (uint32_t op = 87; op <= 98; ++op) samples += opcodes[op]; // OpImageSample* .. OpImageRead
		std::fprintf(stderr,
		             "[diag] program 0x%016llx SPIR-V: %zu words, %u image ops, %u OpSwitch, %u OpLoopMerge, "
		             "%u OpSelectionMerge, %u OpPhi, %u OpLabel, %u OpBranchConditional\n",
		             static_cast<unsigned long long>(key.hash), result.spirv.size(), samples, opcodes[251],
		             opcodes[246], opcodes[247], opcodes[245], opcodes[248], opcodes[250]);
		{
			// [diag] Why a program compiles again: a new pass, new function code or a new specialization.
			ShaderRecompiler::IR::Writer spec_bytes;
			ShaderRecompiler::IR::IoAll(spec_bytes, program.specialization);
			std::fprintf(stderr,
			             "[diag] program 0x%016llx pass 0x%llx: module %zu, specialization %016llx, "
			             "function code %016llx (%zu words), spirv %016llx\n",
			             static_cast<unsigned long long>(key.hash), static_cast<unsigned long long>(key.split_target),
			             program.modules.size() + 1u,
			             static_cast<unsigned long long>(XXH3_64bits(spec_bytes.bytes.data(), spec_bytes.bytes.size())),
			             static_cast<unsigned long long>(XXH3_64bits(function_code.data(), function_code.size_bytes())),
			             function_code.size(),
			             static_cast<unsigned long long>(XXH3_64bits(result.spirv.data(), result.spirv.size() * sizeof(uint32_t))));
			if (key.split_target != UINT64_MAX && !function_code.empty()) {
				// [diag] The pass function's code words, to compare one function across boots
				// (_diag/fn_<program>_<words>_<code hash>_<pass address>.bin).
				static std::atomic<uint32_t> fn_dumps {0};
				if (fn_dumps.fetch_add(1) < 3000u) {
					std::error_code fn_ec;
					std::filesystem::create_directories("_diag/fn", fn_ec);
					const auto fn_path = fmt::format(
					    "_diag/fn/fn_{:016x}_{}_{:016x}_{:x}.bin", key.hash, function_code.size(),
					    XXH3_64bits(function_code.data(), function_code.size_bytes()), key.split_target);
					if (auto* fn_file = std::fopen(fn_path.c_str(), "wb")) {
						std::fwrite(function_code.data(), sizeof(uint32_t), function_code.size(), fn_file);
						std::fclose(fn_file);
					}
				}
			}
			if (key.split_target != UINT64_MAX) {
				// [diag] Compact summary of the specialization, to see what differs between versions.
				std::string summary;
				const auto& spec = program.specialization;
				summary += fmt::format("b{} i{} s{} |", spec.buffers.size(), spec.images.size(), spec.samplers.size());
				for (const auto& b: spec.buffers)
					summary += fmt::format(" B{}/{}/{}/{}/{}", b.indirect_root, b.indirect_mapping_offset,
					                       b.indirect_search_iterations, b.packed_stride, static_cast<uint32_t>(b.descriptor_format));
				for (const auto& i: spec.images)
					summary += fmt::format(" I{}/{}/{}/{}{}{}/{}/{}/{}", i.indirect_root, i.indirect_mapping_offset,
					                       i.indirect_search_iterations, static_cast<uint32_t>(i.numeric_class),
					                       i.cube ? "c" : "", i.heap ? "h" : "", i.mip_count, i.shader_swizzle,
					                       static_cast<uint32_t>(i.srgb_decode));
				for (const auto& m: spec.samplers)
					summary += fmt::format(" S{}/{}/{}", m.indirect_root, m.indirect_mapping_offset, m.indirect_search_iterations);
				std::fprintf(stderr, "[diag] pass 0x%llx specialization: %s\n",
				             static_cast<unsigned long long>(key.split_target), summary.c_str());
				// [diag] Fields that differ from the specialization of this pass's latest module with the
				// same function code (why one function compiles several times).
				for (auto m = program.modules.rbegin(); m != program.modules.rend(); ++m) {
					if (m->diag_split_target != key.split_target ||
					    !std::ranges::equal(m->function_code, function_code)) {
						continue;
					}
					const auto& old = m->specialization;
					std::string diff;
					if (old.buffers.size() != spec.buffers.size() || old.images.size() != spec.images.size() ||
					    old.samplers.size() != spec.samplers.size()) {
						diff = fmt::format(" counts b{}/{} i{}/{} s{}/{}", old.buffers.size(), spec.buffers.size(),
						                   old.images.size(), spec.images.size(), old.samplers.size(), spec.samplers.size());
					}
					const auto field = [&](const char* kind, size_t index, const char* name, uint64_t a, uint64_t b) {
						if (a != b) diff += fmt::format(" {}{}.{} {}->{}", kind, index, name, a, b);
					};
					for (size_t k = 0; k < std::min(old.buffers.size(), spec.buffers.size()); ++k) {
						const auto& a = old.buffers[k];
						const auto& c = spec.buffers[k];
						field("B", k, "stride", a.packed_stride, c.packed_stride);
						field("B", k, "format", static_cast<uint64_t>(a.descriptor_format), static_cast<uint64_t>(c.descriptor_format));
						field("B", k, "swizzle", a.descriptor_swizzle, c.descriptor_swizzle);
						field("B", k, "zero_stride_oob", a.zero_stride_oob, c.zero_stride_oob);
						field("B", k, "scalar_empty", a.scalar_empty, c.scalar_empty);
						field("B", k, "track_writes", a.track_writes, c.track_writes);
						field("B", k, "root", a.indirect_root, c.indirect_root);
						field("B", k, "map", a.indirect_mapping_offset, c.indirect_mapping_offset);
						field("B", k, "iter", a.indirect_search_iterations, c.indirect_search_iterations);
					}
					for (size_t k = 0; k < std::min(old.images.size(), spec.images.size()); ++k) {
						const auto& a = old.images[k];
						const auto& c = spec.images[k];
						field("I", k, "class", static_cast<uint64_t>(a.numeric_class), static_cast<uint64_t>(c.numeric_class));
						field("I", k, "dim", static_cast<uint64_t>(a.dimension), static_cast<uint64_t>(c.dimension));
						field("I", k, "mips", a.mip_count, c.mip_count);
						field("I", k, "conv", static_cast<uint64_t>(a.conversion_format), static_cast<uint64_t>(c.conversion_format));
						field("I", k, "swizzle", a.shader_swizzle, c.shader_swizzle);
						field("I", k, "srgb", static_cast<uint64_t>(a.srgb_decode), static_cast<uint64_t>(c.srgb_decode));
						field("I", k, "root", a.indirect_root, c.indirect_root);
						field("I", k, "map", a.indirect_mapping_offset, c.indirect_mapping_offset);
						field("I", k, "iter", a.indirect_search_iterations, c.indirect_search_iterations);
						field("I", k, "cube", a.cube, c.cube);
						field("I", k, "skip_degamma", a.skip_degamma, c.skip_degamma);
						field("I", k, "fmask", a.fmask, c.fmask);
						field("I", k, "heap", a.heap, c.heap);
					}
					for (size_t k = 0; k < std::min(old.samplers.size(), spec.samplers.size()); ++k) {
						const auto& a = old.samplers[k];
						const auto& c = spec.samplers[k];
						field("S", k, "root", a.indirect_root, c.indirect_root);
						field("S", k, "map", a.indirect_mapping_offset, c.indirect_mapping_offset);
						field("S", k, "iter", a.indirect_search_iterations, c.indirect_search_iterations);
					}
					std::fprintf(stderr, "[diag] pass 0x%llx specialization change:%s\n",
					             static_cast<unsigned long long>(key.split_target), diff.empty() ? " none" : diff.c_str());
					break;
				}
			}
		}
		std::error_code ec;
		std::filesystem::create_directories("_diag", ec);
		const auto path = fmt::format("_diag/{}_{:016x}.spv", stage, key.hash);
		if (auto* file = key.split_target == UINT64_MAX ? std::fopen(path.c_str(), "wb") : nullptr) {
			std::fwrite(result.spirv.data(), sizeof(uint32_t), result.spirv.size(), file);
			std::fclose(file);
		}
		std::fflush(stderr);
	}
	{
		// [diag] Experiments on generated code: with the file C:/Dev/kyty_spv_override present, a module
		// whose _diag/override/<stage>_<hash>_<id>.spv exists is replaced by that SPIR-V binary.
		static const bool spv_override = std::filesystem::exists("C:/Dev/kyty_spv_override");
		if (spv_override) {
			const auto path = fmt::format("_diag/override/{}_{:016x}_{:016x}.spv", stage, key.hash, id);
			if (auto* file = std::fopen(path.c_str(), "rb")) {
				std::vector<uint32_t> words;
				uint32_t              word = 0;
				while (std::fread(&word, sizeof(word), 1, file) == 1) words.push_back(word);
				std::fclose(file);
				static std::atomic<uint32_t> overridden {0};
				std::fprintf(stderr, "[diag] spv override %u: %s (%zu -> %zu words)\n", overridden.fetch_add(1) + 1u,
				             path.c_str(), result.spirv.size(), words.size());
				result.spirv = std::move(words);
			}
		}
	}
	ValidateShaderSpirv(stage, key.hash, result.spirv, profile.maintenance8);
	auto& module = program.modules.emplace_back(ShaderModule {
	    .id             = id,
	    .module         = CompileSPV(result.spirv, m_graphics.device),
	    .info           = std::move(info),
	    .specialization = program.specialization,
	    .function_code  = {function_code.begin(), function_code.end()},
	    .diag_spirv_hash = XXH3_64bits(result.spirv.data(), result.spirv.size() * sizeof(uint32_t)),
	    .diag_split_target = key.split_target,
	});
	m_compiled[static_cast<size_t>(key.stage)]++;
	// Guest geometry shaders are compiled through the host mesh stage.
	std::printf("Shaders: VS %u | PS %u | CS %u | GS %u | LS %u | HS %u | TES %u\n",
	            m_compiled[static_cast<size_t>(ShaderType::Vertex)],
	            m_compiled[static_cast<size_t>(ShaderType::Pixel)],
	            m_compiled[static_cast<size_t>(ShaderType::Compute)],
	            m_compiled[static_cast<size_t>(ShaderType::Mesh)],
	            m_compiled[static_cast<size_t>(ShaderType::Local)],
	            m_compiled[static_cast<size_t>(ShaderType::TessellationControl)],
	            m_compiled[static_cast<size_t>(ShaderType::TessellationEvaluation)]);
	// The inputs of these come from the stage's static key.
	if (key.stage == ShaderType::Pixel &&
	    options.input_info.pixel->parameter_mode == ShaderPixelParameterMode::Rectangle) {
		module.rect_parameters = RectListParameters(*options.input_info.pixel, module.info);
	} else if (key.stage == ShaderType::Mesh) {
		module.mesh_task = options.input_info.vertex->indirect_draw;
	}
	// Programs with GPU-selected calls depend on their callees' current code.
	// Mesh modules built with the [diag] counters carry this process's counter address.
	if (program.call_source == nullptr &&
	    !(key.stage == ShaderType::Mesh && ShaderRecompiler::DiagMeshCounterAddress() != 0)) {
		StoreModule(key, program, module, result.spirv);
	}
	return module;
}

namespace {
// [diag] KYTY_DIAG_REPEAT=1 (see PipelineCache::DiagFrameEnd). Kinds: 0 draw stages, 1 plain compute.
bool DiagRepeatOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DIAG_REPEAT");
		return value != nullptr && value[0] == '1';
	}();
	return on;
}

bool DiagReuseOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DIAG_REUSE");
		return value != nullptr && value[0] == '1';
	}();
	return on;
}

// [diag] Reuse by content. Per lookup that found its module (kinds: 0 draw stage, 1 plain compute, 2 split
// pass, 3 other linked):
// - the INPUT key = program + what the walk loaded for the image and sampler descriptors (their slots in
//   the walker's scratch and the active flags) - what a memo could test before evaluating anything;
// - the RESULT key = program + the image and sampler descriptors of the snapshot + the module found;
// - the FULL key = result key + the buffer descriptors.
// Each key is looked up among the keys of this frame, the previous frame and the 120 frames before.
// "another result" = an input key seen before whose result key differs now (a table's content changed, or
// an input the key does not hold).
struct DiagReuse {
	struct Seen {
		uint32_t frame = 0;
		uint64_t out   = 0;
	};
	struct Kind {
		uint64_t lookups = 0, images = 0, samplers = 0, tables = 0, no_scratch = 0;
		std::array<uint64_t, 4> in {}, out {}, all {}; // this frame, previous frame, earlier, new
		uint64_t in_other = 0, in_other_tables = 0, in_hit_tables = 0, last_same = 0;
		int64_t  find_ns = 0, search_ns = 0;
		uint64_t candidates = 0;
	};
	std::mutex                                             mutex;
	std::array<Kind, 4>                                    kinds;
	std::array<std::unordered_map<uint64_t, Seen>, 4>      in_keys;
	std::array<std::unordered_map<uint64_t, uint32_t>, 4>  out_keys, all_keys;
	std::unordered_map<const void*, uint64_t>              last_in;
	std::atomic<uint32_t>                                  frame {1};
	std::chrono::steady_clock::time_point                  last = std::chrono::steady_clock::now();
};
DiagReuse g_diag_reuse;

void DiagReuseFrame() {
	if (DiagReuseOn()) g_diag_reuse.frame.fetch_add(1, std::memory_order_relaxed);
}

void DiagReuseRecord(uint32_t kind, const void* program, const ShaderRecompiler::IR::ResourcePlan& plan,
                     const ShaderRecompiler::IR::ResourceSnapshot& resources, const void* module, int64_t find_ns,
                     int64_t search_ns, uint32_t candidates) {
	namespace IR = ShaderRecompiler::IR;
	thread_local std::vector<uint32_t> words;
	words.clear();
	bool         tables  = false;
	const size_t sources = plan.descriptor_sources.size();
	// The walker's scratch holds a descriptor per source, then the active flags of sources and images.
	const bool scratch = plan.srt_scratch.size() * sizeof(uint64_t) >= sources * 36u + sources + plan.info.images.size() + 8u;
	const auto add_source = [&](uint32_t source) {
		if (source >= sources) {
			words.push_back(0xffffffffu);
			return;
		}
		if (plan.descriptor_sources[source].indirect_descriptor.has_value()) tables = true;
		const bool          active = IR::WalkedActive(plan, source);
		IR::DescriptorValue value;
		const bool          known = active && IR::WalkedDescriptor(plan, source, value);
		words.push_back((active ? 1u : 0u) | (known ? 2u : 0u));
		words.insert(words.end(), value.dwords.begin(), value.dwords.end());
	};
	if (scratch) {
		for (uint32_t i = 0; i < plan.info.images.size(); ++i) {
			add_source(plan.info.images[i].source);
			words.push_back(IR::WalkedImageActive(plan, i) ? 1u : 0u);
		}
		for (const auto& sampler: plan.info.samplers) {
			add_source(sampler.source);
			if (sampler.source < sources && plan.descriptor_sources[sampler.source].indirect_descriptor.has_value())
				for (const auto source: plan.descriptor_sources[sampler.source].indirect_descriptor->sources) add_source(source);
		}
	}
	const auto values = [](const std::vector<IR::DescriptorValue>& list) {
		return XXH3_64bits(list.data(), list.size() * sizeof(IR::DescriptorValue));
	};
	const auto identity = reinterpret_cast<uint64_t>(program) * 0x9e3779b97f4a7c15ull;
	const auto in_key   = identity ^ XXH3_64bits(words.data(), words.size() * sizeof(uint32_t));
	const auto out_key  = identity ^ values(resources.images) ^ (values(resources.samplers) * 5u) ^
	                      (reinterpret_cast<uint64_t>(module) * 0xc2b2ae3d27d4eb4full);
	const auto all_key  = out_key ^ (values(resources.buffers) * 7u);

	auto&            d = g_diag_reuse;
	std::scoped_lock lock(d.mutex);
	const auto       frame = d.frame.load(std::memory_order_relaxed);
	const auto       age   = [&](uint32_t seen) { return seen == frame ? 0u : seen + 1u == frame ? 1u : 2u; };
	auto&            k     = d.kinds[kind & 3u];
	k.lookups++;
	k.images += resources.images.size();
	k.samplers += resources.samplers.size();
	k.tables += tables ? 1u : 0u;
	k.no_scratch += scratch ? 0u : 1u;
	k.find_ns += find_ns;
	k.search_ns += search_ns;
	k.candidates += candidates;
	if (auto [it, added] = d.in_keys[kind & 3u].try_emplace(in_key, DiagReuse::Seen {frame, out_key}); added) {
		k.in[3]++;
	} else {
		k.in[age(it->second.frame)]++;
		k.in_hit_tables += tables ? 1u : 0u;
		if (it->second.out != out_key) {
			k.in_other++;
			k.in_other_tables += tables ? 1u : 0u;
		}
		it->second = {frame, out_key};
	}
	if (auto [it, added] = d.out_keys[kind & 3u].try_emplace(out_key, frame); added) {
		k.out[3]++;
	} else {
		k.out[age(it->second)]++;
		it->second = frame;
	}
	if (auto [it, added] = d.all_keys[kind & 3u].try_emplace(all_key, frame); added) {
		k.all[3]++;
	} else {
		k.all[age(it->second)]++;
		it->second = frame;
	}
	if (auto [it, added] = d.last_in.try_emplace(program, in_key); !added) {
		k.last_same += it->second == in_key ? 1u : 0u;
		it->second = in_key;
	}
	const auto now = std::chrono::steady_clock::now();
	if (now - d.last < std::chrono::seconds(2)) return;
	d.last = now;
	static const char* const names[] = {"draw stages", "plain compute", "split passes", "other linked"};
	for (uint32_t i = 0; i < 4u; ++i) {
		auto& s = d.kinds[i];
		if (s.lookups != 0u) {
			std::fprintf(stderr,
			             "[diag] reuse by content 2s: %s: %llu lookups (%llu images, %llu samplers; %llu with table descriptors, %llu "
			             "without a walk); input key seen this frame %llu, last frame %llu, earlier %llu, new %llu; of the hits %llu "
			             "gave another result (%llu with tables; hits with tables %llu); same input as the program's last lookup "
			             "%llu; result key this frame %llu, last frame %llu, earlier %llu, new %llu; full key (with buffers) this frame "
			             "%llu, last frame %llu, earlier %llu, new %llu; kept %zu inputs, %zu results; lookup %.1f ms (module search "
			             "%.1f ms, %llu candidates compared)\n",
			             names[i], (unsigned long long)s.lookups, (unsigned long long)s.images, (unsigned long long)s.samplers,
			             (unsigned long long)s.tables, (unsigned long long)s.no_scratch, (unsigned long long)s.in[0],
			             (unsigned long long)s.in[1], (unsigned long long)s.in[2], (unsigned long long)s.in[3],
			             (unsigned long long)s.in_other, (unsigned long long)s.in_other_tables, (unsigned long long)s.in_hit_tables,
			             (unsigned long long)s.last_same, (unsigned long long)s.out[0], (unsigned long long)s.out[1],
			             (unsigned long long)s.out[2], (unsigned long long)s.out[3], (unsigned long long)s.all[0],
			             (unsigned long long)s.all[1], (unsigned long long)s.all[2], (unsigned long long)s.all[3], d.in_keys[i].size(),
			             d.out_keys[i].size(), s.find_ns / 1e6, s.search_ns / 1e6, (unsigned long long)s.candidates);
		}
		s = {};
		// Keys not seen for 120 frames are dropped.
		std::erase_if(d.in_keys[i], [&](const auto& entry) { return entry.second.frame + 120u < frame; });
		std::erase_if(d.out_keys[i], [&](const auto& entry) { return entry.second + 120u < frame; });
		std::erase_if(d.all_keys[i], [&](const auto& entry) { return entry.second + 120u < frame; });
	}
}

struct DiagRepeatEntry {
	uint64_t              walk = 0, resources = 0;
	std::vector<uint64_t> pages;
};
struct DiagRepeat {
	std::array<std::unordered_map<uint64_t, DiagRepeatEntry>, 2> now, previous;
	std::array<uint64_t, 2>                                      lookups {};
	std::unordered_map<uint64_t, uint64_t>                       page_hashes; // of the previous frame's end
	// Wherever the data lies this frame: (program, walked values), (program, resources) and single
	// descriptors (0 buffers, 1 images, 2 samplers) of this and the previous frame.
	std::array<std::unordered_set<uint64_t>, 2> now_values, previous_values, now_results, previous_results;
	std::array<std::unordered_set<uint64_t>, 3> now_descriptors, previous_descriptors;
	struct Relocated {
		uint64_t values = 0, results = 0;
	};
	std::array<Relocated, 2> relocated;
	std::array<uint64_t, 3>  descriptors {}, descriptors_known {};
	// Sums since the last report.
	struct Sums {
		uint64_t lookups = 0, keys = 0, repeated = 0, same_walk = 0, same_resources = 0, pages_unchanged = 0;
		uint64_t loads = 0;
	};
	std::array<Sums, 2> sums;
	uint64_t            frames = 0, pages = 0, pages_known = 0, pages_changed = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
DiagRepeat g_diag_repeat;

void DiagRepeatRecord(uint32_t kind, const void* program, const ShaderRecompiler::IR::SrtRuntime& runtime,
                      const ShaderRecompiler::IR::ResourceSnapshot& resources, std::vector<uint64_t>& loads) {
	auto& d = g_diag_repeat;
	d.lookups[kind]++;
	d.sums[kind].loads += loads.size();
	const uint64_t identity[] = {reinterpret_cast<uint64_t>(program), runtime.shader_base};
	auto key = XXH3_64bits(identity, sizeof(identity));
	key ^= XXH3_64bits(runtime.user_data.data(), runtime.user_data.size_bytes());
	auto& entry = d.now[kind][key];
	entry.walk  = XXH3_64bits(resources.flattened_srt.data(), resources.flattened_srt.size() * sizeof(uint32_t)) ^
	              XXH3_64bits(loads.data(), loads.size() * sizeof(uint64_t));
	const auto values = [](const std::vector<ShaderRecompiler::IR::DescriptorValue>& list) {
		return XXH3_64bits(list.data(), list.size() * sizeof(ShaderRecompiler::IR::DescriptorValue));
	};
	entry.resources = values(resources.buffers) ^ (values(resources.images) * 3u) ^ (values(resources.samplers) * 5u);
	const auto program_bits = reinterpret_cast<uint64_t>(program);
	const auto values_key   = program_bits ^ XXH3_64bits(resources.flattened_srt.data(), resources.flattened_srt.size() * sizeof(uint32_t));
	const auto results_key  = program_bits ^ entry.resources;
	d.relocated[kind].values += d.previous_values[kind].contains(values_key) ? 1u : 0u;
	d.relocated[kind].results += d.previous_results[kind].contains(results_key) ? 1u : 0u;
	d.now_values[kind].insert(values_key);
	d.now_results[kind].insert(results_key);
	if (kind == 0u) {
		const std::vector<ShaderRecompiler::IR::DescriptorValue>* lists[] = {&resources.buffers, &resources.images,
		                                                                      &resources.samplers};
		for (uint32_t type = 0; type < 3u; ++type) {
			for (const auto& value: *lists[type]) {
				if (std::ranges::all_of(value.dwords, [](uint32_t word) { return word == 0u; })) continue;
				const auto hash = XXH3_64bits(&value, sizeof(value));
				d.descriptors[type]++;
				d.descriptors_known[type] += d.previous_descriptors[type].contains(hash) ? 1u : 0u;
				d.now_descriptors[type].insert(hash);
			}
		}
	}
	for (auto& load: loads) load >>= 12u;
	std::ranges::sort(loads);
	loads.erase(std::unique(loads.begin(), loads.end()), loads.end());
	entry.pages = std::move(loads);
}
} // namespace

#ifdef KYTY_PGO_DUMP
extern "C" int __llvm_profile_write_file(void);
#endif

void PipelineCache::DiagFrameEnd() {
#ifdef KYTY_PGO_DUMP
	{
		// Profile-guided optimization, instrumented build (/DKYTY_PGO_DUMP with -fprofile-generate): the test
		// scripts end the emulator by killing it, which writes no profile, so the file C:/Dev/kyty_pgo_dump
		// (checked every 64 flips) writes it and removes the file. See kyty_tools/pgo_train.ps1.
		static uint32_t flips = 0;
		if ((++flips & 63u) == 0u && std::filesystem::exists("C:/Dev/kyty_pgo_dump")) {
			const int       result = __llvm_profile_write_file();
			std::error_code ec;
			std::filesystem::remove("C:/Dev/kyty_pgo_dump", ec);
			std::fprintf(stderr, "[pgo] profile written: %d\n", result);
			std::fflush(stderr);
		}
	}
#endif
	DiagReuseFrame();
	if (!DiagRepeatOn()) return;
	auto& d = g_diag_repeat;
	// The pages this frame's walks read, hashed now and compared with the previous frame's end.
	std::unordered_map<uint64_t, uint64_t> hashes;
	std::unordered_set<uint64_t>           changed;
	std::array<uint32_t, 1024>             words {};
	for (const auto& kind: d.now) {
		for (const auto& [key, entry]: kind) {
			for (const auto page: entry.pages) {
				if (hashes.contains(page)) continue;
				const bool read = ReadShaderGuestMemory(nullptr, page << 12u, words);
				const auto hash = read ? XXH3_64bits(words.data(), sizeof(words)) : 0u;
				hashes.emplace(page, hash);
				const auto before = d.page_hashes.find(page);
				if (before == d.page_hashes.end()) {
					changed.insert(page); // not read last frame: unknown, counted as changed
				} else {
					d.pages_known++;
					if (before->second != hash) {
						d.pages_changed++;
						changed.insert(page);
					}
				}
			}
		}
	}
	d.pages += hashes.size();
	for (uint32_t kind = 0; kind < 2u; ++kind) {
		auto& sums = d.sums[kind];
		sums.lookups += d.lookups[kind];
		sums.keys += d.now[kind].size();
		for (const auto& [key, entry]: d.now[kind]) {
			const auto before = d.previous[kind].find(key);
			if (before == d.previous[kind].end()) continue;
			sums.repeated++;
			if (before->second.walk != entry.walk) continue;
			sums.same_walk++;
			if (before->second.resources != entry.resources) continue;
			sums.same_resources++;
			if (std::ranges::none_of(entry.pages, [&](uint64_t page) { return changed.contains(page); }))
				sums.pages_unchanged++;
		}
		d.previous[kind] = std::move(d.now[kind]);
		d.now[kind].clear();
		d.lookups[kind] = 0;
		d.previous_values[kind]  = std::move(d.now_values[kind]);
		d.previous_results[kind] = std::move(d.now_results[kind]);
		d.now_values[kind].clear();
		d.now_results[kind].clear();
	}
	for (uint32_t type = 0; type < 3u; ++type) {
		d.previous_descriptors[type] = std::move(d.now_descriptors[type]);
		d.now_descriptors[type].clear();
	}
	d.page_hashes = std::move(hashes);
	d.frames++;
	if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
		const char* names[] = {"draw stages", "plain compute"};
		for (uint32_t kind = 0; kind < 2u; ++kind) {
			const auto& s = d.sums[kind];
			const auto  f = static_cast<double>(std::max<uint64_t>(d.frames, 1u));
			std::fprintf(stderr,
			             "[diag] frame repeat (%s, per frame over %llu frames): %.0f lookups, %.0f distinct program+user data, "
			             "%.0f also in the previous frame, %.0f with the same walk, %.0f with the same resources, "
			             "%.0f on unchanged pages; %.0f loads per lookup\n",
			             names[kind], (unsigned long long)d.frames, s.lookups / f, s.keys / f, s.repeated / f, s.same_walk / f,
			             s.same_resources / f, s.pages_unchanged / f,
			             s.lookups != 0 ? static_cast<double>(s.loads) / static_cast<double>(s.lookups) : 0.0);
		}
		std::fprintf(stderr, "[diag] frame repeat pages (per frame): %.0f read by walks, %.0f also read last frame, %.0f of those changed\n",
		             static_cast<double>(d.pages) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
		             static_cast<double>(d.pages_known) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
		             static_cast<double>(d.pages_changed) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)));
		for (uint32_t kind = 0; kind < 2u; ++kind) {
			std::fprintf(stderr, "[diag] frame repeat relocated (%s, per frame): %.0f lookups walked the same values as a lookup of "
			             "this program last frame, %.0f got the same resources\n", names[kind],
			             static_cast<double>(d.relocated[kind].values) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
			             static_cast<double>(d.relocated[kind].results) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)));
		}
		std::fprintf(stderr, "[diag] frame repeat descriptors (draw stages, per frame; seen last frame of all): buffers %.0f of %.0f, "
		             "images %.0f of %.0f, samplers %.0f of %.0f\n",
		             static_cast<double>(d.descriptors_known[0]) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
		             static_cast<double>(d.descriptors[0]) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
		             static_cast<double>(d.descriptors_known[1]) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
		             static_cast<double>(d.descriptors[1]) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
		             static_cast<double>(d.descriptors_known[2]) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)),
		             static_cast<double>(d.descriptors[2]) / static_cast<double>(std::max<uint64_t>(d.frames, 1u)));
		d.relocated   = {};
		d.descriptors = d.descriptors_known = {};
		d.sums   = {};
		d.frames = d.pages = d.pages_known = d.pages_changed = 0;
		d.last   = now;
	}
}

// Resolve stage: the draw the calling (resolve) thread is resolving; null on every other thread.
static thread_local PipelineCache::ResolvedDraw* t_resolve_draw = nullptr;

// Run-time switch (file C:/Dev/kyty_resolve_sections_off, checked every 2 s): the resolve thread only walks,
// as before, and the execution thread evaluates every resource section itself.
static bool ResolveSectionsEnabled() {
	static std::atomic<int64_t> checked {0};
	static std::atomic<bool>    off {false};
	const auto now = Common::CoarseNowNs();
	if (auto last = checked.load(std::memory_order_relaxed);
	    now - last > 2'000'000'000ll && checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
		std::error_code ec;
		off.store(std::filesystem::exists("C:/Dev/kyty_resolve_sections_off", ec), std::memory_order_relaxed);
	}
	return !off.load(std::memory_order_relaxed);
}

struct PipelineCache::PlanWriteScope {
	explicit PlanWriteScope(PipelineCache& cache): m_cache(cache) {
		if (m_cache.m_plan_write_depth++ == 0) {
			m_cache.m_program_mutex.lock();
			m_cache.m_plan_epoch.fetch_add(1, std::memory_order_relaxed);
		}
	}
	~PlanWriteScope() {
		if (--m_cache.m_plan_write_depth == 0) m_cache.m_program_mutex.unlock();
	}
	PlanWriteScope(const PlanWriteScope&)            = delete;
	PlanWriteScope& operator=(const PlanWriteScope&) = delete;
	PipelineCache& m_cache;
};

template <typename InputInfo>
const ShaderModule* PipelineCache::GetProgram(const ShaderParams& params, InputInfo& input_info,
                                              ShaderRecompiler::IR::PushData::Window& push_data) {
	const auto user_data = std::span(params.user_data).first(params.user_data_count);
	ShaderRecompiler::IR::SrtRuntime runtime {
	    .user_data                  = user_data,
	    .shader_base                = params.Base(),
	    .read_specialization_memory = ReadShaderGuestMemory,
	    .image_heap                 = m_image_heap,
	};
	ShaderRecompiler::CompileOptions options {.wave_size = input_info.wave_size};
	if constexpr (std::is_same_v<InputInfo, ShaderVertexInputInfo>) {
		options.stage            = input_info.logical_stage;
		options.input_info.vertex = &input_info;
		options.user_data_base   = 8;
		if (options.stage == ShaderType::Mesh ||
		    options.stage == ShaderType::TessellationControl) {
			options.user_data_base = 0;
		}
		if (options.stage == ShaderType::Mesh) {
			options.wave_size = input_info.mesh.wave_size;
		}
	} else if constexpr (std::is_same_v<InputInfo, ShaderPixelInputInfo>) {
		options.stage            = ShaderType::Pixel;
		options.input_info.pixel = &input_info;
	} else {
		static_assert(std::is_same_v<InputInfo, ShaderComputeInputInfo>);
		options.stage              = ShaderType::Compute;
		options.input_info.compute = &input_info;
		runtime.workgroup_counts   = input_info.workgroup_counts;
		runtime.call_table_generation = Rec().split_generation;
		runtime.indirect_args_address = input_info.indirect_args_address;
		runtime.indirect_thread_dimensions =
		    input_info.indirect_args_address != 0u && input_info.dispatch_thread_dimensions;
		runtime.indirect_group_size = {input_info.threads_num[0], input_info.threads_num[1],
		                               input_info.threads_num[2]};
	}
	Rec().lookup_key.stage           = options.stage;
	// (A compute shader with buffers left to the shader is another program: see RequestRuntimeBuffer.)
	Rec().lookup_key.hash            = options.stage == ShaderType::Compute
	                                       ? params.hash ^ ShaderRecompiler::IR::RuntimeBufferKey(params.hash)
	                                       : params.hash;
	Rec().lookup_key.user_data_count = params.user_data_count;
	// (The resolve thread works with a set of its own, on the GPU thread's programs.)
	Rec().lookup_key.recorder        = t_resolve_draw != nullptr ? 0u : g_gpu_recorder;
	Rec().lookup_key.split_target    = options.stage == ShaderType::Compute && Rec().split_pass != 0u
	                                   ? Rec().split_targets[Rec().split_pass - 1u]
	                                   : UINT64_MAX;
	BuildStageStaticKey(input_info, Rec().lookup_key.static_state);
	if (auto* const resolve = t_resolve_draw; resolve != nullptr) {
		// Resolve stage, on the resolve thread: walk this program's resources ahead. Programs with call tables
		// refresh their source first, and unknown programs translate: both happen when the draw executes.
		if (options.stage != ShaderType::Compute && resolve->count < resolve->stages.size()) {
			auto& stage = resolve->stages[resolve->count];
			bool  ok    = false;
			{
				const std::shared_lock lock(m_program_mutex);
				const auto             found = m_program_cache.find(Rec().lookup_key);
				if (found == m_program_cache.end() || found->second.call_source || found->second.skip_dispatch ||
				    !found->second.resource_plan.resource_tracking_complete) {
					m_resolve_unknown.fetch_add(1, std::memory_order_relaxed);
					return nullptr;
				}
				stage.program     = &found->second;
				stage.shader_base = runtime.shader_base;
				stage.user_data.assign(user_data.begin(), user_data.end());
				stage.epoch = m_plan_epoch.load(std::memory_order_relaxed);
				stage.taken = false;
				const ShaderRecompiler::IR::SrtRuntime walk_runtime {
				    .user_data                  = stage.user_data,
				    .shader_base                = runtime.shader_base,
				    .read_specialization_memory = ReadShaderGuestMemory,
				    .image_heap                 = m_image_heap,
				};
				ok = ShaderRecompiler::IR::PrewalkSrt(found->second.resource_plan, walk_runtime, stage.walk, true);
				if (!ok) m_resolve_bailed.fetch_add(1, std::memory_order_relaxed);
				// The resource sections that follow from the walk's results alone (no tables, heaps or keys).
				stage.premat.buffers = stage.premat.images = stage.premat.samplers = stage.premat.built = false;
				if (ok && ResolveSectionsEnabled()) {
					ShaderRecompiler::IR::PrematerializeResources(found->second.resource_plan, walk_runtime, stage.walk,
					                                              stage.premat);
					if (stage.premat.buffers) m_resolve_sections[0].fetch_add(1, std::memory_order_relaxed);
					if (stage.premat.images) m_resolve_sections[1].fetch_add(1, std::memory_order_relaxed);
					if (stage.premat.samplers) m_resolve_sections[2].fetch_add(1, std::memory_order_relaxed);
					if (stage.premat.built) m_resolve_sections[3].fetch_add(1, std::memory_order_relaxed);
				}
			}
			if (ok) {
				// What the walk loaded, for the check when the draw executes. Outside the lock: should a read fault
				// after all, it waits for the GPU thread, which may be waiting for that lock.
				const auto& reads = stage.walk.reads;
				stage.read_values.resize(reads.size());
				for (size_t i = 0; i < reads.size(); ++i) {
					if (ShaderRecompiler::IR::SrtWalkerGpuDirty(reads[i].first)) {
						ok = false;
						break;
					}
					stage.read_values[i] = *reinterpret_cast<const volatile uint32_t*>(reads[i].first);
				}
				if (ok) {
					resolve->count++;
					m_resolve_walked.fetch_add(1, std::memory_order_relaxed);
				} else {
					m_resolve_dirty.fetch_add(1, std::memory_order_relaxed);
				}
			}
		}
		return nullptr;
	}
	auto entry = m_program_cache.find(Rec().lookup_key);
	if (m_draw_scan) {
		// Draw look-ahead: queue this program's walk. Programs with call tables refresh their source
		// first, and unknown programs translate: both happen when the draw executes.
		if (entry != m_program_cache.end() && !entry->second.call_source && !entry->second.skip_dispatch &&
		    options.stage != ShaderType::Compute && m_draw_job_count < DrawWalkJobsMax &&
		    entry->second.resource_plan.resource_tracking_complete) {
			auto& job       = m_draw_jobs[m_draw_job_count++];
			job.program     = &entry->second;
			job.shader_base = runtime.shader_base;
			job.user_data.assign(user_data.begin(), user_data.end());
		}
		return nullptr;
	}
	const auto bind = [&](const ShaderModule& module) {
		input_info.stage = {.module = &module, .resources = &entry->second.resources};
		module.info.bindings.AdvancePushData(push_data, module.info.stage);
		return &module;
	};
	// Linked call programs read their link constants as user data after the guest's own.
	std::vector<uint32_t> linked_user_data;
	const auto use_link_constants = [&](const ShaderRecompiler::ShaderSource* source) {
		runtime.user_data = user_data;
		if (source != nullptr && source->linked && !source->decoded.instructions.empty()) {
			const auto& tail      = source->decoded.instructions.back();
			runtime.caller_end_pc = tail.pc + tail.word_count * 4u;
		}
		if (source == nullptr || !source->linked || source->linked->link_constants.empty()) return;
		linked_user_data.assign(user_data.begin(), user_data.end());
		linked_user_data.insert(linked_user_data.end(), source->linked->link_constants.begin(),
		                        source->linked->link_constants.end());
		if (const auto& decoded = source->linked->decoded; decoded.split_fingerprint != 0u) {
			// [diag] A/B at run time: the file C:\Dev\kyty_fingerprint_off turns the skipping off.
			static int64_t diag_checked = 0;
			static bool    diag_off     = false;
			if (const auto now = Common::CoarseNowNs();
			    now - diag_checked > 2'000'000'000ll) {
				diag_checked = now;
				diag_off     = std::filesystem::exists("C:/Dev/kyty_fingerprint_off");
			}
			const auto address = diag_off ? 0u : ShaderRecompiler::SplitFingerprintAddress();
			const auto slot    = user_data.size() + decoded.split_fingerprint_address;
			linked_user_data[slot]      = static_cast<uint32_t>(address);
			linked_user_data[slot + 1u] = static_cast<uint32_t>(address >> 32u);
		}
		runtime.user_data = linked_user_data;
	};
	bool source_changed = false;
	if (entry != m_program_cache.end()) {
		auto& cached = entry->second;
		if (cached.skip_dispatch) {
			// [diag] Upstream's unsupported-callable skip: report when (and how often) it fires.
			static std::atomic<uint32_t> diag_skips {0};
			const auto count = diag_skips.fetch_add(1) + 1u;
			if (count <= 5u || (count & (count - 1u)) == 0u) {
				const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
				    std::chrono::steady_clock::now().time_since_epoch()).count();
				std::fprintf(stderr, "[diag] callable skip: dispatch #%u of shader 0x%016llx t=%lld ms\n", count,
				             static_cast<unsigned long long>(params.hash), static_cast<long long>(ms));
				std::fflush(stderr);
			}
			return nullptr;
		}
		ShaderModule* module = nullptr;
		if (cached.call_source) {
			const auto diag_refresh_start = std::chrono::steady_clock::now();
			source_changed = cached.RefreshCallSource(runtime);
			m_split_diag.refresh += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - diag_refresh_start).count();
			use_link_constants(cached.call_source.get());
			// A linked version seen before: its plan (and usually its module) is still known.
			const auto diag_restore_start = std::chrono::steady_clock::now();
			if (source_changed && cached.RestoreLinkedPlan()) source_changed = false;
			m_split_diag.restore += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - diag_restore_start).count();
			if (Rec().split_prewalk) {
				// Collecting pre-walks: this pass's walk is queued; it dispatches later as usual.
				if (!source_changed && Rec().split_pass != 0u) {
					auto& job     = Rec().prewalk_jobs.emplace_back();
					job.program   = &cached;
					job.user_data.assign(runtime.user_data.begin(), runtime.user_data.end());
					job.runtime   = runtime;
				}
				return nullptr;
			}
			// A pre-walk of this dispatch with the same user data replaces the walk.
			const ShaderRecompiler::IR::SrtPrewalk* prewalk = nullptr;
			if (!source_changed && Rec().split_pass != 0u && cached.prewalk_generation == Rec().split_generation &&
			    cached.prewalk.ok && std::ranges::equal(cached.prewalk_user_data, runtime.user_data))
				prewalk = &cached.prewalk;
			cached.prewalk_generation = 0;
			const auto diag_find_start = std::chrono::steady_clock::now();
			if (!source_changed) module = cached.FindModule<true>(runtime, push_data, prewalk);
			m_split_diag.find += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - diag_find_start).count();
			if (Rec().split_pass == 0u) {
				m_split_diag.find0 += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - diag_find_start).count();
				m_split_diag.refresh0 += std::chrono::duration<double, std::milli>(diag_restore_start - diag_refresh_start).count();
			}
		} else {
			const auto* prewalk = m_draw_job_cursor < m_draw_job_count && options.stage != ShaderType::Compute
			                          ? TakeDrawWalk(cached, runtime) : nullptr;
			ShaderRecompiler::IR::ResourcePremat* premat = nullptr;
			if (prewalk == nullptr && m_use_resolved != nullptr && options.stage != ShaderType::Compute)
				prewalk = TakeResolvedWalk(cached, runtime, premat);
			if (DiagRepeatOn()) {
				std::vector<uint64_t> loads;
				ShaderRecompiler::IR::SrtWalkerDiagLoads(&loads);
				module = cached.FindModule<false>(runtime, push_data, prewalk);
				ShaderRecompiler::IR::SrtWalkerDiagLoads(nullptr);
				if (module != nullptr)
					DiagRepeatRecord(options.stage == ShaderType::Compute ? 1u : 0u, &cached, runtime, cached.resources, loads);
			} else {
				const bool may_yield = options.stage == ShaderType::Compute && Rec().split_pass == 0u && !Rec().split_prewalk &&
				                       ShaderRecompiler::IR::SrtWalkerYieldArmed();
				if (may_yield) ShaderRecompiler::IR::SrtWalkerAllowYield(true);
				module = cached.FindModule<false>(runtime, push_data, prewalk, premat);
				if (may_yield) {
					ShaderRecompiler::IR::SrtWalkerAllowYield(false);
					// The walk was abandoned: no module, and nothing to translate.
					if (ShaderRecompiler::IR::SrtWalkerYielded()) return nullptr;
				}
			}
		}
		if (module != nullptr) return bind(*module);
	}
	if (Rec().split_prewalk) return nullptr; // nothing is translated while collecting pre-walks
	CancelDrawWalks(); // translation replaces plans the queued walks may be using
	const PlanWriteScope plan_write(*this); // (and the resolve thread stays out of the program cache)

	options.shader_hash     = params.hash;
	options.user_data       = user_data;
	options.back_code       = params.back_code;
	options.dump_ir         = Config::GetShaderLogDirection() != Config::LogDirection::Silent;
	options.emit_debug_info = Config::GraphicsDebugDumpEnabled();
	ShaderRecompiler::ShaderSource source;
	if (entry == m_program_cache.end()) {
		DumpShader(params.code, fmt::format("original/{}_{:016x}.bin",
		                                    ShaderRecompiler::StageName(options.stage), params.hash));
		ShaderRecompiler::Decoder::TakeDecodeFailure();
		source = ShaderRecompiler::PrepareShaderSource(params.code, options);
		if (auto failure = ShaderRecompiler::Decoder::TakeDecodeFailure(); !failure.empty()) {
			// A dispatch whose program address holds no shader (seen in Wolverine's level loads):
			// skip it rather than exit. Other stages cannot be skipped yet.
			if (options.stage != ShaderType::Compute) EXIT("%s", failure.c_str());
			std::string words;
			for (size_t i = 0; i < std::min<size_t>(params.code.size(), 6u); ++i)
				words += fmt::format(" {:08x}", params.code[i]);
			std::fprintf(stderr, "[diag] skipping dispatches of CS addr=0x%016llx hash=0x%016llx: %s; code:%s\n",
			             static_cast<unsigned long long>(params.Base()), static_cast<unsigned long long>(params.hash),
			             failure.c_str(), words.c_str());
			m_program_cache.emplace(Rec().lookup_key, Program {.skip_dispatch = true});
			return nullptr;
		}
		if (source.unsupported_call_pc != UINT32_MAX) {
			PipelineCacheLog("!!! TEMPORARY COMPUTE DISPATCH SKIP !!! shader=0x{:016x} pc=0x{:08x} "
			                 "reason=unsupported GPU-selected callable target; rendering is incomplete",
			                 params.hash, source.unsupported_call_pc);
			m_program_cache.emplace(Rec().lookup_key, Program {.skip_dispatch = true});
			return nullptr;
		}
	}
	if (entry == m_program_cache.end() && options.stage == ShaderType::Compute && SplitTableCalls() &&
	    std::ranges::count_if(source.calls, &ShaderRecompiler::ShaderSource::Call::table) == 1) {
		// Pass 0 (the plain key) links the first function and keeps lanes with unlinkable targets.
		source.split_target = Rec().lookup_key.split_target == UINT64_MAX ? 0u : Rec().lookup_key.split_target;
	}
	auto* current = entry == m_program_cache.end() ? &source : entry->second.call_source.get();
	ShaderRecompiler::TranslateResult translated;
	if (current != nullptr) {
		if (!current->calls.empty()) {
			if (entry == m_program_cache.end()) ShaderRecompiler::RefreshShaderSource(*current, runtime);
			use_link_constants(current);
			// A material function that resource tracking cannot handle is left out and the program
			// relinked; a failure in this pass's own function or in the caller skips the dispatch.
			for (uint32_t attempt = 0;; ++attempt) {
				try {
					ShaderRecompiler::IR::RecoverableResourceTracking recoverable;
					translated = ShaderRecompiler::TranslateProgram(current->linked->decoded, options);
					break;
				} catch (const ShaderRecompiler::IR::ResourceTrackingFailure& failure) {
					const auto& functions = current->linked->decoded.linked_functions;
					const auto  blamed    = std::ranges::find_if(functions, [&](const auto& function) {
                        return failure.pc >= function.begin_pc && failure.pc < function.end_pc;
                    });
					const bool own_pass = blamed != functions.end() && current->split_target != UINT64_MAX &&
					                      current->split_target != 0u && blamed->address == current->split_target;
					std::fprintf(stderr, "[diag] %s; %s\n", failure.message.c_str(),
					             blamed == functions.end()
					                 ? "not in a material function: dispatch skipped"
					                 : (own_pass ? "in this pass's function: pass skipped"
					                             : fmt::format("leaving out material function 0x{:x} and relinking",
					                                           blamed->address).c_str()));
					std::fflush(stderr);
					if (blamed == functions.end() || attempt >= 16u) return nullptr;
					ShaderRecompiler::MarkFunctionUnlinkable(blamed->address);
					if (own_pass) {
						if (entry == m_program_cache.end())
							m_program_cache.emplace(Rec().lookup_key, Program {.skip_dispatch = true});
						else
							entry->second.skip_dispatch = true;
						return nullptr;
					}
					ShaderRecompiler::RefreshShaderSource(*current, runtime);
					use_link_constants(current);
				}
			}
			translated.program.source_reads = current->reads;
		} else {
			translated = ShaderRecompiler::TranslateProgram(current->decoded, options);
		}
	} else {
		translated = ShaderRecompiler::TranslateProgram(params.code, options);
	}
	if (entry == m_program_cache.end()) {
		auto retained = !source.calls.empty()
		                    ? std::make_unique<ShaderRecompiler::ShaderSource>(std::move(source))
		                    : nullptr;
		if (m_program_cache.size() + 1u >= ProgramCacheRoom) {
			static bool said = false;
			if (!said) std::fprintf(stderr, "[split] the program cache outgrew its reserved room: inserts can rehash\n");
			said = true;
		}
		entry = m_program_cache.emplace(Rec().lookup_key, Program {
		    .call_source   = std::move(retained),
		    .resource_plan = ShaderRecompiler::IR::ExtractResourcePlan(translated.program),
		}).first;
		auto& program = entry->second;
		std::fprintf(stderr, "[diag] program %s addr=0x%016llx hash=0x%016llx\n",
		             ShaderRecompiler::StageName(options.stage), static_cast<unsigned long long>(params.Base()),
		             static_cast<unsigned long long>(params.hash));
		std::fflush(stderr);
		const auto diag_fallbacks = ShaderRecompiler::IR::DiagSelectorFallbackCount();
		const auto diag_materialize_start = std::chrono::steady_clock::now();
		EXIT_IF(!ShaderRecompiler::IR::MaterializeResources(
		    program.resource_plan, runtime, program.resources, program.specialization));
		if (program.call_source) {
			std::fprintf(stderr, "[diag] program 0x%016llx: first materialization %lld ms\n",
			             static_cast<unsigned long long>(params.hash),
			             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
			                 std::chrono::steady_clock::now() - diag_materialize_start).count()));
			std::fflush(stderr);
		}
		if (ShaderRecompiler::IR::DiagSelectorFallbackCount() != diag_fallbacks) {
			std::fprintf(stderr, "[diag] shader 0x%016llx (%s) uses the selector fallback\n",
			             static_cast<unsigned long long>(params.hash), ShaderRecompiler::StageName(options.stage));
			std::fflush(stderr);
		}
		if (program.call_source) program.RememberLinkedPlan();
	} else if (source_changed) {
		entry->second.resource_plan = ShaderRecompiler::IR::ExtractResourcePlan(translated.program);
		entry->second.RememberLinkedPlan();
		if (const auto* module = entry->second.FindModule<true>(runtime, push_data)) {
			return bind(*module);
		}
	}
	const auto diag_compile_start = std::chrono::steady_clock::now();
	auto&      diag_module        = CompileModule(entry->second, entry->first, options, std::move(translated), push_data);
	if (entry->second.call_source) {
		std::fprintf(stderr, "[diag] program 0x%016llx: module compile %lld ms\n",
		             static_cast<unsigned long long>(params.hash),
		             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
		                 std::chrono::steady_clock::now() - diag_compile_start).count()));
		std::fflush(stderr);
	}
	return bind(diag_module);
}

PipelineCache::PipelineCache(GraphicContext&                         graphics,
                             ShaderRecompiler::IR::ImageHeapSource* image_heap,
                             const std::filesystem::path&           shader_store)
    : m_graphics(graphics), m_image_heap(image_heap),
      m_next_driver_cache_save(std::chrono::steady_clock::now() + DriverCacheSaveInterval) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	// A lookup keeps its iterator while its walk may hand the renderer to the other guest queue thread
	// (thread split), whose lookups insert: with room for this many programs no insert rehashes.
	m_program_cache.reserve(ProgramCacheRoom);
	InitializeDriverCache();
	LoadBufferLayouts();
	WarmUp(shader_store);
}

PipelineCache::~PipelineCache() {
	// Pipelines still being built use the device and the driver cache.
	for (auto& [id, pending]: m_pending_compute) m_compute_pipelines[id] = pending.get();
	m_pending_compute.clear();
	Save();
	auto destroy = [this](const auto& pipelines) {
		for (const auto& pipeline: pipelines | std::views::values) {
			m_graphics.device.destroyPipeline(pipeline.pipeline, nullptr);
			m_graphics.device.destroyPipelineLayout(pipeline.pipeline_layout, nullptr);
			m_graphics.device.destroyDescriptorSetLayout(pipeline.descriptor_set_layout, nullptr);
		}
	};
	destroy(m_graphics_pipelines);
	destroy(m_compute_pipelines);
	for (const auto& program: m_program_cache | std::views::values) {
		for (const auto& module: program.modules) {
			m_graphics.device.destroyShaderModule(module.module, nullptr);
		}
	}
	m_graphics.device.destroyPipelineCache(m_driver_cache, nullptr);
}

namespace {
// The driver cache passes 4 GiB (Wolverine: 4.28 GB after ten days of changing shader code), and
// Common::File reads and writes at most 4 GiB - 1 per call.
constexpr size_t DriverCacheChunk = size_t {1} << 30u;

size_t ReadDriverCacheBytes(Common::File& file, void* data, size_t size) {
	size_t done = 0;
	while (done < size) {
		const auto part = static_cast<uint32_t>(std::min(size - done, DriverCacheChunk));
		uint32_t   read = 0;
		file.Read(static_cast<uint8_t*>(data) + done, part, &read);
		done += read;
		if (read != part) break;
	}
	return done;
}

size_t WriteDriverCacheBytes(Common::File& file, const void* data, size_t size) {
	size_t done = 0;
	while (done < size) {
		const auto part    = static_cast<uint32_t>(std::min(size - done, DriverCacheChunk));
		uint32_t   written = 0;
		file.Write(static_cast<const uint8_t*>(data) + done, part, &written);
		done += written;
		if (written != part) break;
	}
	return done;
}
} // namespace

void PipelineCache::InitializeDriverCache() {
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty()) {
		return;
	}
	if (KYTY_BUILD != KYTY_BUILD_RELEASE) {
		PipelineCacheLog("Vulkan pipeline cache: disabled (non-Release build)");
		return;
	}
	m_driver_cache_path     = std::filesystem::path("_PipelineCache") / (title_id + ".bin");
	const auto path         = Common::PathToString(m_driver_cache_path);
	const bool cache_exists = Common::File::IsFileExisting(m_driver_cache_path);
	if (cache_exists) {
		PipelineCacheLog("Vulkan pipeline cache: loading {}", path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initializing {}", path);
	}
	std::vector<uint8_t> initial_data;
	if (cache_exists) {
		Common::File file(m_driver_cache_path, Common::File::Mode::Read);
		const auto   file_size = file.IsInvalid() ? 0 : file.Size();
		const auto   signature = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
		if (file_size >= signature.size() + sizeof(uint64_t)) {
			std::string cached_signature(signature.size(), '\0');
			uint64_t    payload_hash = 0;
			initial_data.resize(file_size - signature.size() - sizeof(payload_hash));
			const auto signature_read = ReadDriverCacheBytes(file, cached_signature.data(), cached_signature.size());
			const auto hash_read      = ReadDriverCacheBytes(file, &payload_hash, sizeof(payload_hash));
			const auto payload_read   = ReadDriverCacheBytes(file, initial_data.data(), initial_data.size());
			file.Close();
			if (signature_read != cached_signature.size() || hash_read != sizeof(payload_hash) ||
			    payload_read != initial_data.size() || cached_signature != signature ||
			    XXH3_64bits(initial_data.data(), initial_data.size()) != payload_hash) {
				initial_data.clear();
				PipelineCacheLog(
				    "Vulkan pipeline cache: invalidating {} (driver or data mismatch)",
				    path);
			}
		} else {
			file.Close();
			PipelineCacheLog("Vulkan pipeline cache: invalidating {} (invalid file size)", path);
		}
	}

	vk::PipelineCacheCreateInfo create {};
	create.initialDataSize = initial_data.size();
	create.pInitialData    = initial_data.empty() ? nullptr : initial_data.data();
	auto result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	if (result != vk::Result::eSuccess && !initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: driver rejected {} ({}); starting empty", path,
		                 vk::to_string(result));
		initial_data.clear();
		create.initialDataSize = 0;
		create.pInitialData    = nullptr;
		result = m_graphics.device.createPipelineCache(&create, nullptr, &m_driver_cache);
	}
	if (result != vk::Result::eSuccess) {
		PipelineCacheLog("Vulkan pipeline cache: disabled ({})", vk::to_string(result));
		m_driver_cache = nullptr;
		return;
	}
	m_driver_cache_loaded_size = initial_data.size();
	if (!initial_data.empty()) {
		PipelineCacheLog("Vulkan pipeline cache: loaded {:.2f} MB from {}",
		                 static_cast<double>(initial_data.size()) / 1'000'000.0, path);
	} else {
		PipelineCacheLog("Vulkan pipeline cache: initialized empty");
	}
}

void PipelineCache::LoadBufferLayouts() {
	const auto title_id = PipelineCacheTitleId();
	if (title_id.empty() || KYTY_BUILD != KYTY_BUILD_RELEASE) return;
	m_layouts_path = std::filesystem::path("_PipelineCache") / (title_id + ".layouts");
	using Record = ShaderRecompiler::IR::BufferLayoutRecord;
	std::vector<Record> records;
	if (Common::File::IsFileExisting(m_layouts_path)) {
		Common::File file(m_layouts_path, Common::File::Mode::Read);
		const auto   size = file.IsInvalid() ? 0 : file.Size();
		if (size != 0 && size % sizeof(Record) == 0 && size <= (64u << 20u)) {
			records.resize(size / sizeof(Record));
			uint32_t read = 0;
			file.Read(records.data(), static_cast<uint32_t>(size), &read);
			if (read != size) records.clear();
		}
		file.Close();
	}
	ShaderRecompiler::IR::ImportBufferLayouts(records);
	PipelineCacheLog("Buffer layout memory: {} records from {}", records.size(), Common::PathToString(m_layouts_path));
}

void PipelineCache::SaveBufferLayouts(bool force) {
	if (m_layouts_path.empty()) return;
	const auto now = std::chrono::steady_clock::now();
	if (!force && now < m_next_layouts_save) return;
	m_next_layouts_save = now + std::chrono::seconds(5);
	std::vector<ShaderRecompiler::IR::BufferLayoutRecord> records;
	if (!ShaderRecompiler::IR::ExportBufferLayouts(records) || records.empty()) return;
	if (!Common::File::CreateDirectories(m_layouts_path.parent_path())) return;
	auto temp_path = m_layouts_path;
	temp_path += ".tmp";
	Common::File file;
	uint32_t     written = 0;
	const auto   bytes   = static_cast<uint32_t>(records.size() * sizeof(records[0]));
	if (file.Create(temp_path)) file.Write(records.data(), bytes, &written);
	const bool flushed = !file.IsInvalid() && file.Flush();
	file.Close();
	std::error_code error;
	if (written == bytes && flushed) std::filesystem::rename(temp_path, m_layouts_path, error);
}

void PipelineCache::CheckpointDriverCache() {
	SaveBufferLayouts(false);
	if (m_driver_cache == nullptr) {
		return;
	}
	m_driver_cache_dirty = true;
	if (const auto now = std::chrono::steady_clock::now(); now >= m_next_driver_cache_save) {
		m_driver_cache_dirty     = false;
		m_next_driver_cache_save = now + DriverCacheSaveInterval;
		// The cache object is internally synchronized, so pipelines may be created meanwhile.
		m_store.Post([this] { WriteDriverCache(); });
	}
}

void PipelineCache::Save() {
	SaveBufferLayouts(true);
	m_store.Finish();
	if (m_driver_cache_dirty) {
		m_driver_cache_dirty = false;
		WriteDriverCache();
	}
}

void PipelineCache::WriteDriverCache() const {
	size_t               size = 0;
	vk::Result           result;
	std::vector<uint8_t> payload;
	for (uint32_t attempt = 0; attempt < 3; attempt++) {
		size   = 0;
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, nullptr);
		if (result != vk::Result::eSuccess || size == 0) {
			break;
		}
		payload.resize(size);
		result = m_graphics.device.getPipelineCacheData(m_driver_cache, &size, payload.data());
		if (result != vk::Result::eIncomplete) {
			break;
		}
	}
	if (result != vk::Result::eSuccess || size == 0) {
		PipelineCacheLog("Vulkan pipeline cache: save failed ({}, {:.2f} MB)",
		                 vk::to_string(result), static_cast<double>(size) / 1'000'000.0);
		return;
	}
	payload.resize(size);
	auto       prefix       = DriverCacheSignature(m_graphics.GetPhysicalDeviceProperties());
	const auto payload_hash = XXH3_64bits(payload.data(), payload.size());
	prefix.append(reinterpret_cast<const char*>(&payload_hash), sizeof(payload_hash));
	if (!Common::File::CreateDirectories(m_driver_cache_path.parent_path())) {
		PipelineCacheLog("Vulkan pipeline cache: failed to create cache directory");
		return;
	}
	auto temp_path = m_driver_cache_path;
	temp_path += ".tmp";
	Common::File file;
	size_t       prefix_written  = 0;
	size_t       payload_written = 0;
	if (file.Create(temp_path)) {
		prefix_written  = WriteDriverCacheBytes(file, prefix.data(), prefix.size());
		payload_written = WriteDriverCacheBytes(file, payload.data(), payload.size());
	}
	const bool flushed = !file.IsInvalid() && file.Flush();
	file.Close();
	const bool written = prefix_written == prefix.size() && payload_written == payload.size() && flushed;
	std::error_code error;
	// The driver exports only the entries valid for the current device features, so a run with other
	// features (an option that enables a Vulkan feature) would replace a large cache with a small one.
	// Keep the large one as .bak the first time a save is less than half of what was loaded.
	if (written && !m_driver_cache_backed_up && payload.size() * 2 < m_driver_cache_loaded_size) {
		m_driver_cache_backed_up = true;
		auto backup = m_driver_cache_path;
		backup += ".bak";
		std::error_code backup_error;
		std::filesystem::rename(m_driver_cache_path, backup, backup_error);
		PipelineCacheLog("Vulkan pipeline cache: kept the loaded {:.2f} MB cache as {} ({:.2f} MB to save)",
		                 static_cast<double>(m_driver_cache_loaded_size) / 1'000'000.0, Common::PathToString(backup),
		                 static_cast<double>(payload.size()) / 1'000'000.0);
	}
	if (written) {
		std::filesystem::rename(temp_path, m_driver_cache_path, error);
	}
	if (!written || error) {
		PipelineCacheLog("Vulkan pipeline cache: failed to write {}",
		                 Common::PathToString(m_driver_cache_path));
		return;
	}
	PipelineCacheLog("Vulkan pipeline cache: saved {:.2f} MB to {}",
	                 static_cast<double>(payload.size()) / 1'000'000.0,
	                 Common::PathToString(m_driver_cache_path));
}

void PipelineCache::GetGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state) {
	const auto& context           = command.GetRegisters();
	const auto& user_config       = command.GetUserConfig();
	const auto& sh                = context.GetShaderRegisters();
	const auto& vertex_regs       = command.GetShaders().GetVs();
	const auto& pixel_regs        = command.GetShaders().GetPs();
	auto&       vertex_info       = state.vertex_info;
	auto&       pixel_info        = state.ps_input_info;
	const bool  object_primitive_id = context.HasObjectPrimitiveIdOutput();
	const auto  write_mask          = context.GetRenderTargetMask() & sh.m_cbShaderMask;
	uint32_t    color_output_mask   = object_primitive_id ? 1u << 7u : 0;
	for (uint32_t index = 0; index < RENDER_COLOR_ATTACHMENTS_MAX; index++) {
		const auto slot = ShaderPixelExportTarget(sh.m_cbShaderMask, index);
		if (slot >= RENDER_COLOR_ATTACHMENTS_MAX) {
			break;
		}
		if (sh.target_output_mode[index] != 0 && render_target_mask_slot(write_mask, slot) != 0) {
			color_output_mask |= 1u << slot;
		}
	}
	const auto& db = sh.db_shader_control;
	// Without color outputs, a pixel shader still runs for its depth or coverage side effects.
	bool pixel_active =
	    pixel_regs.ps_regs.data_addr != 0 &&
	    (color_output_mask != 0 || db.shader_kill_enable || db.shader_z_export_enable ||
	     db.shader_mask_export_enable || db.shader_dual_export_enable ||
	     db.shader_execute_on_noop || sh.AlphaToMask());
	state.ps_active = pixel_active;
	const bool tess_active = user_config.GetPrimType() == Prospero::PrimitiveType::kPatch;
	std::array<ShaderParams, 3> vertex_params;
	if (tess_active) {
		if (t_resolve_draw != nullptr) return; // (its layout cache belongs to the GPU thread)
		// Guest geometry shaders run as host mesh shaders, which cannot follow tessellation.
		if ((context.GetShaderStages() & 0x20u) != 0) {
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(
				    "Warning: dropping tessellation draws with a geometry shader.\n");
			}
			return;
		}
		vertex_params = PrepareTessellationPrograms(vertex_regs, context, vertex_info);
		// Reflection decodes both programs; the key also covers the VGT fields in tess.
		const uint64_t layout_key[] = {vertex_params[0].hash, vertex_params[1].hash,
		                               uint64_t {sh.m_vgtLsHsConfig & 0xfff00u} << 32u |
		                                   sh.m_vgtTfParam};
		const auto [layout, inserted] = m_tess_layouts.try_emplace(
		    XXH3_64bits(layout_key, sizeof(layout_key)), vertex_info[0].tess);
		if (inserted) {
			ShaderRecompiler::AnalyzeTessellationPrograms(vertex_params[0].code,
			                                              vertex_params[1].code, layout->second);
			StoreLayout(layout->first, layout->second);
		}
		for (auto& stage: vertex_info) {
			stage.tess = layout->second;
		}
	} else {
		vertex_params[0] = PrepareProgram(vertex_regs, context, user_config, vertex_info[0]);
	}
	const bool mesh_active = vertex_info[0].logical_stage == ShaderType::Mesh;
	if (!tess_active && !mesh_active) {
		vertex_info[0].indirect_offsets = state.indirect_offsets;
		vertex_info[0].indirect_draw    = state.indirect_draw;
	}
	if (object_primitive_id) {
		// PA_CL_OBJPRIM_ID_CNTL = 2: VGT_OBJECT_ID plus the pipelined 32-bit primitive ID.
		EXIT_NOT_IMPLEMENTED(sh.m_paClObjprimIdCntl != 2u || !pixel_active ||
		                     (sh.m_vgtDrawPayloadCntl & 8u) == 0 ||
		                     (!mesh_active && user_config.GetPrimType() != Prospero::PrimitiveType::kTriList));
		const auto& target = context.GetRenderTarget(7);
		EXIT_NOT_IMPLEMENTED(Prospero::ResolveRenderTargetFormat(target.info.format,
		                                                       target.info.channel_type)
		                         .buffer_format != Prospero::BufferFormat::k32UInt);
	}
	if (mesh_active) {
		EXIT_NOT_IMPLEMENTED(!m_graphics.mesh_shader_enabled);
		auto& mesh              = vertex_info[0].mesh;
		mesh.output_primitive_id = object_primitive_id;
		// With a required subgroup size the host waves match the guest's; otherwise the driver
		// picks the mesh stage's wave size, which need not be the reported default.
		mesh.host_subgroup_size = m_graphics.mesh_required_subgroup_size != 0 ? m_graphics.mesh_required_subgroup_size
		                                                                       : m_graphics.subgroup_size;
		const auto& limits      = m_graphics.mesh_shader_properties;
		const auto  logical_threads =
		    mesh.threads_num[0] * mesh.threads_num[1] * mesh.threads_num[2];
		const auto host_threads = ((logical_threads + mesh.wave_size - 1u) / mesh.wave_size) *
		                          std::min(mesh.host_subgroup_size, mesh.wave_size);
		if (host_threads > limits.maxMeshWorkGroupInvocations ||
		    host_threads > limits.maxMeshWorkGroupSize[0] ||
		    mesh.max_vertices > limits.maxMeshOutputVertices ||
		    mesh.max_primitives > limits.maxMeshOutputPrimitives ||
		    mesh.lds_size_dwords * sizeof(uint32_t) > limits.maxMeshSharedMemorySize) {
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: dropping mesh draws the host does not support (shader 0x{:016x}).\n",
				    vertex_params[0].hash));
			}
			return;
		}
		// A task shader launches each record's groups and passes its draw parameters in a
		// payload beside the LDS, the allocation pair, the Layer array and the invalid-position
		// bit mask; without room for it, the CPU reads the records.
		// [diag] KYTY_DIAG_NO_TASK=1: the CPU reads every indirect mesh draw's records instead.
		static const bool diag_no_task = [] {
			const char* value = std::getenv("KYTY_DIAG_NO_TASK");
			return value != nullptr && value[0] == '1';
		}();
		if (state.indirect_draw && !diag_no_task &&
		    (mesh.lds_size_dwords + 2u + mesh.max_vertices + (mesh.max_vertices + 31u) / 32u +
		     ShaderRecompiler::IR::PushData::MeshTaskPayloadDwordCount) * sizeof(uint32_t) <=
		        limits.maxMeshPayloadAndSharedMemorySize) {
			vertex_info[0].indirect_offsets = state.indirect_offsets;
			vertex_info[0].indirect_draw    = true;
		}
	}
	// [diag] KYTY_DIAG_TASK_NO_PS=1: task draws (indirect mesh draws) run without their pixel shader.
	static const bool diag_task_no_ps = [] {
		const char* value = std::getenv("KYTY_DIAG_TASK_NO_PS");
		return value != nullptr && value[0] == '1';
	}();
	if (diag_task_no_ps && vertex_info[0].indirect_draw && pixel_active) {
		pixel_active    = false;
		state.ps_active = false;
	}
	ShaderParams pixel_params;
	if (pixel_active) {
		std::array<Prospero::ColorComponentMapping, RENDER_COLOR_ATTACHMENTS_MAX>
		    target_export_mapping {};
		for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
			const auto& rt = context.GetRenderTarget(slot);
			if ((color_output_mask & (1u << slot)) != 0 && rt.base.addr != 0) {
				target_export_mapping[slot] =
				    TextureGetRenderTargetFormat(m_graphics, rt.info.format, rt.info.channel_type,
				                                 rt.info.channel_order)
				        .export_mapping;
			}
		}
		pixel_params      = PrepareProgram(pixel_regs, sh, target_export_mapping, pixel_info);
		pixel_info.object_primitive_id = object_primitive_id;
		{
			// [diag] KYTY_DIAG_PS_TARGETS=1: each distinct pixel/target setup of mesh draws, once,
			// tagged task (indirect) or mesh (direct).
			static const bool diag_targets = [] {
				const char* value = std::getenv("KYTY_DIAG_PS_TARGETS");
				return value != nullptr && value[0] == '1';
			}();
			if (diag_targets && vertex_info[0].logical_stage == ShaderType::Mesh) {
				std::string key = fmt::format("{} ps=0x{:016x} wave={} colors=0x{:02x} z_export={} kill={} "
				                              "mask_export={} dual={} alpha_to_mask={} targets:",
				                              vertex_info[0].indirect_draw ? "task" : "mesh", pixel_params.hash,
				                              pixel_info.wave_size,
				                              color_output_mask, db.shader_z_export_enable ? 1 : 0,
				                              db.shader_kill_enable ? 1 : 0, db.shader_mask_export_enable ? 1 : 0,
				                              db.shader_dual_export_enable ? 1 : 0, sh.AlphaToMask() ? 1 : 0);
				for (uint32_t slot = 0; slot < RENDER_COLOR_ATTACHMENTS_MAX; slot++) {
					if ((color_output_mask & (1u << slot)) == 0) continue;
					const auto& rt = context.GetRenderTarget(slot);
					key += fmt::format(" {}:fmt={}/ch={}/blend={}", slot, static_cast<uint32_t>(rt.info.format),
					                   static_cast<uint32_t>(rt.info.channel_type),
					                   context.GetBlendControl(slot).enable ? 1 : 0);
				}
				static std::mutex                      diag_mutex;
				static std::unordered_set<std::string> diag_seen;
				std::lock_guard                        lock(diag_mutex);
				if (diag_seen.size() < 256u && diag_seen.insert(key).second) {
					std::fprintf(stderr, "[diag] ps targets: %s\n", key.c_str());
					std::fflush(stderr);
				}
			}
		}
		for (uint32_t export_index = 0; export_index < 8u; export_index++) {
			const auto slot = ShaderPixelExportTarget(pixel_info.target_shader_mask, export_index);
			if (slot >= 8u || pixel_info.target_output_mode[export_index] == 0u) continue;
			const auto& rt = context.GetRenderTarget(slot);
			const auto target_mask = render_target_mask_slot(context.GetRenderTargetMask(), slot);
			if (rt.base.addr == 0 || target_mask == 0u) continue;
			if (rt.info.channel_type == Prospero::ChannelType::kUInt) {
				pixel_info.target_uint_mask |= 1u << export_index;
			} else if (rt.info.channel_type == Prospero::ChannelType::kSInt) {
				pixel_info.target_sint_mask |= 1u << export_index;
			}
			const auto format = Prospero::ResolveRenderTargetFormat(rt.info.format, rt.info.channel_type);
			if (format.buffer_format != Prospero::BufferFormat::k11_11_10UNorm) continue;
			const auto mapping = pixel_info.target_export_mapping[export_index];
			const auto shader_mask = render_target_mask_slot(pixel_info.target_shader_mask, slot);
			const bool blend = context.GetBlendControl(slot).enable && !rt.info.blend_bypass;
			if (blend || (mapping.ApplyMask(target_mask) & 7u) != 7u ||
			    (mapping.ApplyMask(shader_mask) & 7u) != 7u ||
			    pixel_info.target_output_mode[export_index] != 9u) {
				EXIT("unsupported packed UNorm render-target export: slot=%u export=%u mode=%u "
				     "target_mask=0x%x shader_mask=0x%x mapping=0x%02x blend=%u\n",
				     slot, export_index, pixel_info.target_output_mode[export_index], target_mask,
				     shader_mask, mapping.packed, static_cast<uint32_t>(blend));
			}
			pixel_info.target_packed_unorm_mask |= 1u << export_index;
			pixel_info.target_round_mode |= static_cast<uint8_t>(rt.info.round_mode) << export_index;
		}
		if (!mesh_active && !tess_active && Prospero::IsRectList(user_config.GetPrimType())) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::Rectangle;
		} else if (context.GetModeControl().provoking_vtx_last) {
			pixel_info.parameter_mode = ShaderPixelParameterMode::LastVertex;
		} else {
			pixel_info.parameter_mode = ShaderPixelParameterMode::FirstVertex;
		}
		const auto& blend = context.GetBlendControl(0);
		pixel_info.dual_source_blending =
		    blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		    (BlendFactorIsDualSource(blend.color_srcblend) ||
		     BlendFactorIsDualSource(blend.color_destblend) ||
		     (blend.separate_alpha_blend && (BlendFactorIsDualSource(blend.alpha_srcblend) ||
		                                     BlendFactorIsDualSource(blend.alpha_destblend))));
		if (pixel_info.dual_source_blending) {
			// MRT1 supplies the second blend source for target 0; blended targets are not integer.
			pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
			pixel_info.target_export_mapping[1] = pixel_info.target_export_mapping[0];
			pixel_info.target_uint_mask &= ~2u;
			pixel_info.target_sint_mask &= ~2u;
		} else if (blend.enable && !context.GetRenderTarget(0).info.blend_bypass &&
		           pixel_info.target_output_mode[0] != 0 && pixel_info.target_output_mode[0] != 7 &&
		           std::all_of(std::begin(pixel_info.target_output_mode) + 1,
		                       std::end(pixel_info.target_output_mode),
		                       [](uint8_t mode) { return mode == 0; })) {
			switch (ClassifyBlendMapping(blend, pixel_info.target_export_mapping[0])) {
				case BlendMappingSupport::SourceAlpha:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlpha;
					break;
				case BlendMappingSupport::SourceAlphaOne:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaOne;
					break;
				case BlendMappingSupport::SourceAlphaZero:
					pixel_info.alpha_blend_source = ShaderAlphaBlendSource::SourceAlphaZero;
					break;
				default: break;
			}
			if (pixel_info.alpha_blend_source != ShaderAlphaBlendSource::None) {
				pixel_info.dual_source_blending     = true;
				pixel_info.target_output_mode[1]    = pixel_info.target_output_mode[0];
				pixel_info.target_export_mapping[1] = {};
			}
		}
	}
	auto&       last_stage   = vertex_info[tess_active ? 2u : 0u];
	const auto& clip_control = context.GetClipControl();
	if (clip_control.clip_disable) {
		const auto& viewport = context.GetScreenViewport().viewports[0];
		const auto& limits   = m_graphics.GetPhysicalDeviceProperties().limits;
		auto&       clip     = last_stage.clip_space;
		clip.scale[0]        = viewport.xscale;
		clip.scale[1]        = viewport.yscale;
		clip.offset[0]       = viewport.xoffset;
		clip.offset[1]       = viewport.yoffset;
		clip.half_extent[0] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[0], 16384u)) * 0.5f;
		clip.half_extent[1] =
		    static_cast<float>(std::min(limits.maxViewportDimensions[1], 16384u)) * 0.5f;
		clip.enabled = true;
	} else if (clip_control.user_clip_planes != 0) {
		// CLIP_DISABLE also disables user planes. How they combine with shader clip and cull
		// distances is unverified; draw push constants only reach VS/mesh and PS, and the
		// generated RECTLIST stages do not forward clip distances.
		EXIT_NOT_IMPLEMENTED((last_stage.pa_cl_vs_out_cntl & 0xffffu) != 0 || tess_active ||
		                     Prospero::IsRectList(user_config.GetPrimType()));
		last_stage.user_clip_planes = clip_control.user_clip_planes;
	}
	{
		// [diag] KYTY_DIAG_SKIP_DRAW=11d0134500,... skips every draw that uses a vertex, mesh,
		// tessellation or pixel shader at one of those guest addresses (hex, 0x optional).
		// A null first vertex module makes PrepareDrawRenderState drop the draw.
		static const std::vector<uint64_t> skip_addresses = [] {
			std::vector<uint64_t> list;
			const char*           value = std::getenv("KYTY_DIAG_SKIP_DRAW");
			while (value != nullptr && *value != '\0') {
				char* end     = nullptr;
				const auto address = std::strtoull(value, &end, 16);
				if (end == value) break;
				list.push_back(address);
				std::fprintf(stderr, "[diag] skip-draw: will skip draws using the shader at 0x%016llx\n",
				             static_cast<unsigned long long>(address));
				value = *end == ',' ? end + 1 : end;
			}
			std::fflush(stderr);
			return list;
		}();
		if (!skip_addresses.empty()) {
			const auto listed = [&](const ShaderParams& params) {
				return std::ranges::find(skip_addresses, params.Base()) != skip_addresses.end();
			};
			uint64_t matched = 0;
			for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) {
				if (listed(vertex_params[i])) matched = vertex_params[i].Base();
			}
			if (pixel_active && listed(pixel_params)) matched = pixel_params.Base();
			if (matched != 0) {
				vertex_info[0].stage.module = nullptr;
				static std::atomic<uint32_t> skipped {0};
				const auto count = skipped.fetch_add(1) + 1u;
				if (count <= 5u || (count & (count - 1u)) == 0u) {
					std::fprintf(stderr, "[diag] skip-draw: skipped draw #%u (shader at 0x%016llx, %s)\n",
					             count, static_cast<unsigned long long>(matched),
					             mesh_active ? "mesh" : tess_active ? "tessellation" : "vertex");
					std::fflush(stderr);
				}
				return;
			}
		}
	}
	auto push_data = ShaderRecompiler::IR::PushData::GraphicsWindow(
	    mesh_active, object_primitive_id, last_stage.user_clip_planes);
	if (m_draw_scan || t_resolve_draw != nullptr) {
		// Draw look-ahead: the lookups queue the stages' walks, in the order execution takes them.
		if (pixel_active) GetProgram(pixel_params, pixel_info, push_data);
		for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) GetProgram(vertex_params[i], vertex_info[i], push_data);
		vertex_info[0].stage.module = nullptr;
		return;
	}
	if (pixel_active) {
		const auto& pixel_module = *GetProgram(pixel_params, pixel_info, push_data);
		for (const auto& output: pixel_module.info.info.outputs) {
			if (output.kind == ShaderRecompiler::IR::StageOutputKind::Mrt ||
			    output.kind == ShaderRecompiler::IR::StageOutputKind::ObjectPrimitiveId) {
				state.mrt_mask |= 1u << output.location;
			}
		}
		state.mrt_mask &= color_output_mask;
	}
	for (uint32_t i = 0; i < (tess_active ? 3u : 1u); i++) {
		GetProgram(vertex_params[i], vertex_info[i], push_data);
	}
}

const ShaderModule* PipelineCache::GetComputeProgram(const HW::ComputeShaderInfo& regs,
                                                     ShaderComputeInputInfo&      input_info) {
	const auto diag_program_start = std::chrono::steady_clock::now();
	struct DiagProgramTime {
		std::chrono::steady_clock::time_point start;
		double&                               total;
		~DiagProgramTime() {
			total += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		}
	} diag_program_time {diag_program_start, m_split_diag.program};
	input_info.host_subgroup_size = m_graphics.SupportsComputeWave64() ? 64u : 32u;
	{
		// [diag] Compute program lookups per 2 s: all, and those of split passes 1..N.
		static uint64_t all = 0, passes = 0;
		static auto     last = std::chrono::steady_clock::now();
		all++;
		if (Rec().split_pass != 0u) passes++;
		if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] compute program lookups 2s: %llu, of split passes %llu\n",
			             (unsigned long long)all, (unsigned long long)passes);
			all = passes = 0;
			last = now;
		}
	}
	const auto diag_prepare_start = std::chrono::steady_clock::now();
	const auto        params      = PrepareProgram(regs, input_info);
	m_split_diag.prepare += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - diag_prepare_start).count();
	{
		// [diag] KYTY_DIAG_SKIP_CS=11d0288800,11d04f8800,... skips every dispatch of the compute
		// shaders at those guest addresses (hex, 0x optional), to find the one that hangs the GPU.
		static const std::vector<uint64_t> skip_addresses = [] {
			std::vector<uint64_t> list;
			const char*           value = std::getenv("KYTY_DIAG_SKIP_CS");
			while (value != nullptr && *value != '\0') {
				char* end     = nullptr;
				const auto address = std::strtoull(value, &end, 16);
				if (end == value) break;
				list.push_back(address);
				std::fprintf(stderr, "[diag] skip-cs: will skip compute shader at 0x%016llx\n",
				             static_cast<unsigned long long>(address));
				value = *end == ',' ? end + 1 : end;
			}
			std::fflush(stderr);
			return list;
		}();
		if (!skip_addresses.empty() &&
		    std::ranges::find(skip_addresses, params.Base()) != skip_addresses.end()) {
			static std::atomic<uint32_t> skipped {0};
			const auto count = skipped.fetch_add(1) + 1u;
			if (count <= 5u || (count & (count - 1u)) == 0u) {
				std::fprintf(stderr, "[diag] skip-cs: skipped dispatch #%u of shader at 0x%016llx\n", count,
				             static_cast<unsigned long long>(params.Base()));
				std::fflush(stderr);
			}
			return nullptr;
		}
	}
	input_info.lds_storage = input_info.lds_size_dwords * 4u >
	    m_graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
	ShaderRecompiler::IR::PushData::Window push_data;
	const auto diag_get_start = std::chrono::steady_clock::now();
	g_diag_in_split_pass = Rec().split_pass != 0u;
	const auto* module = GetProgram(params, input_info, push_data);
	g_diag_in_split_pass = false;
	m_split_diag.get_program += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - diag_get_start).count();
	if (Rec().split_pass == 0u && module != nullptr) {
		// [diag] Split dispatches whose user data equals the previous dispatch of the same program
		// (only those could reuse last frame's pass materialization).
		static std::unordered_map<uint64_t, std::vector<uint32_t>> last_user;
		static uint64_t same = 0, different = 0;
		static std::array<uint64_t, 64> changed_words {};
		static auto     last = std::chrono::steady_clock::now();
		const auto entry0 = m_program_cache.find(Rec().lookup_key);
		if (entry0 != m_program_cache.end() && entry0->second.call_source && entry0->second.call_source->split_target == 0u &&
		    !entry0->second.call_source->split_functions.empty()) {
			const std::vector<uint32_t> now_user(params.user_data.begin(), params.user_data.begin() + params.user_data_count);
			auto& prev = last_user[params.hash];
			if (prev == now_user) {
				same++;
			} else {
				different++;
				for (size_t i = 0; i < std::min(prev.size(), now_user.size()) && i < 64u; ++i)
					if (prev[i] != now_user[i]) changed_words[i]++;
			}
			prev = now_user;
			if (const auto t = std::chrono::steady_clock::now(); t - last > std::chrono::seconds(2)) {
				std::string words;
				for (size_t i = 0; i < 64u; ++i)
					if (changed_words[i] != 0u) words += fmt::format(" {}:{}", i, changed_words[i]);
				std::fprintf(stderr, "[diag] split user data 2s: %llu same as last, %llu different; changed dwords:%s\n",
				             (unsigned long long)same, (unsigned long long)different, words.c_str());
				same = different = 0;
				changed_words = {};
				last = t;
			}
		}
	}
	if (Rec().split_pass == 0u) {
		// Pass 0 of a split table-call program names the passes that follow: one per function.
		Rec().split_targets.clear();
		Rec().split_hash = params.hash;
		const auto entry = m_program_cache.find(Rec().lookup_key);
		if (module != nullptr && !module->info.info.uses_gds && entry != m_program_cache.end() &&
		    entry->second.call_source && entry->second.call_source->split_target == 0u) {
			Rec().split_targets = entry->second.call_source->split_functions;
		}
	}
	{
		// [diag] KYTY_DIAG_SKIP_PASS=11d04bb900:3-7 skips the split passes 3..7 (inclusive) of the
		// compute shader at that guest address, to find the linked function that hangs the GPU.
		// With a '!' before the range (11d04bb900:!3-7) only those passes run.
		struct SkipPass {
			uint64_t address = 0;
			uint32_t first   = 1;
			uint32_t last    = 0;
			bool     invert  = false;
		};
		static const SkipPass skip = [] {
			SkipPass    result;
			const char* value = std::getenv("KYTY_DIAG_SKIP_PASS");
			if (value == nullptr) return result;
			char* end      = nullptr;
			result.address = std::strtoull(value, &end, 16);
			if (*end == ':') {
				result.invert = end[1] == '!';
				if (result.invert) ++end;
				result.first = static_cast<uint32_t>(std::strtoul(end + 1, &end, 10));
				result.last  = *end == '-' ? static_cast<uint32_t>(std::strtoul(end + 1, &end, 10)) : result.first;
			}
			std::fprintf(stderr, "[diag] skip-pass: will %s passes %u-%u of compute shader at 0x%016llx\n",
			             result.invert ? "run only" : "skip", result.first, result.last,
			             static_cast<unsigned long long>(result.address));
			std::fflush(stderr);
			return result;
		}();
		if (skip.address != 0 && params.Base() == skip.address) {
			if (Rec().split_pass == 0u) {
				static std::atomic<uint32_t> reported {0};
				const auto passes = static_cast<uint32_t>(1u + Rec().split_targets.size());
				if (reported.exchange(passes) != passes) {
					std::string targets;
					for (size_t i = 0; i < Rec().split_targets.size(); ++i)
						targets += fmt::format(" {}:{:x}", i + 1u, Rec().split_targets[i]);
					std::fprintf(stderr, "[diag] skip-pass: shader at 0x%016llx has %u passes:%s\n",
					             static_cast<unsigned long long>(skip.address), passes, targets.c_str());
					std::fflush(stderr);
				}
			}
			const bool in_range = Rec().split_pass >= skip.first && Rec().split_pass <= skip.last;
			if (in_range != skip.invert) return nullptr;
		}
	}
	{
		// [diag] KYTY_DIAG_SKIP_TARGET=1: the file C:/Dev/kyty_skiptarget.txt (polled every 0.5 s) holds the address
		// of a material function (hex); the split passes of that function are not run, in whatever split shader
		// calls it. Every function met is listed once ("[skiptarget] function ..."). To find, inside one scene,
		// the function that shades given pixels (a sweep with a screenshot per function).
		static const bool diag = [] {
			const char* value = std::getenv("KYTY_DIAG_SKIP_TARGET");
			return value != nullptr && value[0] == '1';
		}();
		if (diag && Rec().split_pass != 0u && Rec().split_pass <= Rec().split_targets.size()) {
			const auto                   target = Rec().split_targets[Rec().split_pass - 1u];
			static std::mutex            mutex;
			static std::vector<uint64_t> seen;
			static int64_t               checked = 0;
			static uint64_t              skipped = 0;
			std::scoped_lock             lock(mutex);
			if (std::find(seen.begin(), seen.end(), target) == seen.end()) {
				seen.push_back(target);
				std::fprintf(stderr, "[skiptarget] function 0x%llx (pass %u of the shader at 0x%llx)\n",
				             static_cast<unsigned long long>(target), Rec().split_pass,
				             static_cast<unsigned long long>(params.Base()));
				std::fflush(stderr);
			}
			if (const auto now = Common::CoarseNowNs(); now - checked > 500'000'000ll) {
				checked = now;
				skipped = 0;
				if (std::FILE* file = std::fopen("C:/Dev/kyty_skiptarget.txt", "r")) {
					char text[64] {};
					if (std::fgets(text, sizeof(text), file) != nullptr) skipped = std::strtoull(text, nullptr, 16);
					std::fclose(file);
				}
			}
			// (ffffffffffffffff: every function - to see what the passes as a whole contribute.)
			if (skipped != 0u && (target == skipped || skipped == ~uint64_t {0})) {
				static uint64_t count = 0;
				if ((++count & (count - 1u)) == 0u)
					std::fprintf(stderr, "[skiptarget] %llu passes not run so far (now 0x%llx)\n", (unsigned long long)count,
					             static_cast<unsigned long long>(target));
				return nullptr;
			}
		}
	}
	// HW_ID2 reads are translated with the graphics compute queue's values.
	EXIT_NOT_IMPLEMENTED(module != nullptr && input_info.async_compute &&
	                     module->info.info.reads_queue_id);
	return module;
}

PipelineCache::Pipeline& PipelineCache::GetGraphicsPipeline(const CommandBuffer&   command,
                                                            const DrawRenderState& state,
                                                            const DrawTargets&     targets) {
	const auto* colors        = targets.colors;
	const auto& depth         = targets.depth;
	const auto  vertex_info   = state.VertexStages();
	const auto& ps_input_info = state.ps_input_info;
	const auto& vs_input_info = vertex_info.front();
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Gfx)", profiler::colors::DeepOrangeA200);

	const bool ps_active    = state.ps_active;
	const bool tessellation = vertex_info.size() == 3;
	std::array<const ShaderModule*, 4> stages {};
	for (uint32_t i = 0; i < vertex_info.size(); i++) {
		stages[i] = vertex_info[i].stage.module;
	}
	if (ps_active) {
		stages[3] = ps_input_info.stage.module;
	}
	const bool mesh        = stages[0]->info.stage == ShaderType::Mesh;
	const auto color_count = targets.color_count;

	auto&             ctx = command.GetRegisters();

	const HW::ModeControl& mc = ctx.GetModeControl();

	GraphicsPipelineKey key {};
	for (uint32_t i = 0; i < stages.size(); i++) {
		if (stages[i] != nullptr) {
			key.stage_ids[i] = stages[i]->id;
		}
	}
	auto&    static_params      = key.static_params;
	auto&    rendering          = key.rendering;
	uint32_t attachment_samples = 0;
	for (uint32_t i = 0; i < color_count; i++) {
		const auto slot = colors[i].target_slot;
		EXIT_IF(slot >= RENDER_COLOR_ATTACHMENTS_MAX);
		rendering.color_count = std::max(rendering.color_count, slot + 1);
		EXIT_IF(!colors[i].image_id || colors[i].desc.view_info.format == vk::Format::eUndefined);
		static_params.color_mask[slot] = colors[i].export_mapping.ApplyMask(
		    render_target_mask_slot(ctx.GetRenderTargetMask(), colors[i].target_slot));
		if (colors[i].desc.info.guest_format == Prospero::BufferFormat::k11_11_10UNorm) {
			static_params.color_mask[slot] = 1u;
		}
		rendering.color_formats[slot] = colors[i].desc.view_info.format;
		if (attachment_samples == 0) {
			attachment_samples = colors[i].desc.info.samples;
		} else if (attachment_samples != colors[i].desc.info.samples) {
			EXIT("mixed color attachment sample counts are unsupported: %u and %u\n",
			     attachment_samples, colors[i].desc.info.samples);
		}
		const auto& rt                        = ctx.GetRenderTarget(colors[i].target_slot);
		const auto& bc                        = ctx.GetBlendControl(colors[i].target_slot);
		auto alpha_source = ShaderAlphaBlendSource::None;
		if (slot == 0 && ps_active) {
			alpha_source = ps_input_info.alpha_blend_source;
		}
		static_params.blend_enable[slot] = bc.enable && !rt.info.blend_bypass;
		if (static_params.blend_enable[slot] && alpha_source == ShaderAlphaBlendSource::None &&
		    ClassifyBlendMapping(bc, colors[i].export_mapping) != BlendMappingSupport::Direct) {
			static_params.blend_enable[slot] = false;
			static std::atomic_bool warned = false;
			if (!warned.exchange(true, std::memory_order_relaxed)) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "Warning: blending disabled for unsupported color mapping "
				    "(slot={} mapping=0x{:02x} color={}/{} alpha={}/{} separate={}).\n",
				    slot, colors[i].export_mapping.packed, bc.color_srcblend, bc.color_destblend,
				    bc.alpha_srcblend, bc.alpha_destblend, bc.separate_alpha_blend ? 1 : 0));
			}
		}
		if (static_params.blend_enable[slot]) {
			auto blend = bc;
			switch (alpha_source) {
				case ShaderAlphaBlendSource::SourceAlpha:
					blend.color_srcblend  = RemapSourceAlphaFactor(blend.color_srcblend);
					blend.color_destblend = RemapSourceAlphaFactor(blend.color_destblend);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::SourceAlphaOne:
				case ShaderAlphaBlendSource::SourceAlphaZero:
					// The second source carries the mapped source factor; its alpha stays logical Sa.
					blend.color_srcblend = static_cast<uint8_t>(Prospero::BlendFactor::kSrc1Color);
					blend.color_destblend =
					    static_cast<uint8_t>(Prospero::BlendFactor::kOneMinusSrc1Alpha);
					blend.separate_alpha_blend = false;
					break;
				case ShaderAlphaBlendSource::None: break;
			}
			static_params.color_srcblend[slot]       = blend.color_srcblend;
			static_params.color_comb_fcn[slot]       = blend.color_comb_fcn;
			static_params.color_destblend[slot]      = blend.color_destblend;
			static_params.separate_alpha_blend[slot] = blend.separate_alpha_blend;
			if (blend.separate_alpha_blend) {
				static_params.alpha_srcblend[slot]  = blend.alpha_srcblend;
				static_params.alpha_comb_fcn[slot]  = blend.alpha_comb_fcn;
				static_params.alpha_destblend[slot] = blend.alpha_destblend;
			}
		}
	}
	const bool with_depth =
	    depth.desc.view_info.format != vk::Format::eUndefined && static_cast<bool>(depth.image_id);
	if (with_depth) {
		const auto aspects       = depth.desc.view_info.aspect;
		rendering.depth_format   = aspects & vk::ImageAspectFlagBits::eDepth
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		rendering.stencil_format = aspects & vk::ImageAspectFlagBits::eStencil
		                               ? depth.desc.view_info.format
		                               : vk::Format::eUndefined;
		if (attachment_samples == 0) {
			attachment_samples = depth.desc.info.samples;
		} else if (attachment_samples != depth.desc.info.samples) {
			EXIT("mixed color/depth sample counts are unsupported: %u and %u\n", attachment_samples,
			     depth.desc.info.samples);
		}
	}
	if (color_count == 0 && !with_depth) {
		attachment_samples = render_sample_count(ctx.GetAaConfig().msaa_num_samples);
		EXIT_IF(!static_cast<bool>(
		    m_graphics.GetPhysicalDeviceProperties().limits.framebufferNoAttachmentsSampleCounts &
		    vulkan_sample_count(attachment_samples)));
	}
	EXIT_IF(attachment_samples == 0 ||
	        vulkan_sample_count(attachment_samples) == vk::SampleCountFlagBits {});

	const auto& clip_control               = ctx.GetClipControl();
	static_params.negative_one_to_one      = !clip_control.dx_clip_space;
	static_params.depth_clip_enable        = clip_control.IsZClipEnabled();
	static_params.topology                 = state.topology;
	static_params.primitive_restart_enable = state.primitive_restart_enable;
	static_params.samples                  = attachment_samples;
	static_params.sample_shading_enable =
	    ps_active && attachment_samples > 1 && ps_input_info.ps_sample_shading;
	static_params.alpha_to_coverage_enable = ps_active && ctx.GetShaderRegisters().AlphaToMask();
	const bool rect_list = Prospero::IsRectList(command.GetUserConfig().GetPrimType());
	static_params.provoking_vtx_last = mc.provoking_vtx_last;
	static_params.polygon_mode =
	    ResolvePolygonMode(mc, !rect_list && mc.cull_front, !rect_list && mc.cull_back);
	if (tessellation) {
		static_params.patch_control_points = vs_input_info.tess.input_control_points;
	} else if (!mesh && static_params.topology == vk::PrimitiveTopology::ePatchList) {
		// Rectangle lists expand through generated tessellation stages.
		static_params.patch_control_points = 3;
	}

	if (!mesh) {
		EXIT_IF(vs_input_info.buffers_num < 0 ||
		        vs_input_info.buffers_num > ShaderVertexInputInfo::RES_MAX ||
		        vs_input_info.resources_num < 0 ||
		        vs_input_info.resources_num > ShaderVertexInputInfo::RES_MAX);
		key.vertex_input.binding_count   = static_cast<uint8_t>(vs_input_info.buffers_num);
		key.vertex_input.attribute_count = static_cast<uint8_t>(vs_input_info.resources_num);
		for (int binding = 0; binding < vs_input_info.buffers_num; binding++) {
			const auto& buffer = vs_input_info.buffers[binding];
			key.vertex_input.bindings[binding] = {.stride   = buffer.stride,
			                                      .instance = buffer.fetch_index != 0};
		}
		for (int attribute = 0; attribute < vs_input_info.resources_num; attribute++) {
			const auto binding = vs_input_info.resources_dst[attribute].buffer_index;
			EXIT_IF(binding < 0 || binding >= vs_input_info.buffers_num);
			key.vertex_input.attributes[attribute] = {
			    .offset = static_cast<uint32_t>(vs_input_info.resources[attribute].Base48() -
			                                    vs_input_info.buffers[binding].addr),
			    .binding = static_cast<uint8_t>(binding),
			    .format  = vs_input_info.resources[attribute].RawFormat(),
			};
		}
	}

	auto [iter, inserted] = m_graphics_pipelines.try_emplace(key);
	auto& pipeline        = iter->second;
	if (!inserted) {
		return pipeline;
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(vs_input_info);
		if (ps_active) {
			ShaderDbgDumpInputInfo(ps_input_info);
		}
	}

	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		const auto diag_start = std::chrono::steady_clock::now();
		CreatePipelineInternal(m_graphics, pipeline, key, stages, m_driver_cache);
		// [diag] Graphics pipeline creations by shader pair, every 2 s: which draws keep making
		// new pipelines in a steady scene.
		static std::unordered_map<std::string, std::pair<uint32_t, double>> diag_created;
		static auto diag_last = std::chrono::steady_clock::now();
		const auto  now       = std::chrono::steady_clock::now();
		auto&       entry     = diag_created[fmt::format("vs {:016x} ps {:016x} vsmod {} psmod {}",
		                                                 stages[0] ? stages[0]->info.shader_hash : 0u,
		                                                 stages[3] ? stages[3]->info.shader_hash : 0u,
		                                                 stages[0] ? stages[0]->id : 0u, stages[3] ? stages[3]->id : 0u)];
		entry.first++;
		entry.second += std::chrono::duration<double, std::milli>(now - diag_start).count();
		if (now - diag_last > std::chrono::seconds(2)) {
			diag_last = now;
			std::vector<std::pair<std::string, std::pair<uint32_t, double>>> top(diag_created.begin(), diag_created.end());
			std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
			uint32_t total = 0;
			double   ms    = 0;
			for (const auto& t: top) total += t.second.first, ms += t.second.second;
			std::string text;
			for (size_t i = 0; i < top.size() && i < 4u; ++i)
				text += fmt::format(" [{} x{} {:.0f}ms]", top[i].first, top[i].second.first, top[i].second.second);
			std::fprintf(stderr, "[diag] graphics pipelines created 2s: %u (%.0f ms) in %zu shader pairs;%s; cache %zu\n", total, ms,
			             top.size(), text.c_str(), m_graphics_pipelines.size());
			diag_created.clear();
		}
	}
	StorePipeline(key);
	CheckpointDriverCache();

	return pipeline;
}

bool PipelineCache::SplitPrewalkEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SPLIT_PREWALK");
		return value == nullptr || value[0] != '0';
	}();
	// [diag] Run-time A/B: the file C:/Dev/kyty_prewalk_off turns it off.
	static int64_t checked = 0;
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_prewalk_off");
	}
	return enabled && !off;
}

namespace {
// Worker threads for split-pass pre-walks. The GPU thread queues a batch, works on it too and waits.
class PrewalkPool {
public:
	PrewalkPool() {
		const auto count = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 3, 1, 6);
		for (int i = 0; i < count; ++i)
			std::thread([this] { Work(); }).detach();
	}
	void Run(size_t count, const std::function<void(size_t)>& job) {
		{
			std::scoped_lock lock(m_mutex);
			m_job   = &job;
			m_count = count;
			m_next.store(0);
			m_done  = 0;
			++m_epoch;
		}
		m_wake.notify_all();
		Drain();
		std::unique_lock lock(m_mutex);
		m_finished.wait(lock, [this] { return m_done == m_count; });
		m_job = nullptr;
	}

private:
	void Drain() {
		for (;;) {
			const auto index = m_next.fetch_add(1);
			if (index >= m_count) return;
			(*m_job)(index);
			std::scoped_lock lock(m_mutex);
			if (++m_done == m_count) m_finished.notify_all();
		}
	}
	void Work() {
		uint64_t seen = 0;
		for (;;) {
			{
				std::unique_lock lock(m_mutex);
				m_wake.wait(lock, [&] { return m_epoch != seen && m_job != nullptr; });
				seen = m_epoch;
			}
			Drain();
		}
	}
	std::mutex                         m_mutex;
	std::condition_variable            m_wake, m_finished;
	const std::function<void(size_t)>* m_job   = nullptr;
	size_t                             m_count = 0, m_done = 0;
	std::atomic<size_t>                m_next {0};
	uint64_t                           m_epoch = 0;
};
} // namespace

void PipelineCache::RunPrewalks() {
	if (Rec().prewalk_jobs.empty()) return;
	static PrewalkPool pool;
	// [diag] Pre-walks per 2 s, how many the GPU thread must repeat, and the time the batch took.
	static uint64_t diag_jobs = 0, diag_failed = 0;
	static double   diag_ms   = 0.0;
	static auto     diag_last = std::chrono::steady_clock::now();
	const auto      start     = std::chrono::steady_clock::now();
	const auto      generation = Rec().split_generation;
	// The jobs run on pool threads, which are no recorder: the caller's list, taken here.
	auto&           jobs       = Rec().prewalk_jobs;
	const std::function<void(size_t)> job = [&](size_t index) {
		auto& j = jobs[index];
		j.runtime.user_data = j.user_data;
		ShaderRecompiler::IR::PrewalkSrt(j.program->resource_plan, j.runtime, j.program->prewalk);
		j.program->prewalk_user_data = j.user_data;
		j.program->prewalk_generation = generation;
	};
	pool.Run(Rec().prewalk_jobs.size(), job);
	const auto now = std::chrono::steady_clock::now();
	diag_ms += std::chrono::duration<double, std::milli>(now - start).count();
	diag_jobs += Rec().prewalk_jobs.size();
	for (const auto& j: Rec().prewalk_jobs) diag_failed += j.program->prewalk.ok ? 0u : 1u;
	Rec().prewalk_jobs.clear();
	if (now - diag_last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] split pre-walks 2s: %llu walks, %llu left to the GPU thread, %.1f ms waiting\n",
		             (unsigned long long)diag_jobs, (unsigned long long)diag_failed, diag_ms);
		diag_jobs = diag_failed = 0;
		diag_ms   = 0.0;
		diag_last = now;
	}
}

// Opt-in for now: walking alone saves ~1 us per stage lookup (~2.5% of the GPU thread in Wolverine
// gameplay), which does not show as frame rate; it is the base for preparing more of a draw ahead.
// KYTY_DRAW_PREWALK=1, or at run time the file C:/Dev/kyty_drawprewalk_on (polled every 2 s).
bool PipelineCache::DrawPrewalkEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DRAW_PREWALK");
		return value != nullptr && value[0] == '1';
	}();
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_drawprewalk_on");
	}
	return enabled || on;
}

namespace {
// Worker threads for draw look-ahead walks. The GPU thread publishes a count and goes on; workers
// take indices in order and run them. A worker may arrive at an index late, or after the GPU thread
// has closed the batch: the job's state decides who owns it (PipelineCache::RunDrawWalk).
class DrawWalkPool {
public:
	explicit DrawWalkPool(std::function<void(size_t)> run): m_run(std::move(run)) {
		const auto count = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 3, 1, 6);
		for (int i = 0; i < count; ++i)
			std::thread([this] { Work(); }).detach();
	}
	void Publish(size_t count) {
		m_next.store(0);
		m_count.store(count);
		{
			std::scoped_lock lock(m_mutex);
			++m_epoch;
		}
		m_wake.notify_all();
	}
	void Stop() { m_count.store(0); }

private:
	[[nodiscard]] bool HasWork() const {
		return m_next.load(std::memory_order_relaxed) < m_count.load(std::memory_order_relaxed);
	}
	void Work() {
		uint64_t seen = 0;
		for (;;) {
			while (HasWork()) {
				const auto index = m_next.fetch_add(1);
				if (index < m_count.load()) m_run(index);
			}
			// Windows follow each other within microseconds while draws run: spin before sleeping.
			bool found = false;
			for (int spin = 0; spin < 4000 && !found; ++spin) {
				found = HasWork();
				if (!found) _mm_pause();
			}
			if (found) continue;
			std::unique_lock lock(m_mutex);
			m_wake.wait(lock, [&] { return m_epoch != seen; });
			seen = m_epoch;
		}
	}
	std::function<void(size_t)> m_run;
	std::mutex                  m_mutex;
	std::condition_variable     m_wake;
	std::atomic<size_t>         m_next {0}, m_count {0};
	uint64_t                    m_epoch = 0;
};

DrawWalkPool& GetDrawWalkPool(std::function<void(size_t)> run) {
	static DrawWalkPool pool(std::move(run));
	return pool;
}
} // namespace

// ---- Staged pipeline, resolve stage (pipelineCache.h) ----

const ShaderRecompiler::IR::SrtPrewalk* PipelineCache::TakeResolvedWalk(Program& program,
                                                                        const ShaderRecompiler::IR::SrtRuntime& runtime,
                                                                        ShaderRecompiler::IR::ResourcePremat*& premat) {
	premat  = nullptr;
	auto& d = m_resolve_diag;
	d.lookups++;
	if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
		std::fprintf(stderr,
		             "[diag] resolve 2s: resolve thread walked %llu stages (%llu bailed, %llu on a GPU-written page, %llu unknown or "
		             "call-table programs, %llu without a free slot); execution: %llu lookups, %llu used, %llu no match, %llu plan changed, "
		             "%llu on a GPU-written page, %llu read differently; plan epoch %llu\n",
		             (unsigned long long)m_resolve_walked.exchange(0), (unsigned long long)m_resolve_bailed.exchange(0),
		             (unsigned long long)m_resolve_dirty.exchange(0),
		             (unsigned long long)m_resolve_unknown.exchange(0), (unsigned long long)m_resolve_no_slot.exchange(0),
		             (unsigned long long)d.lookups, (unsigned long long)d.used, (unsigned long long)d.unmatched,
		             (unsigned long long)d.stale, (unsigned long long)d.dirty, (unsigned long long)d.changed,
		             (unsigned long long)m_plan_epoch.load(std::memory_order_relaxed));
		std::fprintf(stderr, "[diag] resolve sections 2s: stages with the section evaluated ahead: buffers %llu, images %llu, "
		             "samplers %llu, image specialization built %llu\n",
		             (unsigned long long)m_resolve_sections[0].exchange(0), (unsigned long long)m_resolve_sections[1].exchange(0),
		             (unsigned long long)m_resolve_sections[2].exchange(0), (unsigned long long)m_resolve_sections[3].exchange(0));
		d      = {};
		d.last = now;
	}
	auto& draw = *m_use_resolved;
	for (uint32_t i = 0; i < draw.count; ++i) {
		auto& stage = draw.stages[i];
		if (stage.taken || stage.program != &program || stage.shader_base != runtime.shader_base ||
		    !std::ranges::equal(stage.user_data, runtime.user_data)) {
			continue;
		}
		stage.taken = true;
		if (stage.epoch != m_plan_epoch.load(std::memory_order_relaxed) || !stage.walk.ok ||
		    stage.walk.scratch.size() != program.resource_plan.srt_scratch.size()) {
			d.stale++;
			return nullptr;
		}
		// Every load still reads the same, from a page the GPU has not written since (an operation between the
		// walk and this draw may have written what the walk read).
		const auto& reads = stage.walk.reads;
		for (size_t r = 0; r < reads.size(); ++r) {
			const auto address = reads[r].first;
			if (ShaderRecompiler::IR::SrtWalkerGpuDirty(address)) {
				d.dirty++;
				return nullptr;
			}
			if (*reinterpret_cast<const volatile uint32_t*>(address) != stage.read_values[r]) {
				d.changed++;
				return nullptr;
			}
		}
		d.used++;
		premat = &stage.premat;
		return &stage.walk;
	}
	d.unmatched++;
	return nullptr;
}

PipelineCache::ResolvedDraw* PipelineCache::ResolveGraphicsPrograms(const CommandBuffer& command, DrawRenderState& state) {
	if (!m_resolved_ring) m_resolved_ring = std::make_unique<ResolvedDraw[]>(ResolvedDrawRing);
	auto& draw = m_resolved_ring[m_resolved_next % ResolvedDrawRing];
	// Still with a draw that has not executed (the ring is larger than what is queued between the threads).
	if (draw.busy.load(std::memory_order_acquire)) {
		m_resolve_no_slot.fetch_add(1, std::memory_order_relaxed);
		return nullptr;
	}
	draw.count     = 0;
	draw.next      = nullptr;
	t_resolve_draw = &draw;
	GetGraphicsPrograms(command, state);
	t_resolve_draw = nullptr;
	if (draw.count == 0) return nullptr;
	draw.busy.store(true, std::memory_order_release);
	m_resolved_next++;
	return &draw;
}

void PipelineCache::ReleaseResolvedDraw(ResolvedDraw* draw) noexcept {
	while (draw != nullptr) {
		auto* const next = draw->next;
		draw->busy.store(false, std::memory_order_release);
		draw = next;
	}
}

void PipelineCache::LinkResolvedDraw(ResolvedDraw* draw, ResolvedDraw* next) noexcept {
	draw->next = next;
}

PipelineCache::ResolvedDraw* PipelineCache::NextResolvedDraw(ResolvedDraw* draw) noexcept {
	return draw != nullptr ? draw->next : nullptr;
}

// On a worker thread.
void PipelineCache::RunDrawWalk(size_t index) {
	auto&   job      = m_draw_jobs[index];
	uint8_t expected = DrawWalkJob::Pending;
	if (!job.state.compare_exchange_strong(expected, DrawWalkJob::Running)) return;
	const ShaderRecompiler::IR::SrtRuntime runtime {
	    .user_data                  = job.user_data,
	    .shader_base                = job.shader_base,
	    .read_specialization_memory = ReadShaderGuestMemory,
	    .image_heap                 = m_image_heap,
	};
	ShaderRecompiler::IR::PrewalkSrt(job.program->resource_plan, runtime, job.walk, true);
	job.state.store(DrawWalkJob::Done);
}

void PipelineCache::BeginDrawScan() {
	CancelDrawWalks();
	if (!m_draw_jobs) m_draw_jobs = std::make_unique<DrawWalkJob[]>(DrawWalkJobsMax);
	m_draw_scan = true;
}

void PipelineCache::EndDrawScan() {
	m_draw_scan       = false;
	m_draw_job_cursor = 0;
	auto& d = m_draw_walk_diag;
	d.scans++;
	// A couple of walks finish sooner on this thread than a worker wakes up.
	if (m_draw_job_count < 4u) {
		d.unpublished += m_draw_job_count;
		m_draw_job_count = 0;
		return;
	}
	d.jobs += m_draw_job_count;
	for (size_t i = 0; i < m_draw_job_count; ++i) m_draw_jobs[i].state.store(DrawWalkJob::Pending);
	GetDrawWalkPool([this](size_t index) { RunDrawWalk(index); }).Publish(m_draw_job_count);
}

void PipelineCache::CancelDrawWalks() {
	if (m_draw_job_count != 0 && !m_draw_scan) {
		GetDrawWalkPool([this](size_t index) { RunDrawWalk(index); }).Stop();
		for (size_t i = 0; i < m_draw_job_count; ++i) {
			auto&   job      = m_draw_jobs[i];
			uint8_t expected = DrawWalkJob::Pending;
			if (job.state.compare_exchange_strong(expected, DrawWalkJob::Closed)) continue;
			while (job.state.load() == DrawWalkJob::Running) _mm_pause();
			job.state.store(DrawWalkJob::Closed);
		}
	}
	m_draw_job_count  = 0;
	m_draw_job_cursor = 0;
	auto& d = m_draw_walk_diag;
	if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
		if (d.scans != 0)
			std::fprintf(stderr, "[diag] draw pre-walks 2s: %llu windows, %llu walks queued (+%llu in windows too small), "
			             "%llu used, %llu taken back before a worker started, %llu left to the GPU thread (bailed), "
			             "%llu lookups without a matching walk\n",
			             (unsigned long long)d.scans, (unsigned long long)d.jobs, (unsigned long long)d.unpublished,
			             (unsigned long long)d.used, (unsigned long long)d.self, (unsigned long long)d.failed,
			             (unsigned long long)d.unmatched);
		d      = {};
		d.last = now;
	}
}

// The walk queued for this lookup, once a worker has finished it; null when the GPU thread walks.
const ShaderRecompiler::IR::SrtPrewalk* PipelineCache::TakeDrawWalk(Program& program,
                                                                    const ShaderRecompiler::IR::SrtRuntime& runtime) {
	auto& d = m_draw_walk_diag;
	// Execution takes the walks in the order the scan queued them; a draw the scan saw differently
	// (or not at all) skips a few.
	for (size_t i = m_draw_job_cursor; i < m_draw_job_count && i < m_draw_job_cursor + 6u; ++i) {
		auto& job = m_draw_jobs[i];
		if (job.program != &program || job.shader_base != runtime.shader_base ||
		    !std::ranges::equal(job.user_data, runtime.user_data)) {
			continue;
		}
		m_draw_job_cursor = i + 1u;
		uint8_t expected  = DrawWalkJob::Pending;
		if (job.state.compare_exchange_strong(expected, DrawWalkJob::Closed)) {
			d.self++;
			return nullptr;
		}
		while (job.state.load() == DrawWalkJob::Running) _mm_pause();
		if (job.state.load() == DrawWalkJob::Done && job.walk.ok &&
		    job.walk.scratch.size() == program.resource_plan.srt_scratch.size()) {
			d.used++;
			return &job.walk;
		}
		d.failed++;
		return nullptr;
	}
	d.unmatched++;
	return nullptr;
}

bool PipelineCache::SplitPrefetchNeeded() const {
	return std::ranges::any_of(Rec().split_targets, [&](uint64_t target) {
		return !m_split_ready.contains({Rec().split_hash, target});
	});
}

void PipelineCache::PrefetchComputePipeline(const ShaderComputeInputInfo& input_info) {
	const auto& module = *input_info.stage.module;
	if (m_compute_pipelines.contains(module.id) || m_pending_compute.contains(module.id)) {
		return;
	}
	// Driver compiles of split passes are independent; keep a core or two for the emulator.
	static std::counting_semaphore<64> slots(
	    std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 2, 1, 64));
	// The module is copied: Program::modules may reallocate while the worker runs.
	m_pending_compute.emplace(module.id, std::async(std::launch::async, [this, copy = module] {
		slots.acquire();
		Pipeline pipeline;
		CreatePipelineInternal(m_graphics, pipeline, copy, m_driver_cache);
		slots.release();
		return pipeline;
	}));
}

bool PipelineCache::ComputePipelineReadyOrStart(const ShaderComputeInputInfo& input_info) {
	static const bool async = [] {
		const char* value = std::getenv("KYTY_ASYNC_PASS_COMPILE");
		const bool  on    = value != nullptr && value[0] == '1';
		if (on) std::fprintf(stderr, "[diag] KYTY_ASYNC_PASS_COMPILE=1: material passes build in the background and are "
		                             "skipped until ready. Rendering is incomplete and nondeterministic and skipped "
		                             "passes leave their outputs unwritten. For test runs only.\n");
		return on;
	}();
	const auto& module = *input_info.stage.module;
	if (!async || module.function_code.empty() || m_compute_pipelines.contains(module.id)) return true;
	static uint64_t skipped = 0;
	if (const auto pending = m_pending_compute.find(module.id); pending == m_pending_compute.end()) {
		PrefetchComputePipeline(input_info);
	} else if (pending->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
		return true;
	}
	if (++skipped % 100u == 1u) {
		std::fprintf(stderr, "[diag] async pass compile: %llu dispatches skipped so far, %zu builds pending\n",
		             static_cast<unsigned long long>(skipped), m_pending_compute.size());
	}
	return false;
}

PipelineCache::Pipeline& PipelineCache::GetComputePipeline(const ShaderComputeInputInfo& input_info) {
	KYTY_PROFILER_BLOCK("PipelineCache::CreatePipeline(Compute)", profiler::colors::RedA100);

	const auto& module = *input_info.stage.module;

	auto [iter, inserted] = m_compute_pipelines.try_emplace(module.id);
	auto& pipeline        = iter->second;
	if (Rec().split_pass != 0u) m_split_ready.emplace(Rec().split_hash, Rec().split_targets[Rec().split_pass - 1u]);
	if (!inserted) {
		return pipeline;
	}
	if (const auto pending = m_pending_compute.find(module.id); pending != m_pending_compute.end()) {
		pipeline = pending->second.get();
		m_pending_compute.erase(pending);
		CheckpointDriverCache();
		return pipeline;
	}

	if (graphics_debug_dump_enabled()) {
		ShaderDbgDumpInputInfo(input_info);
	}

	{
		Common::DebugCounters::ScopedTimer timer(Common::DebugCounters::Counter::PipelinesCreated,
		                                         Common::DebugCounters::Counter::PipelineCreateNs,
		                                         Common::DebugCounters::Peak::PipelineCreateNs);
		CreatePipelineInternal(m_graphics, pipeline, module, m_driver_cache);
	}
	CheckpointDriverCache();

	return pipeline;
}
} // namespace Libs::Graphics
