# Honest completion and background readback

Status: in progress (branch `wolverine-amd-fixes`). Phases 1 and 2 first; phase 3 later.

## Problem

`CommandProcessor::ReleaseMem` writes the guest's end-of-pipe label as soon as the command processor
reaches the packet, long before the host GPU runs the work in front of it. A guest that waits on the
label and then reads what the GPU wrote therefore reads early. The buffer cache catches that read
with page protection, submits the current command buffer, waits for the whole GPU and downloads the
range (`BufferCache::ReadMemory`). At the Wolverine title this costs the GPU thread about 46 % of its
time in `MasterSemaphore::Wait` and the game thread about a quarter of its time in fault waits; the GPU
itself is never fully busy.

On the console the label appears when the GPU has finished. A guest that reads its results after the
label never waits on the CPU side; neither does one that reads a frame later.

## Design

1. **Honest labels.** A label write is queued and performed only after the submission holding the
   work in front of it has completed on the host GPU and that work's results are published (2).
   Interrupts of the same packet are delivered after the label, as today but in that order.
   The command processor itself keeps seeing the label at once: `WaitRegMem` reads through an overlay
   of queued label values. All guest queues run on one host queue in order, so a GPU-side wait on
   another queue's label is already satisfied by submission order, exactly as with the immediate label.
2. **Background readback.** At each label, the buffer cache records copies of the GPU-written ranges
   produced since the previous label into a download buffer, in the same command buffer. When the
   submission completes, the completion thread posts a command to the GPU thread that publishes them:
   for every range still GPU-modified and not written again since (write sequence numbers, below), the
   bytes go to guest memory and the range is no longer GPU-modified; a tracker page that has no
   GPU-dirty bytes left is unprotected. Then the labels are written.
   - Publishing runs on the GPU thread so that it is serialized with fault handling: a game write to
     such a page in between is seen by the fault path first, and publishing then skips the range.
   - Write sequence numbers: every write mark (`BufferCache::StampWrites`) gets a sequence number; a
     batch records the sequence at its copy. A later write recorded after the label in the same
     command buffer has a higher number, so its pages are not published with old data.
3. **Tracked ranges (later).** Ranges with write tracking are re-marked whole on every dispatch, so
   (2) can almost never release them. Phase 3 replaces their bind-time protection: a compute pass
   copies only the pages whose bitmap bit is set, and those are published at completion.

Page protection stays as the safety net: a read before publication takes the old path.

## Phases and switches

| Phase | What | Switch |
|---|---|---|
| 1 | Labels after completion, `WaitRegMem` overlay | `KYTY_HONEST_LABELS` |
| 2 | Background readback of untracked written ranges | same switch |
| 3 | Tracked ranges: bitmap-driven copy, no bind-time protection | later |

Both phases are off when the switch is `0`; the immediate label and fault path are unchanged then.

## Limits (phase 2)

- Ranges larger than 4 MiB and batches over 64 MiB in total are left to the fault path.
- Labels whose bytes are themselves GPU-written are written at once, as before.
- `data_sel` 5 (GDS) labels keep the immediate path.

## Risks

- A guest that polls a label in a tight loop now waits for real GPU time (faithful to hardware, but
  the frame rate then depends on the host GPU keeping up).
- Every completion path (labels, interrupts, flips) must keep its order; a missing wake-up shows as a
  `wait_reg_mem stuck` or a frozen title.
