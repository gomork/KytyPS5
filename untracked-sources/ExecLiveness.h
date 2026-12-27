#pragma once

#include <cstdint>

namespace Libs::Graphics::ShaderRecompiler::IR {

struct Program;

struct ExecLivenessStats {
	uint32_t selects    = 0; // Selects examined.
	uint32_t to_true    = 0; // Replaced by their true operand.
	uint32_t to_false   = 0; // Replaced by their false operand.
	uint32_t bdd_nodes  = 0;
	uint32_t rounds     = 0; // Sweeps until the observed lanes settled.
	bool     overflowed = false; // Gave up (formula too large); nothing was changed.
};

// EXEC is data in this IR: a VALU write is Select(exec, new, old), so every guest register keeps
// its value for inactive lanes and stays live to the end of the shader. This pass computes, for
// every value, the lanes that can ever observe it (as a boolean formula over the program's
// per-lane conditions) and replaces a select by one operand when no observing lane can take the
// other: the old value is then dead wherever the guest no longer reads it.
// KYTY_EXEC_LIVENESS=0 disables it.
ExecLivenessStats ResolveUnobservedSelects(Program& program);

} // namespace Libs::Graphics::ShaderRecompiler::IR
