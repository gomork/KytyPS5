# Per-state report for the element-counts-on-the-GPU A/B: frame breakdown, walker waits by reader, the count
# diags, split by a marks file of "<state> <log bytes>" / "end <bytes>" (ab_toggle.ps1).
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
print('errors:', len(re.findall(rb'Error ---', data)), ' stuck:', len(re.findall(rb'STUCK', data)),
      ' device lost:', len(re.findall(rb'DeviceLost', data)), ' specialization failed:', len(re.findall(rb'specialization failed', data)))
fb = re.compile(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s \((\d+) buffers.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)')
rd = re.compile(r'\[0x([0-9a-f]{16}) q-?\d+ [a-z ]+ uses \d+: (\d+)x ([\d.]+) ms')
sl = re.compile(r'walker slow loads 2s: .*?the rest ([\d.]+) ms \((\d+) over 20 us: ([\d.]+) ms\)')
wc = re.compile(r'walker counts 2s: (\d+) element counts left to the GPU; (\d+) loads speculated')
gc = re.compile(r'srt gpu counts 2s: (\d+) buffers bound by their writers\' range \((\d+) KB in all\), (\d+) had no written range')
sk = re.compile(r'split pass skip 2s: (\d+) dispatches, (\d+) with a census \(([\d.]+) ms waiting\)')
tot = {}
for st, b, e in segs:
    text = data[b:e].decode('utf-8', 'ignore')
    rows = [tuple(map(float, m.groups())) for m in fb.finditer(text)]
    line = f'{st:8s}'
    if rows:
        a = [statistics.mean(c) for c in zip(*rows)]
        line += f' fps {a[0]:5.2f}  GPU {a[1]/a[0]:5.1f} ms/frame  working {a[3]:4.0f} waiting {a[4]:4.0f} idle {a[5]:4.0f} ms/s'
        tot.setdefault(st, []).append((a[0], a[4]))
    w = [tuple(map(float, m.groups())) for m in sl.finditer(text)]
    if w: line += f' | walker waits {sum(x[2] for x in w):.0f} ms in {sum(x[1] for x in w):.0f}'
    s = [tuple(map(float, m.groups())) for m in sk.finditer(text)]
    if s: line += f' | census waits {sum(x[2] for x in s):.0f} ms'
    c = [tuple(map(float, m.groups())) for m in wc.finditer(text)]
    if c: line += f' | counts left to the GPU {sum(x[0] for x in c):.0f}, speculated {sum(x[1] for x in c):.0f}'
    g = [tuple(map(float, m.groups())) for m in gc.finditer(text)]
    if g: line += f' | bound by range {sum(x[0] for x in g):.0f} ({sum(x[1] for x in g):.0f} KB), waited {sum(x[2] for x in g):.0f}'
    print(line)
    readers = {}
    for m in rd.finditer(text):
        h = m.group(1)[:8]; r = readers.setdefault(h, [0, 0.0]); r[0] += int(m.group(2)); r[1] += float(m.group(3))
    top = sorted(readers.items(), key=lambda kv: -kv[1][1])[:7]
    print('         readers: ' + '  '.join(f'{h} {n}x {ms:.0f}ms' for h, (n, ms) in top if ms >= 0.5))
for st, v in tot.items():
    print(f'mean {st}: {statistics.mean(x[0] for x in v):.2f} fps, waiting {statistics.mean(x[1] for x in v):.0f} ms/s over {len(v)} rounds')
