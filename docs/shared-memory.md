# Shared memory: GPU buffers in guest RAM

Status: design (branch `wolverine-amd-fixes`). Follows `docs/readback-redesign.md`.

## Problem

On the PS5, CPU and GPU use the same physical memory. A shader's store lands in the RAM the game
reads; the only synchronization is ordering (the game waits for a label, which the GPU writes after
writing back its caches). Nothing is copied and nothing is protected.

KytyPS5 keeps two copies of every buffer the GPU touches: guest RAM (a pagefile-backed section, see
`memoryAddressSpace.inc`) and a VkBuffer in VRAM. Everything that keeps them consistent exists only
because of that second copy:

- page protection of GPU-written ranges, and the read faults it causes (at the Wolverine title
  ~12-13k faults per 2 s, ~1.3 s of fault handling, almost all on pages a heap binding only *marks*
  written: the write bitmap shows them clean);
- uploads of CPU-written ranges before each binding;
- synchronous downloads, which submit the open command buffer and wait for the GPU ("flushes"). The
  flush diagnostics (`[diag] flush causes 2s`) attribute them to the game reading GPU results early
  (e.g. writer 0xa19405f3da6f63be) and to the emulator's own SRT walker reading GPU-written
  descriptors and constants (writers 0x5df2cda7e3bf2dea, 0xfb3ca6c727da6121, ...);
- the emulator marks memory GPU-written when it *records* the work, far earlier and broader than the
  GPU writes it.

Honest labels (phase 1-2) made completion visible at the right time. This design removes the second
copy for the buffers where the two copies cost the most.

## Feasibility (measured 2026-12-16, RX 7900 XTX, driver 26.11.2)

Standalone test (`scratchpad/hostimport`), reproducing the guest RAM setup (a SEC_COMMIT section with
a backing view and a second, protectable view):

- `VK_EXT_external_memory_host` imports a 64 MiB window of the **backing view**;
  `minImportedHostPointerAlignment` is 4 KiB; host-visible coherent types (also cached) are offered.
- A GPU write into the imported buffer is visible through the second view, also while that view's
  page was `PAGE_NOACCESS` during the write. CPU writes through the second view reach GPU copies.
- Bandwidth over PCIe 4.0 x16: ~25-28 GB/s each way (VRAM: ~960 GB/s).

Senaxx measured a related setup (the 2.7 GB heap buffer at 0x1210000000 in system RAM, still with
the copy machinery): 2-5 -> 5-7 fps on a 3080 Ti.

## Design

1. **Shared buffers.** For a guest range chosen as shared (3), the buffer cache imports the backing
   view's pages (4 KiB aligned) as `VkDeviceMemory` and creates the range's `Buffer` on it instead of
   on VRAM. It is the same memory the game reads and writes.
2. **Coherence for shared buffers:**
   - no uploads: the GPU reads the guest's bytes directly (host-coherent memory; CPU writes before a
     submission are visible to it);
   - no downloads and no read protection: GPU writes land in guest memory; the game sees them once
     the work completes, which honest labels already order (their completion path issues the
     host-read barrier);
   - CPU writes stay write-watched only where derived caches need them (texture cache, image heap,
     shader and SRT caches), not for the buffer cache's own uploads;
   - emulator reads on the GPU thread (SRT walker, indirect arguments, image heap refresh) of bytes a
     writer recorded but not finished still need that writer done: a tick wait, no copy and no
     512 KiB window. Shader-only values keep the GPU copy (`SrtGpuFill`, below).
3. **Placement.** Shared memory costs GPU bandwidth (PCIe), so only ranges the CPU and GPU really
   share go there:
   - learned from faults: ranges the game reads after GPU writes (read faults, as phase 3b's hot
     set) and ranges the game writes every frame that shaders read (upload volume);
   - first experiment: the whole Wolverine heap buffer (2.7 GB), to compare with Senaxx's data point;
   - images stay in VRAM (tiled layouts); buffers only.
   - a budget (imported memory is pinned; this machine has 31 GB RAM): start at 4 GB.
4. **Buffer cache structure.** A shared `Buffer` is flagged; joins and resizes of overlapping buffers
   (`ResolveOverlaps`, `JoinOverlap`) keep a merged buffer shared if any part was, re-importing the
   larger range. Open question: whether the driver accepts overlapping imports of the same pages
   (test before relying on it); otherwise shared ranges are imported once at their final extent.

## Phases

- **A (experiment):** `KYTY_SHARED_HEAP=1` imports the single largest tracked buffer whole; uploads,
  downloads, read protection and the write bitmap are skipped for it. Measure fps, GPU time, CPU,
  faults and flushes in a same-session A/B (switch at boot only: a buffer cannot change memory at
  run time).
- **B:** learned placement for the other shared buffers, with the budget.
- **C:** GPU-side descriptor resolution for what the SRT walker still reads on the CPU (pointers,
  conditions, descriptors the host binds), so draw preparation no longer depends on GPU results at
  record time.

## Related, already built

- Honest labels and background readback (`docs/readback-redesign.md`, phases 1-2; 3 and 3b opt-in).
- SRT GPU copy: walker loads whose value only fills flat SRT slots unchanged complete as zero when
  their bytes are GPU-written; the renderer copies those DWORDs on the GPU into the uploaded flat
  buffer (`ResourceSnapshot::gpu_fills`, `BufferCache::CopyGpuDwords`; off with
  `C:/Dev/kyty_srtgpucopy_off`).

## Risks

- PCIe bandwidth for GPU-heavy shared ranges (the heap is read by many shaders): phase A measures it.
- Pinned memory: imports lock pages; budget and fallback to VRAM when an import fails.
- Atomics on host memory are slower and may behave differently under contention.
- Derived caches that today rely on the buffer cache's protection to notice GPU writes (image heap
  `Refresh`, color metadata) need another signal for shared ranges (write sequence / tick).
