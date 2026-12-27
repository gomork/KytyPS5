# 12-25: the long GPU buffers of a sync trace: for every buffer over MIN ms of GPU time, how long it was being recorded
# (previous buffer's submit -> its submit), whether the GPU was idle meanwhile, and what the frame looks like around it.
# usage: python frame_big.py <trace> [min ms]
import statistics
import sys

path = sys.argv[1]
min_ms = float(sys.argv[2]) if len(sys.argv) > 2 else 8.0
G = []
for line in open(path, errors='ignore'):
    p = line.split()
    try:
        if p[0] == 'G' and len(p) >= 6:
            G.append((int(p[1]), int(p[2]), int(p[3]), int(p[4]), int(p[5])))  # tick submit begin end queue
    except ValueError:
        pass
G.sort()
ms = lambda u: u / 100000.0
span = ms(G[-1][3] - G[0][1])
busy = 0
last_end = G[0][2]
durs = []
for tick, s, b, e, q in G:
    begin = max(b, last_end)
    if e > begin:
        busy += e - begin
    durs.append(ms(e - max(b, last_end)) if e > max(b, last_end) else 0.0)
    last_end = max(last_end, e)
print('%d buffers over %.1f s; GPU busy %.0f%%' % (len(G), span / 1000, 100 * ms(busy) / span))
order = sorted(durs, reverse=True)
total = sum(durs)
for limit in (8, 2, 0.5, 0.1):
    part = [d for d in durs if d >= limit]
    print('  buffers of %4.1f ms or more: %5d, %5.1f%% of the GPU time' % (limit, len(part), 100 * sum(part) / total))
rows = []
for i, (tick, s, b, e, q) in enumerate(G):
    if durs[i] < min_ms or i == 0:
        continue
    prev_submit = G[i - 1][1]
    record = ms(s - prev_submit)
    # GPU idle between the previous buffers' end and this one's begin
    prev_end = max(g[3] for g in G[max(0, i - 40):i])
    idle_before = ms(b - prev_end) if b > prev_end else 0.0
    rows.append((durs[i], record, ms(b - s), idle_before, q, tick - G[i - 1][0]))
print('%d buffers over %.0f ms: median GPU time %.1f ms; recorded over %.1f ms (previous submit to its submit); began %.2f ms '
      'after its submit; GPU idle before it began %.1f ms' % (
          len(rows), min_ms, statistics.median(r[0] for r in rows), statistics.median(r[1] for r in rows),
          statistics.median(r[2] for r in rows), statistics.median(r[3] for r in rows)))
for r in rows[:10]:
    print('  gpu %5.1f ms | recorded over %5.1f ms | began %5.2f ms after submit | GPU idle before %5.1f ms | queue %d | tick step %d' % r)
