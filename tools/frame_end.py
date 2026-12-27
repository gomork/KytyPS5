# 12-25: what happens at the end of a frame? From a sync trace with idle gaps (KYTY_DIAG_IDLE=1):
#   G tick submit begin end queue   one command buffer on the GPU (host clock, 10 ns units)
#   I begin end signal enqueue      an idle gap of the execution thread, the last label/interrupt that reached the
#                                   guest before it ended, and the enqueue of the submission that ended it
# For every gap over MIN ms: how long the GPU still worked after the execution thread ran dry, since when it had been
# working without a pause, which buffers that was, and how long the label took after the GPU was done.
# usage: python frame_end.py <trace> [min gap ms]
import statistics
import sys

path = sys.argv[1]
min_gap = float(sys.argv[2]) if len(sys.argv) > 2 else 4.0
G, I = [], []
for line in open(path, errors='ignore'):
    p = line.split()
    try:
        if p[0] == 'G' and len(p) >= 6:
            G.append((int(p[2]), int(p[3]), int(p[4]), int(p[5]), int(p[1])))  # submit begin end queue tick
        elif p[0] == 'I' and len(p) >= 5:
            I.append(tuple(int(x) for x in p[1:5]))
    except ValueError:
        pass
G.sort(key=lambda g: g[2])
ms = lambda units: units / 100000.0
rows = []
for t0, t1, signal, enq in I:
    if ms(t1 - t0) < min_gap:
        continue
    # buffers submitted before the gap began that ended after it began
    late = [g for g in G if g[0] <= t0 and g[2] > t0]
    last_end = max((g[2] for g in late), default=t0)
    # the GPU's unbroken stretch of work that ends at last_end: walk back while the pause between buffers is short
    stretch_begin = last_end
    busy = 0
    prev_begin = None
    chain = []
    for g in reversed([g for g in G if g[2] <= last_end and g[2] > t0 - 20000000]):
        s, b, e, q, tick = g
        if prev_begin is not None and prev_begin - e > 20000:  # a pause over 0.2 ms
            break
        prev_begin = b if prev_begin is None else min(prev_begin, b)
        stretch_begin = min(stretch_begin, b)
        chain.append(g)
    longest = sorted(chain, key=lambda g: g[2] - g[1], reverse=True)[:3]
    rows.append({
        'gap': ms(t1 - t0), 'tail': ms(max(0, last_end - t0)), 'late': len(late),
        'stretch': ms(last_end - stretch_begin), 'before': ms(max(0, t0 - stretch_begin)),
        'signal_after_gpu': ms(signal - last_end) if signal >= t0 else None, 'signal': ms(signal - t0) if signal >= t0 else None,
        'guest': ms(enq - signal) if signal >= t0 and enq >= signal else None,
        'longest': [(ms(g[2] - g[1]), ms(g[0] - t0), ms(g[1] - t0), g[3]) for g in longest],
        'chain': len(chain),
    })
print('%d gaps over %.0f ms, %d buffers, %d gaps in all' % (len(rows), min_gap, len(G), len(I)))
if not rows:
    sys.exit(0)
med = lambda key: statistics.median([r[key] for r in rows if r[key] is not None] or [0])
print('median: gap %.1f ms; GPU still working after the thread ran dry %.1f ms (%d buffers still open); that stretch of GPU '
      'work without a pause is %.1f ms long and began %.1f ms before the thread ran dry (%d buffers)' % (
          med('gap'), med('tail'), med('late'), med('stretch'), med('before'), med('chain')))
print('median: label/interrupt reached the guest %.1f ms into the gap = %.1f ms after the GPU was done; guest then took %.1f ms'
      % (med('signal'), med('signal_after_gpu'), med('guest')))
print('first 12 gaps (ms): gap | GPU tail | stretch (began before) | signal after GPU done | guest | longest buffers of the '
      'stretch: duration (submitted, begun rel. to the thread running dry) queue')
for r in rows[:12]:
    print('  %5.1f | %5.1f | %5.1f (%5.1f) | %s | %s | %s' % (
        r['gap'], r['tail'], r['stretch'], r['before'],
        '%5.1f' % r['signal_after_gpu'] if r['signal_after_gpu'] is not None else '  n/a',
        '%5.1f' % r['guest'] if r['guest'] is not None else '  n/a',
        '  '.join('%.1f (%+.1f, %+.1f) q%d' % l for l in r['longest'])))
