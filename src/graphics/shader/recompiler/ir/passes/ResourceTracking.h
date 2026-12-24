#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCETRACKING_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCETRACKING_H_

#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <string>

namespace Libs::Graphics::ShaderRecompiler::IR {

// Thrown instead of exiting while RecoverableResourceTracking is alive on this thread, so a
// material program that cannot be tracked can leave out the function at `pc`.
struct ResourceTrackingFailure {
	uint32_t    pc = 0;
	std::string message;
};

class RecoverableResourceTracking {
public:
	RecoverableResourceTracking();
	~RecoverableResourceTracking();
	RecoverableResourceTracking(const RecoverableResourceTracking&)            = delete;
	RecoverableResourceTracking& operator=(const RecoverableResourceTracking&) = delete;
	[[nodiscard]] static bool Active();

private:
	bool m_previous = false;
};

// Run-time buffers. A buffer's V# is normally evaluated on the CPU (the SRT walker) and the buffer bound. When
// the V# is formed from memory a shader writes, that evaluation waits for the GPU at every dispatch (Wolverine:
// one compute shader, 460 waits a second, for an offset that hardly ever changes). On request such a buffer is
// left to the shader instead: its loads read by address with the V# as shader values (ResourceKind::
// IndirectBuffer, the path GPU-selected descriptors already take), and the walker no longer needs the V#.
// Only read-only buffers whose loads that path supports. Requests are made at run time (SrtWalker.cpp); a
// shader with requests is another program to the pipeline cache (RuntimeBufferKey goes into its key).
// True if the request is new.
bool RequestRuntimeBuffer(uint64_t shader_hash, uint32_t first_use_pc);
// Flat DWORDs by address: the walker leaves a load that only fills flat slots to the GPU, and the renderer copied
// the DWORD into the uploaded table in front of the dispatch (a copy between two barriers: the GPU ran such
// dispatches one at a time). On request the shader reads the DWORD by address itself (ShaderInfo::flat_by_address).
// A request like RequestRuntimeBuffer's (another program to the pipeline cache). True if the request is new.
bool RequestFlatByAddress(uint64_t shader_hash);
// 0 without requests for the shader, else a value that changes with every new request.
[[nodiscard]] uint64_t RuntimeBufferKey(uint64_t shader_hash);

// Resolves native descriptor sources, plans their scalar reads, and assigns dense resource bindings.
void TrackResources(Program& program, const Decoder::Program& decoded, const CFG::Graph& native_cfg,
                    ShaderStageInputInfo input);

} // namespace Libs::Graphics::ShaderRecompiler::IR

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCETRACKING_H_ */
