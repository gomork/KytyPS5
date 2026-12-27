# 12-26: sums the "[diag] strict order 2s" lines of a log (conflict order + C:/Dev/kyty_overlap_strict) and lists the
# pairs by kind. usage: python strict_summary.py <log>
import re, sys, collections
tot = collections.Counter()
pairs = collections.Counter()
lines = 0
for line in open(sys.argv[1], encoding='utf-8', errors='ignore'):
    if 'strict order 2s' not in line: continue
    lines += 1
    m = re.search(r'2s: (\d+) shader accesses.*?: (\d+) ranges really overlap, (\d+) only share a 64 KiB block, (\d+) with a binding over 16 MiB, (\d+) other', line)
    if m:
        for k, v in zip(('hits', 'exact', 'block only', 'giant', 'other'), m.groups()): tot[k] += int(v)
    for n, text in re.findall(r'\[(\d+)x ([^\]]+)\]', line):
        pairs[text] += int(n)
print(f'{lines} lines ({lines * 2} s);', ', '.join(f'{k} {v}' for k, v in tot.items()))
for kind in ('EXACT OVERLAP', 'same block only', 'a binding over 16 MiB', 'against a binding over 16 MiB', 'unknown ranges'):
    sel = [(n, t) for t, n in pairs.items() if t.startswith(kind)]
    sel.sort(reverse=True)
    print(f'--- {kind}: {sum(n for n, _ in sel)} listed in {len(sel)} pairs')
    for n, t in sel[:14]:
        print(f'  {n:6d}x {t[len(kind) + 2:][:170]}')
