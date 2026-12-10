# Table calls: per-function linking with pointer-selected descriptors

Status: design, not implemented. Branch `wolverine-amd-fixes` has the first, per-entry version.

## The pattern (Wolverine, PPSA03671, shader `0x1a04c58a9fbc2052`)

A compute pass shades pixels by material. A waterfall loop picks one material id per
iteration and calls that material's function through a table:

```
2430  vcc_lo  = readfirstlane(v1)          ; material id still pending in this wave
2444  vcc_lo  = id << 4                     ; 16-byte entries
2448  s[8:11] = T# at [s12 + 144]           ; function table, reachable from user data
2454  s[8:11] = table[id]                  ; {function lo, hi, data pointer lo, hi}
2460  s[14:17] = s[8:11]
2470  S_SWAPPC_B64 s14, s14                ; s16:s17 = the material's data pointer D
```

Inside every function, each resource is reached through D in two levels:

```
S_LOAD_DWORDX4        s20, s16, 32        ; table V# = [D + k],     k in {0,16,32,48,64}
S_BUFFER_LOAD_DWORDX8 s20, s20, 224       ; image T# = table[224]   (constant offsets)
S_BUFFER_LOAD_DWORDX4 s28, s24, 32        ; sampler S# likewise
image_sample_lz v21, v23, s20, s28
```

Observed: 14 distinct functions, 2-47 entries, 28 distinct D in one arena
(`0x10_a0000070` .. `0x10_a019cdd0`). The table changes almost every frame as materials stream.

## Why the per-entry version does not scale

It links one copy of the function per entry with D as a constant, so the existing resource
tracking sees ordinary constant descriptors. Every table change then produces a different
~50k-instruction program: minutes of translation and compilation per new table version, and
hundreds of descriptor bindings (caps raised to 1024/512/256 to get there).

## Target design

1. **Link per function, not per entry.** The compare chain tests only the target address and
   branches to one shared copy per distinct function. s16:s17 keep the value loaded from the
   table. Linked code then depends only on the set of functions, which is stable while
   materials stream, so ordinary table changes no longer relink or recompile.
   (Change detection compares function addresses and code, not entry data.)

2. **Pointer-selected descriptors in resource tracking.** Teach `PlanIndirectDescriptors` a
   new planner for the shape

   ```
   descriptor = Read{4,8}(GetBufferResource(Read4(D + k)), c)    D = ReadConstBuffer(T, id*s + o)
   ```

   where `T` (the function table) is known before the dispatch and only `id` is GPU-chosen.
   The plan records: the table source and layout (as `TableRead` in `ShaderCalls.cpp`), `k`,
   `c` and the read width, and keys the descriptor by D (or by the table row).

