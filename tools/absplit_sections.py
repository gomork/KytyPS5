# Per-state averages for the resolve-sections A/B: frame breakdown, draw materialization and thread CPU per lookup,
# split by a marks file of "<state> <log bytes>" / "end <bytes>". absent = sections on, present = off.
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
print('errors:', len(re.findall(rb'Error ---|Fatal Error|DeviceLost', data)), ' failed specializations:',
      len(re.findall(rb'specialization failed', data)), ' no longer materializes:', len(re.findall(rb'no longer materializes', data)))
fb = re.compile(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s \((\d+) buffers.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)')
mat = re.compile(r'draw \(plain\) materialize 2s: (\d+) calls, total ([\d.]+) ms: walk ([\d.]+), buffers ([\d.]+) \(\d+\), images ([\d.]+) \([^)]*\), samplers ([\d.]+) \(\d+\), build ([\d.]+)')
sec = re.compile(r'resolve sections 2s: .*?buffers (\d+), images (\d+), samplers (\d+), image specialization built (\d+)')
res = re.compile(r'resolve 2s: resolve thread walked (\d+) stages.*?execution: (\d+) lookups, (\d+) used')
cpu = re.compile(r'thread cpu ([\d.]+) us per lookup')
tot = {}
for st, b, e in segs:
    text = data[b:e].decode('utf-8', 'ignore')
    rows = [tuple(map(float, m.groups())) for m in fb.finditer(text)]
    mrows = [tuple(map(float, m.groups())) for m in mat.finditer(text)]
    srows = [tuple(map(float, m.groups())) for m in sec.finditer(text)]
    rrows = [tuple(map(float, m.groups())) for m in res.finditer(text)]
    line = f'{st:8s}'
    if rows:
        a = [statistics.mean(c) for c in zip(*rows)]
        line += f' fps {a[0]:5.2f}  GPU busy {a[1]:4.0f}  working {a[3]:4.0f} waiting {a[4]:4.0f} idle {a[5]:3.0f} |'
    if mrows:
        s = [sum(c) for c in zip(*mrows)]
        line += f' mat {s[0]:7.0f} calls {s[1]/s[0]*1000:5.2f} us/call (walk {s[2]/s[0]*1000:.2f} buf {s[3]/s[0]*1000:.2f} img {s[4]/s[0]*1000:.2f} smp {s[5]/s[0]*1000:.2f} build {s[6]/s[0]*1000:.2f}) |'
        t = tot.setdefault(st, [0.0] * 7)
        for i in range(7): t[i] += s[i]
    if srows and rrows:
        s = [sum(c) for c in zip(*srows)]; r = [sum(c) for c in zip(*rrows)]
        line += f' ahead of {r[0]:.0f} walked: buf {s[0]:.0f} img {s[1]:.0f} smp {s[2]:.0f} built {s[3]:.0f}; used {r[2]:.0f} of {r[1]:.0f}'
    print(line)
for st, s in tot.items():
    print(f'TOTAL {st:8s}: {s[1]/s[0]*1000:5.3f} us per call over {s[0]:.0f} calls (walk {s[2]/s[0]*1000:.3f} buffers {s[3]/s[0]*1000:.3f} '
          f'images {s[4]/s[0]*1000:.3f} samplers {s[5]/s[0]*1000:.3f} build {s[6]/s[0]*1000:.3f}); {s[1]/ (len(segs)/2*14) :.1f} ms per second')
