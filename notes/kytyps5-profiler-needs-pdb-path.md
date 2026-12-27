---
name: kytyps5-profiler-needs-pdb-path
description: KytyPS5 sampling profiles need the build directory in the symbol path; the PDB is not next to the installed exe
metadata:
  node_type: memory
  type: reference
  originSessionId: da6037be-66e4-47e7-aded-79e39a6f68df
  modified: 2026-12-26T14:59:03.886Z
---

KytyPS5 profiling tools (`C:\Dev\kyty_tools\sampler\sampler.exe`, `dump.exe`, `domains.exe`, via `profile_now.ps1`)
take a symbol directory argument. The installed exe is `C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe`,
but its PDB is `C:\Dev\KytyPS5\_Build\windows\kyty_emulator.pdb` (one level up).

With only the install directory as the symbol path, functions without an exported name (static functions,
lambdas, anonymous-namespace code) are reported under the nearest exported neighbour — e.g. "std::vector<
BufferLayoutRecord>::_Emplace_reallocate 14%" or "std::vector<CountsAhead>::_Emplace_reallocate 39%" were
really MaterializeImpl / the split-pass code. Profiles from before 2026-12-26 have this flaw.

Pass `"<install dir>;C:\Dev\KytyPS5\_Build\windows"` as the symbol path (done in profile_now.ps1 on
2026-12-26; the other callers of the sampler tools still pass the install directory alone).

Related: [[kytyps5-wolverine-split-passes]]
