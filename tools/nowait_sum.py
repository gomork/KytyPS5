# Per state of an A/B marks file (absent = the chain waits, present = it does not): counters per 2 s, GPU busy per
# guest queue, and - with KYTY_DIAG_GPU_TIMERS=1 - GPU time by kind, by recorder and by compute program.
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
    'gpu fill bindings /2s': r'srt gpu copy 2s: (\d+) bindings',
    'fill dwords /2s': r'walker check 2s: \d+ loads of GPU-written pages without a fault \((\d+) left to the GPU copy',
    'no-wait loads /2s': r'by-address windows 2s: (\d+) loads',
    'compute dispatches /2s': r'compute batches 2s: (\d+) dispatches',
    'compute batches /2s': r'compute batches 2s: \d+ dispatches in (\d+) batches',
    'barriers in batches /2s': r'barriers inside: (\d+) for a range conflict',
    'readback MB copied /2s': r'readback 2s: \d+ batches, ([\d.]+) MB copied',
    'download copy commands /2s': r'download copies 2s: (\d+) copy commands',
    'download regions /2s': r'download copies 2s: \d+ copy commands, (\d+) regions',
    'download MB /2s': r'download copies 2s: \d+ copy commands, \d+ regions \(most in one: \d+\), ([\d.]+) MB',
    'download regions under 64 B /2s': r'regions by size: (\d+) under 64 B',
    'download regions under 4 KB /2s': r'regions by size: \d+ under 64 B, (\d+) under 4 KB',
    'download regions under 64 KB /2s': r'under 4 KB, (\d+) under 64 KB',
    'download regions under 1 MB /2s': r'under 64 KB, (\d+) under 1 MB',
    'gpu busy graphics ms/s': r'gpu busy by guest queue 2s: graphics (\d+) ms/s',
    'gpu busy compute ms/s': r'gpu busy by guest queue 2s: graphics \d+ ms/s in \d+ buffers, compute (\d+) ms/s',
    'gpu thread graphics cpu ms/s': r'gpu thread by guest queue 2s \(ms/s\): graphics (\d+) on the CPU',
    'gpu thread compute cpu ms/s': r'gpu thread by guest queue 2s \(ms/s\): graphics \d+ on the CPU of \d+ in its submissions \(\d+\); compute (\d+) on the CPU',
    'gputimer material passes ms/s': r'gpu compute time: material passes (\d+) ms/s',
    'gputimer other compute ms/s': r'gpu compute time: material passes \d+ ms/s \(\d+\), other compute (\d+) ms/s',
    'gputimer draws ms/s': r'other compute \d+ ms/s \(\d+\), draws (\d+) ms/s',
    'gputimer recorders ms/s': r'gpu time by recorder \(over [\d.]+ s\): (\d+) ms/s',
}
acc = collections.defaultdict(lambda: collections.defaultdict(list))
rec = collections.defaultdict(lambda: collections.defaultdict(list))
prog = collections.defaultdict(lambda: collections.defaultdict(list))
n = collections.Counter()
for st, b, e in segs:
    text = data[b:e].decode('utf-8', 'ignore')
    n[st] += 1
    for name, pat in pats.items():
        v = [float(m.group(1)) for m in re.finditer(pat, text)]
        if v: acc[st][name].append(statistics.mean(v))
    for line in re.finditer(r'gpu time by recorder[^\n]*', text):
        for m in re.finditer(r'\[([^:\]]+): ([\d.]+) ms/s in (\d+)\]', line.group(0)):
            rec[st][m.group(1)].append(float(m.group(2)))
    for line in re.finditer(r'other compute by program[^\n]*', text):
        for m in re.finditer(r'(0x[0-9a-f]{16}):(\d+)ms/(\d+)x', line.group(0)):
            prog[st][m.group(1)].append(float(m.group(2)))
for st in sorted(acc):
    print(f'{st} ({"no waits" if st == "present" else "the chain waits"}, {n[st]} segments):')
    for name in pats:
        if acc[st][name]: print(f'   {name:32s} {statistics.mean(acc[st][name]):9.0f}')
    if rec[st]:
        top = sorted(((statistics.mean(v), k) for k, v in rec[st].items()), reverse=True)[:8]
        print('   recorders (ms/s):', ', '.join(f'{k} {v:.1f}' for v, k in top))
    if prog[st]:
        top = sorted(((sum(v) / max(len(acc[st]['gputimer other compute ms/s']) * 6, 1), k) for k, v in prog[st].items()), reverse=True)[:10]
        print('   compute programs (summed ms/s over the reports, relative):', ', '.join(f'{k[:8]} {v:.1f}' for v, k in top))
