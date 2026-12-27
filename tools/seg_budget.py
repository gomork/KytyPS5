# 12-27: per segment of a marks file, the means of the per-2s budget lines (skipping the first line of each kind in a
# segment: it still holds the other state).  seg_budget.py <log> <marks>
import re, sys
log, marks = sys.argv[1], sys.argv[2]
data = open(log, "rb").read()
segs, cur = [], None
for line in open(marks):
    p = line.split()
    if len(p) != 2:
        continue
    if p[0] == "end":
        if cur:
            segs.append((cur[0], cur[1], int(p[1])))
        cur = None
    else:
        cur = (p[0], int(p[1]))
PATS = {
    "fps": r"frame breakdown 2s: ([\d.]+) fps",
    "gpu_busy": r"frame breakdown 2s: .*GPU busy (\d+) ms/s",
    "gpu_wait": r"frame breakdown 2s: .*waiting on the GPU (\d+) ms/s",
    "l0_hold": r"exec lane 0 2s: .*holding the renderer (\d+) ms/s",
    "l0_wait": r"exec lane 0 2s: .*waiting for it (\d+) ms/s",
    "l0_idle": r"exec lane 0 2s: .*no operation queued (\d+) ms/s",
    "l1_hold": r"exec lane 1 2s: .*holding the renderer (\d+) ms/s",
    "l1_wait": r"exec lane 1 2s: .*waiting for it (\d+) ms/s",
    "l1_idle": r"exec lane 1 2s: .*no operation queued (\d+) ms/s",
    "prot_ms": r"page protection 2s: \d+ protection changes, \d+ MB, (\d+) ms",
    "rd_dl": r"fault kinds 2s: READ faults: \d+ nothing left to do \(\d+ ms\), \d+ settled without a copy \(\d+ ms\), (\d+) downloaded",
    "rd_ms": r"fault kinds 2s: READ faults: .*?(\d+) downloaded \((\d+) ms\)",
    "copied": r"bound collect 2s: .*?(\d+) copied and written",
    "pub_ms": r"bound collect 2s: \d+ collections \([\d.]+ ms recording, ([\d.]+) ms publishing",
    "rb_MB": r"\] readback 2s: \d+ batches, ([\d.]+) MB copied",
}
tot = {}
for label, a, b in segs:
    text = data[a:b].decode("utf-8", "replace").splitlines()
    row = {}
    for key, pat in PATS.items():
        vals = []
        for l in text:
            m = re.search(pat, l)
            if m:
                vals.append(float(m.group(m.lastindex)))
        vals = vals[1:]
        if vals:
            row[key] = sum(vals) / len(vals)
    if "fps" not in row:
        continue
    print(f"{label:8s} " + " ".join(f"{k}={row[k]:.1f}" for k in PATS if k in row))
    if row["fps"] >= 9.0:  # (a scripted death / restart segment says nothing)
        t = tot.setdefault(label, {})
        for k, v in row.items():
            t.setdefault(k, []).append(v)
print()
for label, t in tot.items():
    print(f"MEAN {label:8s} ({len(t['fps'])} segments at 9 fps or more) " + " ".join(f"{k}={sum(v)/len(v):.1f}" for k, v in t.items()))
    if "l0_hold" in t and "l1_hold" in t:
        hold = sum(t["l0_hold"]) / len(t["l0_hold"]) + sum(t["l1_hold"]) / len(t["l1_hold"])
        fps = sum(t["fps"]) / len(t["fps"])
        print(f"     renderer held {hold:.0f} ms/s = {hold / fps:.1f} ms per frame")
