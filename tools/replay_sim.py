# Replays a GPU-thread trace (see TraceOn() in graphicsRun.cpp) under other schedules, keeping the dependencies
# the trace shows. Units are the Process() calls (failed retries of a blocked submission are dropped). A unit may
# start when:
#   - the unit before it on its guest queue is done;
#   - (first unit of a submission) the guest has enqueued it: the guest's delay after the latest label write
#     before the enqueue is kept;
#   - (after a block on a guest wait) the write that released the wait has happened;
#   - every guest wait in it that PASSED AT ONCE in the recording would pass again: the latest write to that
#     address before the wait, if another queue issued it, has happened by the time the unit reaches the wait.
# A label written by a deferred operation keeps its delay from its packet to its host tick being done.
# Schedules: "recorded" (one thread, recorded order: checks the model), "two threads" (one per guest queue),
# "one thread, graphics first, compute inside graphics waits for the GPU".
# Not modelled: contention of two threads on shared caches, and any change in the GPU's own timing.
import sys, bisect, collections

path = sys.argv[1] if len(sys.argv) > 1 else 'C:/Dev/kyty_tools/trace_queues_2.txt'
S, Ls, Ds, Ws, Rs = [], [], [], [], []
kbusy = 0
for line in open(path, errors='ignore'):
    f = line.split()
    if not f: continue
    try:
        k = f[0]
        if k == 'S' and len(f) >= 11:
            S.append(dict(id=int(f[1]), q=min(int(f[2]), 1), enq=int(f[4]), start=int(f[5]), end=int(f[6]), wait=int(f[7]),
                          res=f[8], kind=int(f[9]), addr=int(f[10], 16)))
        elif k == 'L' and len(f) >= 6: Ls.append((int(f[4]), min(max(int(f[1]), 0), 1), int(f[2], 16), f[5]))
        elif k == 'D': Ds.append((int(f[2]), int(f[1], 16)))
        elif k == 'W': Ws.append((int(f[2]), int(f[1], 16)))
        elif k == 'R' and len(f) >= 5: Rs.append((int(f[3]), min(max(int(f[1]), 0), 1), int(f[2], 16), int(f[4])))
        elif k == 'K': kbusy += int(f[2]) - int(f[1])
    except ValueError:
        pass
S.sort(key=lambda s: s['start']); Ls.sort(); Ds.sort(); Ws.sort(); Rs.sort()
t0, t1 = S[0]['start'], S[-1]['end']
span = t1 - t0
print(f'trace {span / 1e9:.1f} s: {len(S)} calls, {len(Ls)} writes issued, {len(Ds)} deferred, {len(Rs)} guest waits evaluated '
      f'({sum(1 for r in Rs if r[3])} passed at once)')

# --- writes: issue -> (deferred ->) visible -------------------------------------------------------------------------
by_addr = collections.defaultdict(collections.deque)
for i, l in enumerate(Ls):
    if l[3] == 'release_mem': by_addr[l[2]].append(i)
deferred = {}                      # L index -> time the deferred operation ran
for t, addr in Ds:
    dq = by_addr.get(addr)
    if dq and Ls[dq[0]][0] <= t: deferred[dq.popleft()] = t
w_addr = collections.defaultdict(list)
for t, addr in Ws: w_addr[addr].append(t)
# every write: original time it became visible, issuing queue, delay from its packet
ev_orig = []                       # per L index: visible time
ev_delay = []
for i, l in enumerate(Ls):
    if i in deferred:
        d = deferred[i]; ws = w_addr.get(l[2], []); j = bisect.bisect_left(ws, d)
        ev_orig.append(ws[j] if j < len(ws) else d); ev_delay.append(d - l[0] + 20_000)
    else:
        ev_orig.append(l[0]); ev_delay.append(0)
order = sorted(range(len(Ls)), key=lambda i: ev_orig[i])
g_times = [ev_orig[i] for i in order]                       # all writes by visible time
a_times = collections.defaultdict(list); a_idx = collections.defaultdict(list)
for i in order:
    a_times[Ls[i][2]].append(ev_orig[i]); a_idx[Ls[i][2]].append(i)
def latest_write(addr, t, since=None):
    ts = a_times.get(addr)
    if not ts: return None
    j = bisect.bisect(ts, t) - 1
    if j < 0 or (since is not None and ts[j] < since): return None
    return a_idx[addr][j]
def latest_any(t):
    j = bisect.bisect(g_times, t) - 1
    return order[j] if j >= 0 else None