3. **Materialization enumerates candidates at dispatch.** For every table entry, read D, then
   `[D + k]` (a V#), then the descriptor at `V# + c`, exactly as the per-entry version's walker
   does today with constants. Deduplicate descriptors and fill the existing indirect mapping
   (`flattened_srt`: key -> ordinal, binary search in the shader, as the selector fallback
   already does for sampler tables). Images and samplers become candidate arrays; buffers can
   use the device-address path (`TryMakeIndirectBuffer` / `IndirectBuffer`).

4. **Keys.** The shader can key the selection by the 64-bit D read from the table (stable
   across table reorders) or by the row index; D is preferable because the function copy is
   shared by entries in different rows.

## Status after the first implementation (commit 54468f66)

Done: per-function linking (14 copies, stable across data changes), buffered pointer planning in
`TryMakeNestedDescriptor` (with a child index, merge-Phi and native-CFG resolution of D), and
row-based candidates in materialization. The material shader passes resource tracking.

Blocking findings:

- The function table is large: 360000 rows (5.76 MB) in the first scene, of which the linker
  reads 64 KB. Row-based candidates (clamped to 4096 rows, or 256 x 256 with a texture index)
  take minutes per dispatch and give rows past the clamp the wrong descriptors.
- Keying by D (or by descriptor address, with `EmitIndirectResourceIndex`'s sorted search) fixes
  the per-row cost but not churn: `ResourceSpecialization` holds one entry per indirect candidate
  and each mapping's `indirect_mapping_offset`, so any change in the candidate set selects a new
  module, which re-translates and recompiles the program. Streaming materials change it often.
- The scalable path is the bindless image heap (`Image::heap`, `ImageHeapView`): specialization
  per image kind only, slots resolved at runtime. It currently maps one contiguous descriptor
  table per resource (`ImageHeapSource::Acquire`). Material descriptors live in per-material V#
  buffers, so the heap would need a region spanning them (if they share an arena) or support for
  many small regions, and samplers and buffers need equivalent treatment.

## Driver compile time (AMD RX 7900 XTX, Windows driver)

With per-function linking and the heap, the material shader materializes in ~12 ms and emits
SPIR-V in ~0.3 s, but `vkCreateComputePipelines` does not scale:

| Linked functions | SPIR-V words | Blocks / Phis | Driver compile |
|---|---|---|---|
| 1 | 248,626 | 2,655 / 4,797 | 34 s |
| 14 | 822,671 | 12,285 / 13,510 | > 30 min, unfinished |
| 14, `DISABLE_OPTIMIZATION` | same | same | > 29 min, unfinished |

SPIR-V grows linearly per function (~670 phis, ~360 selections each); the driver's code
generation for one huge function does not, and its optimizer is not the cause. Dropping
`NonUniform` for wave-uniform keys did not change it either. On the PS5 `S_SWAPPC_B64` is a real
call into separately compiled code; Vulkan compute has no function pointers, so inlining every
target is what breaks. Ray-tracing callable shaders would restore real calls but give no wave
guarantees, and the material functions and caller rely on readfirstlane waterfalls and
wave-relative LDS.

## Split passes (next)

Side effects of the material shader: 8 `IMAGE_STORE`s at the end of the caller, per-lane scratch
(`FLAT_STORE_DWORD`, 91) and wave-relative LDS (`DS_*_ADDTID`); no atomics, GDS or messages. So
the guest dispatch can run as several passes, each linking a few functions:

1. Buckets: function address -> bucket b of B (fixed B, about 2 functions per bucket). Pass b links
   only the functions of bucket b; its compile stays near the 1-function cost.
2. Lane kill: the compare chain's no-match path kills the active lanes (`V_MOV_B32 v<alive>, 1`
   on a VGPR the shader does not use; unknown targets are kept alive in pass 0 only). The
   translator initializes that VGPR to 0 at entry and ANDs every EXEC write (`SetExec`, and the
   `exec_lo` / `exec_hi` masks) with "alive", so a guest restore of a saved mask cannot revive a
   killed lane, and its later stores are masked off. Each pixel is then written by the pass that
   shades it.
3. Programs: the pipeline cache key gets the pass index; each pass has its own `ShaderSource`
   (linked with its bucket) and modules. The compute dispatch path issues the guest dispatch once
   per pass with that pass's program.
4. Risks: lanes without a material run (and store) in every pass, which is only correct if the
   output is not read back and modified; GPU cost of the shared part grows with B.

## Split passes: status (2026-12-10)

Implemented (default on; `KYTY_SPLIT_TABLE_CALLS=0` links every function into one program):

- One dispatch per linked function (`KYTY_SPLIT_GROUP=N` links N consecutive functions per pass).
  Pass 0 links the first group and keeps lanes whose target cannot be linked; the compare chain's
  no-match path kills every other lane (lane kill, see above).
- Pass pipelines missing at a dispatch compile on worker threads (cores - 2), also when a pass
  that dispatched before gets a new specialization.
- Address independence: the chain's target tests read their address words from link constants
  (extra user-data dwords after the program's own), so a function loaded elsewhere gives the
  same SPIR-V and the driver cache hits across runs.
- Dense sampler candidates are padded to a power of two of the table's slot count, so the
  specialization does not change as the game adds samplers.
- A relink that reproduces the active code keeps its resource plan (no retranslation).
- An empty buffer keeps its previous layout in the specialization.
- The call table is parsed, and its entries checked, once per dispatch for all passes.

Measured in Wolverine (RX 7900 XTX): first run compiles ~80-100 functions x 4 material shaders
(x3 for one of them, see buffer 20 below), 14 in parallel; later runs hit the driver cache. A
warm 12-pass material dispatch costs ~16 ms of CPU (was 0.8 s), mostly resource materialization.
The title screen runs at ~9 fps.

Open:
- Caller buffer 20 is bound as a 16-byte structured buffer or as a raw buffer, which gives up
  to three specializations of every pass of one shader (packed stride baked into SPIR-V).
- The call table is read up to 64 KB (4096 rows); targets in later rows are unknown and their
  lanes are killed in every pass.
- Per-pass CPU cost (materialization) and GPU cost (the caller runs once per pass).
- Compiles still block the GPU thread.

## Open questions

- Whether `TryMakeNestedDescriptor`'s child-key handling can host the extra level, or a
  separate planner is cleaner.
- Candidate counts per resource (up to the number of distinct D, 28 so far) against device
  limits and the shader's binary search cost.
- Buffers read with `S_BUFFER_LOAD` from a pointer-selected V# (constant loads): device-address
  loads vs candidate arrays.
- `ResolveSelectorKeys`-style bounds: the table's record count bounds `id`; D values outside
  the table read nothing.
