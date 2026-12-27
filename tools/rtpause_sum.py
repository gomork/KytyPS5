# Per state of an A/B marks file: GPU fill copies, compute batches and the largest waiting reader per 2 s.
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
pats = {
    'gpu fill bindings': r'srt gpu copy 2s: (\d+) bindings',
    'compute dispatches': r'compute batches 2s: (\d+) dispatches',
    'compute batches': r'compute batches 2s: \d+ dispatches in (\d+) batches',
    'walker waits': r'wait anatomy 2s: (\d+) waits',
    'draw calls': r'draw \(plain\) materialize 2s: (\d+) calls',
}
acc = collections.defaultdict(lambda: collections.defaultdict(list))
readers = collections.defaultdict(collections.Counter)
for st, b, e in segs:
    text = data[b:e].decode('utf-8', 'ignore')
    for name, pat in pats.items():
        v = [float(m.group(1)) for m in re.finditer(pat, text)]
        if v: acc[st][name].append(statistics.mean(v))
    for m in re.finditer(r'walker waits by reader 2s \(\d+ readers[^\[]*\[(0x[0-9a-f]+) [^:]*: (\d+)x ([\d.]+) ms', text):
        readers[st][m.group(1)] += float(m.group(3))
for st in acc:
    print(st, '(present = plain programs, absent = by address):')
    for name in pats:
        if acc[st][name]: print(f'   {name:20s} {statistics.mean(acc[st][name]):9.0f} per 2 s')
    print('   largest waiters (ms summed):', ', '.join(f'{h} {v:.0f}' for h, v in readers[st].most_common(3)))
