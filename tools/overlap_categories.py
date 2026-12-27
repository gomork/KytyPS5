# Averages "[diag] behind the other queue, <lane> buffers by overlap category" over the reports taken while the
# overlap measurement was on (reports dominated by "not measured" are left out).
import re, sys, collections
path = sys.argv[1] if len(sys.argv) > 1 else 'C:/Dev/kyty_tools/bench_log_overlap.txt'
t = open(path, errors='ignore').read().split('\n')
for lane in ('graphics', 'compute'):
    ms = collections.Counter(); cnt = collections.Counter(); n = 0
    for l in t:
        if f'behind the other queue, {lane} buffers by overlap category' not in l: continue
        items = re.findall(r'\[(\d+) ms/s in (\d+): ([^\]]+)\]', l)
        if len(items) < 3: continue
        if any(name == 'not measured' and int(m) > 20 for m, c, name in items): continue
        n += 1
        for m, c, name in items:
            ms[name] += int(m); cnt[name] += int(c)
    tot = sum(ms.values()) / max(n, 1)
    print(f'{lane} buffers standing behind the other queue: {tot:.0f} ms/s over {n} reports, by reason:')
    for k, v in ms.most_common(10):
        print(f'   {v / n:6.1f} ms/s ({100 * v / n / max(tot, 1):4.1f}%) in {cnt[k] / n:5.0f} buffers per 2 s: {k}')
