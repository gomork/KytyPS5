# Sizing from a GPU-thread trace: ONE thread, but while a graphics submission waits for the GPU the thread works
# on compute submissions that are already enqueued and not blocked (the graphics packet is suspended until its
# host tick is done). Greedy, in the recorded order; a compute submission that overruns the wait delays graphics.
import sys, collections
path = sys.argv[1] if len(sys.argv) > 1 else 'C:/Dev/kyty_tools/trace_queues_1.txt'
min_wait = int(sys.argv[2]) if len(sys.argv) > 2 else 200_000   # ns: only waits at least this long are used
S = []
for line in open(path, errors='ignore'):
    if not line.startswith('S '): continue
    f = line.split()
    if len(f) < 11: continue
    S.append(dict(id=int(f[1]), q=min(int(f[2]), 1), enq=int(f[4]), start=int(f[5]), end=int(f[6]), wait=int(f[7]),
                  res=f[8], addr=int(f[10], 16)))
S.sort(key=lambda s: s['start'])
span = S[-1]['end'] - S[0]['start']
# ids that were ever blocked: their retries are not free to move
blocked_ids = {s['id'] for s in S if s['res'] == 'B'}
comp = [i for i, s in enumerate(S) if s['q'] == 1]
absorbed = set()
saved = 0; overrun = 0; used_waits = 0; total_wait_g = 0; long_wait_g = 0; nothing_ready = 0
ci = 0
for i, g in enumerate(S):
    if g['q'] != 0: continue
    total_wait_g += g['wait']
    if g['wait'] < min_wait: continue
    long_wait_g += g['wait']
    credit = g['wait']
    while ci < len(comp) and comp[ci] <= i: ci += 1
    took = 0
    j = ci
    while j < len(comp) and credit > 0:
        c = S[comp[j]]
        if comp[j] in absorbed: j += 1; continue
        if c['enq'] > g['end'] - g['wait'] // 2: break        # not enqueued by the middle of the wait
        if c['id'] in blocked_ids: break                         # waits for something itself: stays where it was
        d = c['end'] - c['start']
        absorbed.add(comp[j]); took += d; credit -= d
        j += 1
    if took == 0: nothing_ready += 1
    else:
        used_waits += 1
        saved += min(took, g['wait'])
        overrun += max(0, took - g['wait'])
ms = lambda ns: ns / 1e6 / (span / 1e9)
cbusy = sum(s['end'] - s['start'] for s in S if s['q'] == 1)
print(f'trace {span / 1e9:.1f} s; graphics waits for the GPU {ms(total_wait_g):.0f} ms/s, of which in calls with >= {min_wait / 1e3:.0f} us: {ms(long_wait_g):.0f} ms/s')
print(f'compute submissions: {ms(cbusy):.0f} ms/s; could run inside graphics waits: {ms(saved + overrun):.0f} ms/s '
      f'({len(absorbed)} of {len(comp)} calls), overrun past the waits {ms(overrun):.0f} ms/s')
print(f'waits used: {used_waits}, long waits with no compute work ready: {nothing_ready}')
new = span - saved
print(f'thread time saved: {ms(saved):.0f} ms/s -> {span / new * 100 - 100:+.1f}% frame rate if the thread is the limit')
