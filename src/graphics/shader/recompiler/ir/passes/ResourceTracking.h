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

// Resolves native descriptor sources, plans their scalar reads, and assigns dense resource bindings.
void TrackResources(Program& program, const Decoder::Program& decoded, const CFG::Graph& native_cfg,
                    ShaderStageInputInfo input);

} // namespace Libs::Graphics::ShaderRecompiler::IR

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_RESOURCETRACKING_H_ */
