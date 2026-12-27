# Wolverine work: notes, scripts and patch records

Saved on 2026-12-27 before the move from Windows to Linux. This branch has no
shared history with the source branches. It holds what lived outside the
repository. The code itself is on `wolverine-amd-fixes`.

## What is here

- `notes/` - the work notes. `kytyps5-wolverine-split-passes.md` is the full
  work log with the list of what was tried and ruled out. Its "STEP BACK
  2026-12-27" block at the top is the place to start. `MEMORY.md` is the index.
  `pengvin-linux-native-path.md` holds the findings on PengVIn and Victory
  Bogdy for the Linux path.
- `tools/` - the test and measurement scripts (PowerShell and Python) from
  `C:\Dev\kyty_tools`, plus the sources of the small helper programs
  (`gpuclock`, `sampler`, `spvval`). The scripts are written for Windows and
  use fixed paths under `C:\Dev`; on Linux they are a reference, not ready to
  run.
- `tools/patches/` - records of experiments that are not in the tree, each
  named with its result. `exp_bound_and_drop_tree_on_7ab1a0cf_2026-12-23.diff`
  is the content of the local throw-away branch of 2026-12-23.
- `untracked-sources/` - `ExecLiveness.cpp/.h`, which sat untracked in the
  source tree and was never part of a commit.

## What is not here

Built programs, logs, traces, GPU profiler captures, screenshots and the
pipeline cache. They were large and can be made again.

## Restoring the notes

The notes were kept as assistant memory files. To use them again, copy the
files in `notes/` into the memory folder of the project the new sessions run
in, and keep `MEMORY.md` as the index.
