# Per-state report for the census-without-waiting A/B: frame breakdown, census waits and the no-wait diag,
# split by a marks file of "<state> <log bytes>" / "end <bytes>" (ab_toggle.ps1).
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
      ' device lost:', len(re.findall(rb'DeviceLost', data)))
fb = re.compile(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s \((\d+) buffers.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)')
sk = re.compile(r'split pass skip 2s: (\d+) dispatches, (\d+) with a census \(([\d.]+) ms waiting\), (\d+) of (\d+) passes skipped; (\d+) recorded ahead \((\d+) of them unused\), (\d+) after the census')
nw = re.compile(r'split census no-wait 2s: (\d+) dispatches without waiting \((\d+) passes recorded\), (\d+) waited for; (\d+) censuses read later: (\d+) functions used, (\d+) censuses with a function that was not recorded \((\d+) functions\), (\d+) without')
tot = {}
for st, b, e in segs:
    text = data[b:e].decode('utf-8', 'ignore')
    rows = [tuple(map(float, m.groups())) for m in fb.finditer(text)]
    line = f'{st:8s}'
    if rows:
        a = [statistics.mean(c) for c in zip(*rows)]
        line += f' fps {a[0]:5.2f}  GPU busy {a[1]/a[0]:5.1f} ms/frame  thread working {a[3]:4.0f} waiting {a[4]:4.0f} idle {a[5]:4.0f} ms/s'
        tot.setdefault(st, []).append(a[0])
    s = [tuple(map(float, m.groups())) for m in sk.finditer(text)]
    if s:
        t = [sum(c) for c in zip(*s)]
        line += f' | census: {t[1]:.0f} waited {t[2]:.0f} ms, passes after it {t[7]:.0f}'
    n = [tuple(map(float, m.groups())) for m in nw.finditer(text)]
    if n:
        t = [sum(c) for c in zip(*n)]
        line += f' | no-wait: {t[0]:.0f} dispatches, {t[1]:.0f} passes recorded, {t[3]:.0f} read later, {t[4]:.0f} functions used, {t[5]:.0f} censuses missed {t[6]:.0f} functions, {t[7]:.0f} overflow'
    print(line)
for st, v in tot.items():
    print(f'mean {st}: {statistics.mean(v):.2f} fps over {len(v)} rounds')
