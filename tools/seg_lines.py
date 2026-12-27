# Per segment of a marks file (absplit marks: "<label> <offset>" / "end <offset>"): the LAST line of each given
# [diag] kind inside the segment.  seg_lines.py <log> <marks> <width> <pattern> [<pattern> ...]
import sys
log, marks, width = sys.argv[1], sys.argv[2], int(sys.argv[3])
patterns = sys.argv[4:]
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
for label, a, b in segs:
    text = data[a:b].decode("utf-8", "replace").splitlines()
    print(f"== {label}")
    for pat in patterns:
        last = [l for l in text if pat in l]
        if last:
            print("   " + last[-1][:width])
