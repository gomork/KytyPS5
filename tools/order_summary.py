# 12-26: sums the "[diag] order check 2s" lines of a log (KYTY_DIAG_ORDER=1) and lists the distinct examples.
#   python order_summary.py <log>
import re, sys, collections
tot = collections.Counter()
examples = collections.Counter()
lines = 0
for line in open(sys.argv[1], encoding='utf-8', errors='ignore'):
    if 'order check 2s' not in line: continue
    lines += 1
    m = re.search(r'(\d+) shader accesses of bound ranges \((\d+) over 1 MiB.*?: (\d+) writes behind a read, (\d+) writes behind a write, '
                  r'(\d+) reads behind a write', line)
    if m:
        for k, v in zip(('accesses', 'large', 'write behind read', 'write behind write', 'read behind write'), m.groups()):
            tot[k] += int(v)
    for q, kind, addr, size, what, prog in re.findall(
            r'\[queue (\d) op \d+ (writes|reads) (0x[0-9a-f]+)\+(0x[0-9a-f]+) behind the other queue\'s (write|read) op \d+, program (0x[0-9a-f]+)\]', line):
        examples[(q, kind, addr, size, what, prog)] += 1
print(f'{lines} lines;', ', '.join(f'{k} {v}' for k, v in tot.items()))
for (q, kind, addr, size, what, prog), n in examples.most_common(25):
    print(f'  {n:5d}x queue {q} {kind} {addr}+{size} behind the other queue\'s {what}; program {prog}')
