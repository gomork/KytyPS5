# Averages the "[diag] overlap" lines of an emulator log (measure-only sizing of the second-queue overlap).
import re, sys, collections, statistics
path = sys.argv[1] if len(sys.argv) > 1 else 'C:/Dev/kyty_tools/bench_log_overlap.txt'
t = open(path, errors='ignore').read().split('\n')
names = ['buffers', 'undeclared recorder', 'shared resource', 'nothing pending', 'INDEPENDENT', 'older only', 'newest', 'skippable', 'pending total']
for lane in ('graphics', 'compute'):
    rows = [tuple(map(int, m.groups())) for l in t for m in [re.search(r'overlap 2s ' + lane + r': (\d+) buffers: (\d+) undeclared recorder, (\d+) shared resource, (\d+) nothing pending on the other queue; of the rest (\d+) INDEPENDENT, (\d+) depend on an older buffer only, (\d+) on the newest \(pending buffers of the other queue they need not wait for: (\d+) of (\d+)\)', l)] if m]
    rows = rows[2:-1]
    if not rows: continue
    a = [statistics.mean(c) for c in zip(*rows)]
    print(f'{lane} buffers, {len(rows)} reports (per 2 s):')
    for n, v in zip(names, a):
        print(f'  {n:20s} {v:7.0f}' + (f'  ({100 * v / a[0]:.0f}%)' if n not in ('buffers', 'skippable', 'pending total') else ''))
    for key in (f'overlap {lane}: full order because', f'overlap {lane}: dependencies because'):
        c = collections.Counter(); n = 0
        for l in t:
            if key not in l: continue
            n += 1
            for m in re.finditer(r'\[(\d+)x ([^\]]+)\]', l): c[m.group(2)] += int(m.group(1))
        print('  ' + key.split(': ')[1] + ':')
        for k, v in c.most_common(9): print(f'     {v / max(n, 1):6.0f}  {k}')
lab = [int(m.group(1)) for l in t for m in [re.search(r'overlap: (\d+) end-of-pipe labels of the graphics queue written at once', l)] if m]
if lab: print(f'end-of-pipe labels of the graphics queue written at once: {statistics.mean(lab[2:-1] or lab):.0f} per 2 s')
fb = [tuple(map(float, m.groups())) for l in t for m in [re.search(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s', l)] if m]
if fb: print('fps while measuring:', [f[0] for f in fb[-14:-3]])
