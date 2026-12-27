# Sums the "[diag] window 2s" lines of a log per (program, pc). Usage: window_sum.py log
import re, sys, collections
pat = re.compile(r'\[diag\] window 2s: (0x[0-9a-f]+) pc (\d+): (\d+) bindings, (\d+) with every page already in a cache buffer '
                 r'\((\d+) of (\d+) pages missing\), (\d+) already marked GPU-written; (\d+) bytes on average, largest (\d+); '
                 r'last (0x[0-9a-f]+) \+ (0x[0-9a-f]+); differs from the binding before (\d+) times(?:; inside a range another program bound as written before: (\d+) \(last by (0x[0-9a-f]+), (\d+) written bindings back on average\); with CPU changes pending in the range: (\d+))?')
tot = collections.defaultdict(lambda: [0] * 7)
cov = collections.defaultdict(lambda: [0, 0, collections.Counter()])
first_missing = {}
n = 0
for line in open(sys.argv[1], errors='ignore'):
    m = pat.search(line)
    if not m: continue
    n += 1
    key = (m.group(1), int(m.group(2)))
    b, backed, pm, pages, marked, avg, largest, moved = (int(m.group(i)) for i in (3, 4, 5, 6, 7, 8, 9, 12))
    t = tot[key]
    t[0] += b; t[1] += backed; t[2] += pm; t[3] += pages; t[4] += marked; t[5] = max(t[5], largest); t[6] += moved
    if pm and key not in first_missing: first_missing[key] = n
    if m.group(13) is not None:
        c = cov[key]; c[0] += int(m.group(13)); c[1] += int(m.group(16)); c[2][m.group(14)] += int(m.group(13))
print(f'{n} window lines')
for key, t in sorted(tot.items(), key=lambda kv: -kv[1][0]):
    print(f'  {key[0]} pc {key[1]:5d}: {t[0]:8d} bindings; all pages resident before: {t[1]:8d} ({100.0 * t[1] / t[0]:6.2f}%), '
          f'pages missing {t[2]} of {t[3]}; marked GPU-written before: {t[4]} ({100.0 * t[4] / t[0]:.2f}%); largest {t[5]} bytes; '
          f'range differs from the binding before: {t[6]}')

for key, c in cov.items():
    t = tot[key]
    print(f'  {key[0]} pc {key[1]}: inside an earlier written binding of another program: {c[0]} of {t[0]} ({100.0 * c[0] / t[0]:.2f}%), by {dict(c[2].most_common(3))}; CPU changes pending in the range before the binding: {c[1]} ({100.0 * c[1] / t[0]:.2f}%)')
