# Per-state averages of "[diag] frame breakdown 2s" lines, split by a marks file of "<state> <log bytes>" / "end <bytes>".
import re, sys, statistics
log = sys.argv[1]; marks = sys.argv[2]
data = open(log, 'rb').read()
tok = open(marks).read().split()
segs = []; cur = None
for i in range(0, len(tok) - 1, 2):
    k, p = tok[i], int(tok[i + 1])
    if k == 'end':
        if cur: segs.append((cur[0], cur[1], p)); cur = None
    else: cur = (k, p)
print('errors:', len(re.findall(rb'Error ---', data)), ' stuck:', len(re.findall(rb'STUCK', data)))
pat = re.compile(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s \((\d+) buffers.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)')
for st, b, e in segs:
    rows = [tuple(map(float, m.groups())) for m in pat.finditer(data[b:e].decode('utf-8', 'ignore'))]
    if rows:
        a = [statistics.mean(c) for c in zip(*rows)]
        print(f'{st:10s} n={len(rows):2d} fps {a[0]:5.2f} (min {min(r[0] for r in rows):.1f} max {max(r[0] for r in rows):.1f})  GPU busy {a[1]:4.0f} ms/s = {a[1]/a[0]:5.1f} ms/frame  buffers {a[2]/2/a[0]:4.0f}/frame  working {a[3]:4.0f}  waiting {a[4]:4.0f}  idle {a[5]:4.0f}')
