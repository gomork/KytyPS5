# Splits the emulator log by the marks ab_after19.ps1 wrote (switch absent/present, then the end-stamp
# experiment) and prints per-state averages of the diag lines that matter for the empty-submission switch.
import re, sys, statistics
log = sys.argv[1] if len(sys.argv) > 1 else 'C:/Dev/kyty_tools/bench_log_skipempty.txt'
marks = sys.argv[2] if len(sys.argv) > 2 else 'C:/Dev/kyty_tools/ab_marks_skipempty_last.txt'
data = open(log, 'rb').read()
segs = []  # (state, begin, end)
cur = None
for line in open(marks).read().split():
    pass
tokens = open(marks).read().split()
i = 0
stamp_at = None
while i + 1 < len(tokens):
    kind, pos = tokens[i], int(tokens[i + 1])
    if kind in ('absent', 'present'):
        cur = (kind, pos)
    elif kind == 'end' and cur:
        segs.append((cur[0], cur[1], pos))
        cur = None
    elif kind == 'stamp':
        stamp_at = pos
    i += 2
if stamp_at is not None:
    segs.append(('stamp', stamp_at, len(data)))

def text(b, e):
    return data[b:e].decode('utf-8', 'ignore').split('\n')

pats = {
    'fps': r'fps (\d+\.\d+)',
    'cpu ms/frame': r'cpu (\d+\.\d+) ms/frame',
    'gpu busy graphics ms/s': r'gpu busy by guest queue 2s: graphics (\d+) ms/s',
    'gpu busy compute ms/s': r'gpu busy by guest queue 2s: graphics \d+ ms/s in \d+ buffers, compute (\d+) ms/s',
    'graphics buffers /2s': r'gpu busy by guest queue 2s: graphics \d+ ms/s in (\d+) buffers',
    'compute buffers /2s': r'compute \d+ ms/s in (\d+)',
    'flushes submitted /2s': r'end-of-submission flushes 2s: (\d+) submitted',
    'flushes skipped /2s': r'end-of-submission flushes 2s: \d+ submitted, (\d+) skipped',
    'labels early /2s': r'labels: (\d+) follow the previous buffer',
    'labels at tick /2s': r'follow the previous buffer, (\d+) the open one',
    'empty buffers /2s': r'queue2 sizing: (\d+) compute buffers recording nothing',
    'empty begin-to-end us': r'recording nothing: begin to end (\d+) us',
    'gpu waits ms/2s': r'gpu waits by guest queue 2s: .*?total (\d+(?:\.\d+)?) ms',
}
states = {}
for state, b, e in segs:
    states.setdefault(state, []).extend(text(b, e))
print('errors:', len(re.findall(rb'Error ---', data)), ' stuck:', len(re.findall(rb'STUCK', data)))
for name, pat in pats.items():
    row = f'{name:28s}'
    for state in ('absent', 'present', 'stamp'):
        vals = [float(m.group(1)) for l in states.get(state, []) for m in [re.search(pat, l)] if m]
        row += f'  {state}: {statistics.mean(vals):9.2f} (n={len(vals)})' if vals else f'  {state}: -'
    print(row)
# per segment fps
for state, b, e in segs:
    vals = [float(m.group(1)) for l in text(b, e) for m in [re.search(r'\[perf\].*?fps (\d+\.\d+)|fps (\d+\.\d+)', l)] if m for g in [m.group(1) or m.group(2)] if g]
    print(state, f'n={len(vals)}', f'fps {statistics.mean(vals):.2f}' if vals else '')
