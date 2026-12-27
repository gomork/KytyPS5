---
name: pengvin-linux-native-path
description: User will switch to Linux; what PengVIn (Linux, patched AMD driver) and Victory Bogdy (Windows, ahead-of-time shader pack) do — pointers and what was read on 2026-12-27
metadata:
  node_type: memory
  type: project
  originSessionId: da6037be-66e4-47e7-aded-79e39a6f68df
  modified: 2026-12-27T11:53:38.319Z
---

USER 2026-12-27: "I will switch [to Linux] for other reasons anyway. Check the pengvin gta port which is Linux only."
So Linux is coming for the KytyPS5 Wolverine work ([[kytyps5-wolverine-split-passes]]); Windows-only limits
(AMD Windows shader compiler, page protection cost) stop being fixed constraints. My test tooling is Windows-only.

WHAT PENGVIN IS (read 12-27, sources second-hand except the patch itself): Rust, GPL-3.0-or-later (IDEAS ONLY for
KytyPS5, which is GPL-2.0-only; ask the user before anything that touches licences), Linux + AMD only, runs the
Xbox Series build of GTA VI (D3D12-level runtime, PE loader). Source: Radicle rad:z2K8fticzSEZb5PF9YDFk2GHY3V3b
(node oak.radicle.garden); mirrors git.gtahub.st/Panzanella/PengVIn; a public GitHub fork with the full tree:
bit-twins/PengVIn-for-RDNA1 (patches/mesa.patch, 575 KB, 94 driver files, against Mesa 26.3.1).

WHAT ITS DRIVER PATCH DOES (read in patches/mesa.patch, src/amd/vulkan/radv_um.h and src/compiler/spirv/vtn_amd.c):
- Unified memory by IDENTITY mapping: the card shows the title's memory at the title's own addresses (named calls
  vkGetUnifiedMemoryFactsPENGVIN / vkMakeUnifiedMemoryPagesPENGVIN / vkBindUnifiedMemoryPENGVIN, 4 KiB pages,
  pools in VRAM or system RAM; the CPU maps the pages itself from the DRM fd; VRAM pages reach the CPU through the
  resizable BAR). One copy, real GPU page tables: no uploads, downloads, page protection or readback.
- "Raw descriptor" SPIR-V instructions: buffer loads/stores, image sample/fetch/store, atomics take the console's
  own hardware descriptors (four/eight dwords), bounds-checked by the card. The shader fetches its descriptors
  itself: no CPU walk, no descriptor binding.
- Memory wait and timestamp on the card (64-bit WAIT_REG_MEM, end-of-work clock write) = the console's label
  semantics; raw command words passed through; exact-arithmetic intrinsics; the console's BVH format.
- Its shader crate translates the console's RDNA2 machine code to SPIR-V (wave64 handling, pc-relative analysis).
- CALLS: only a known out-of-line target is linked statically (vertex fetch via s_swappc -> s_call). No dynamic
  table calls: Wolverine's material tables stay OUR problem.
- crates/pengvin-gpu/src/pager_vram.rs: default pages are RAM shown to the card; streamed blocks are moved to VRAM.

WHY IT MATTERS: this is the design the 12-27 step-back called "from the ground up" (GPU-resident guest memory +
shaders resolving their own descriptors), and it removes the +9-19% GPU cost our by-address path had. PS5 and
Xbox Series are the same GPU family, so the descriptor formats should match (NOT verified for AGC V#/T#/S#).
Reported 35-49 fps for GTA VI on 7800 XT / 7900 XTX class cards (crowd figures, unaudited).
NOT DONE: nothing built, nothing installed; no feasibility note for KytyPS5 yet (render targets at guest
addresses and image layouts across GPU generations are the open technical points).

VICTORY BOGDY (checked 2026-12-27, user: "they also claim a native shader build on windows and amd"): GitHub repo
blocked; home is git.victorybogdy.com/victory-bogdy/victory-bogdy (API /api/v1/repos/...; raw files need the API
path with ?ref=<branch>). GPL-3.0, based on "Hustler by CoinTosser" (GPL-3.0-or-later) and Darner: IDEAS ONLY.
Current release V3.2 DELUXE (2026-12-27, branch src/engine-v3.2.0-deluxe): "a native Direct3D 12 engine", AMD RX
6000+ only, Resizable BAR REQUIRED, Windows 11; their own figure 36.6 vs 28.9 fps (one RX 9060 XT, 1440p).
WHAT "NATIVE" MEANS THERE (read: MAP.md, native/docs/MAKING_THE_PACK.md, apps/bogdy/src/native.rs): NOT console
machine code on the GPU and no driver patch. The game is made into a Windows program of its own ahead of time:
every shader of the game's files is converted once to DXIL (shader model 6.6) into render.pack (~19,100 programs),
a carried list of ~99,000 pipelines is compiled by the driver BEFORE play (first preparation ~25 minutes), and the
CPU writes card memory in place (CPU-writable VRAM through the resizable BAR) instead of copying.
FOR US: (1) the ahead-of-time model (all shaders from the game files, pipelines compiled before play) is how slow
AMD compiles become tolerable - relevant to several functions per material pass; (2) their in-place memory works
because the Xbox title asks an API for memory; a PS5 title uses raw addresses, and on Windows a card mapping
cannot be placed at a chosen guest address (PengVIn does that on Linux through the DRM fd); our own host-visible
VRAM test failed on the 5-6.5 GB heaps on 12-24; (3) nothing there gives real GPU calls on Windows.
