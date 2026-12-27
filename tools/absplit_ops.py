# Per-state numbers normalized by executed operations (scene-independent): execution-thread time, CPU and wait
# per operation, GPU time per operation. Marks file: "<state> <log bytes>" / "end <bytes>" (ab_toggle / ab_abba).
import re, sys, statistics, collections
log, marks = sys.argv[1], sys.argv[2]
data = open(log, 'rb').read()
tok = open(marks).read().split()
segs = []; cur = None
for i in range(0, len(tok) - 1, 2):
    k, p = tok[i], int(tok[i + 1])
    if k == 'end':
        if cur: segs.append((cur[0], cur[1], p)); cur = None
    else: cur = (k, p)
print('errors:', len(re.findall(rb'Error ---|Fatal Error|DeviceLost', data)))
fb = re.compile(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s \((\d+) buffers.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)')
pl = re.compile(r'pipeline 2s: command processor thread \d+ ms/s in submissions, (\d+) operations emitted')
tot = collections.defaultdict(lambda: [0.0] * 7)
for st, b, e in segs:
    text = data[b:e].decode('utf-8', 'ignore')
    f = [tuple(map(float, m.groups())) for m in fb.finditer(text)]
    o = [float(m.group(1)) for m in pl.finditer(text)]
    if not f or not o: continue
    a = [statistics.mean(c) for c in zip(*f)]
    ops = statistics.mean(o) / 2.0   # per second
    t = tot[st]
    for i, v in enumerate((a[0], a[1], a[3], a[4], a[5], ops, 1)): t[i] += v
    print(f'{st:8s} fps {a[0]:5.2f}  ops/s {ops:7.0f}  per op: thread {a[3]/ops*1000:5.2f} us = cpu {(a[3]-a[4])/ops*1000:5.2f} + wait {a[4]/ops*1000:5.2f}; gpu {a[1]/ops*1000:5.2f} us; ops/frame {ops/a[0]:5.0f}')
for st, t in tot.items():
    n = t[6]; fps, gpu, work, wait, idle, ops = (t[i] / n for i in range(6))
    print(f'MEAN {st:8s}: fps {fps:5.2f}, thread {work/ops*1000:5.3f} us per op (cpu {(work-wait)/ops*1000:5.3f} + wait {wait/ops*1000:5.3f}), gpu {gpu/ops*1000:5.3f} us per op, {ops:.0f} ops/s')