# --- units ----------------------------------------------------------------------------------------------------------
units = [[], []]
episode = {}; seen = set(); dropped = 0
li = ri = 0
stats = collections.Counter()
for s in S:
    prev = episode.get(s['id'])
    # events inside this call
    while li < len(Ls) and Ls[li][0] < s['start']: li += 1
    lj = li
    while lj < len(Ls) and Ls[lj][0] <= s['end']: lj += 1
    while ri < len(Rs) and Rs[ri][0] < s['start']: ri += 1
    rj = ri
    while rj < len(Rs) and Rs[rj][0] <= s['end']: rj += 1
    if prev and s['res'] == 'B' and s['addr'] == prev[0]:
        dropped += 1; li, ri = lj, rj
        continue
    u = dict(q=s['q'], d=s['end'] - s['start'], w=min(s['wait'], s['end'] - s['start']), start=s['start'], deps=[], cause=None,
             writes=[(i, Ls[i][0] - s['start']) for i in range(li, lj)])
    if s['id'] not in seen:
        seen.add(s['id'])
        c = latest_any(s['enq'])
        if c is not None: u['cause'] = (c, s['enq'] - ev_orig[c])
    if prev:
        wr = latest_write(prev[0], s['start'], prev[1])
        if wr is not None: u['deps'].append((wr, 0)); stats['release by a traced write'] += 1
        else:
            c = latest_any(s['start'])
            if c is not None: u['deps'].append((c, 0)); stats['release by something else'] += 1
    for k in range(ri, rj):
        t, q, addr, ok = Rs[k]
        if not ok: continue
        wr = latest_write(addr, t)
        if wr is None: stats['passed wait, writer not in the trace'] += 1
        elif Ls[wr][1] == s['q']: stats['passed wait, written by its own queue'] += 1
        else:
            stats['passed wait, written by the OTHER queue'] += 1
            u['deps'].append((wr, t - s['start']))
    li, ri = lj, rj
    units[s['q']].append(u)
    if s['res'] == 'B': episode[s['id']] = (s['addr'], s['start'])
    else: episode.pop(s['id'], None)
print(f'units: graphics {len(units[0])}, compute {len(units[1])}; failed retries dropped {dropped}')
print('dependencies:', dict(stats))
work = [sum(u['d'] for u in units[q]) for q in (0, 1)]
waitq = [sum(u['w'] for u in units[q]) for q in (0, 1)]
per_s = lambda ns: ns / 1e6 / (span / 1e9)
print(f'graphics {per_s(work[0]):.0f} ms/s ({per_s(waitq[0]):.0f} waiting for the GPU), compute {per_s(work[1]):.0f} ms/s '
      f'({per_s(waitq[1]):.0f} waiting), commands {per_s(kbusy):.0f} ms/s')

# --- simulation -----------------------------------------------------------------------------------------------------
def simulate(mode):
    sim = {}                                  # write index -> replay time it is visible
    nxt = [0, 0]
    def ready(u):
        r = t0
        if u['cause']:
            c, delay = u['cause']
            if c in sim: r = max(r, sim[c] + delay)
            elif ev_orig[c] >= t0: return None
        for wr, off in u['deps']:
            if wr in sim: r = max(r, sim[wr] - off)
            elif ev_orig[wr] >= t0 and Ls[wr][0] >= t0: return None
        return r
    def run(u, start):
        for i, off in u['writes']: sim[i] = start + off + ev_delay[i]
        return start + u['d']
    limited = collections.Counter()
    if mode == 'two':
        free = [t0, t0]
        while nxt[0] < len(units[0]) or nxt[1] < len(units[1]):
            best = None
            for q in (0, 1):
                if nxt[q] >= len(units[q]): continue
                u = units[q][nxt[q]]; r = ready(u)
                if r is None: continue
                st = max(free[q], r)
                if best is None or st < best[0]: best = (st, q, u, r > free[q])
            if best is None: raise SystemExit('two threads: nothing can run (dependency cycle)')
            st, q, u, waited = best
            limited[('graphics' if q == 0 else 'compute') + (' waited for a dependency' if waited else ' back to back')] += 1
            free[q] = run(u, st); nxt[q] += 1
        return max(free) - t0, limited
    t = t0
    if mode == 'recorded':
        allu = sorted(units[0] + units[1], key=lambda u: u['start'])
        for u in allu:
            r = ready(u)
            t = run(u, max(t, r if r is not None else t))
        return t - t0, limited
    # one thread: graphics first; compute runs while graphics waits for the GPU, or when graphics cannot run
    inside = 0
    while nxt[0] < len(units[0]) or nxt[1] < len(units[1]):
        heads = [units[q][nxt[q]] if nxt[q] < len(units[q]) else None for q in (0, 1)]
        rd = [ready(h) if h else None for h in heads]
        if heads[0] is not None and rd[0] is not None and rd[0] <= t:
            g = heads[0]; nxt[0] += 1
            end = run(g, t)
            cur = end - g['w']                # the wait is taken at the end of the unit
            while g['w'] >= 200_000 and cur < end and nxt[1] < len(units[1]):
                c = units[1][nxt[1]]; rc = ready(c)
                if rc is None or rc > cur: break
                cur = run(c, cur); nxt[1] += 1; inside += c['d']
            t = max(end, cur)
            limited['graphics'] += 1
        elif heads[1] is not None and rd[1] is not None and rd[1] <= t:
            t = run(heads[1], t); nxt[1] += 1
            limited['compute between graphics'] += 1
        else:
            cands = [r for r in rd if r is not None]
            if not cands: raise SystemExit('one thread: nothing can run (dependency cycle)')
            t = max(t, min(cands)); limited['thread idle until a dependency'] += 1
    limited['compute ms/s run inside graphics waits'] = round(per_s(inside))
    return t - t0, limited

rec, _ = simulate('recorded')
print(f'recorded order on one thread (model check): {rec / 1e9:.2f} s vs {span / 1e9:.2f} s recorded')
for mode, name in (('two', 'TWO THREADS, one per guest queue'), ('overlap', 'ONE THREAD, graphics first, compute inside its GPU waits')):
    dur, lim = simulate(mode)
    print(f'{name}: {dur / 1e9:.2f} s -> {(rec / dur - 1) * 100:+.1f}% frame rate vs the model check ({(span / dur - 1) * 100:+.1f}% vs recorded)')
    print('    ', dict(lim))
