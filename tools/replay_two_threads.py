# Replays a GPU-thread trace (C:/Dev/kyty_trace_queues.txt, see TraceOn() in graphicsRun.cpp) as if each guest
# queue had a thread of its own, keeping the dependencies the trace shows:
#   - a queue's segments stay in order on its thread, each as long as it was (GPU waits included);
#   - a submission cannot start before the guest enqueued it; the guest's delay after the latest
#     guest-visible event (a label write, a flip) before the enqueue is kept ("causal" arrival);
#   - a submission blocked on a guest wait resumes when the write that released it has happened; a label
#     written by a deferred operation keeps its delay from the packet that issued it to the host tick being done;
#   - failed retries of a blocked submission (the single thread polls) cost nothing.
# Not modelled (so the result is an upper bound): contention of the two threads on shared caches and the GPU.
import sys, bisect, collections

path = sys.argv[1] if len(sys.argv) > 1 else 'C:/Dev/kyty_tools/trace_queues_1.txt'
S, K, L, D, W = [], [], [], [], []
for line in open(path, errors='ignore'):
    f = line.split()
    if not f: continue
    try:
        if f[0] == 'S' and len(f) >= 11:
            S.append(dict(id=int(f[1]), q=min(int(f[2]), 1), type=int(f[3]), enq=int(f[4]), start=int(f[5]), end=int(f[6]),
                          wait=int(f[7]), res=f[8], kind=int(f[9]), addr=int(f[10], 16)))
        elif f[0] == 'K': K.append((int(f[1]), int(f[2]), int(f[3])))
        elif f[0] == 'L': L.append(dict(q=int(f[1]), addr=int(f[2], 16), t=int(f[4]), op=' '.join(f[5:])))
        elif f[0] == 'D': D.append((int(f[1], 16), int(f[2])))
        elif f[0] == 'W': W.append((int(f[1], 16), int(f[2])))
    except ValueError:
        pass
S.sort(key=lambda s: s['start'])
t0, t1 = S[0]['start'], S[-1]['end']
span = (t1 - t0) / 1e6
flips = sum(1 for s in S if s['type'] == 1 and s['res'] == 'C')
print(f'trace: {span:.0f} ms, {len(S)} Process() calls, {flips} flips = {flips / span * 1000:.2f} fps, {len(K)} commands, '
      f'{len(L)} label/data writes issued, {len(D)} deferred, {len(W)} written')

# --- the original timeline --------------------------------------------------------------------------------------
busy = [0, 0]; wait = [0, 0]; calls = [0, 0]; blocked = [0, 0]
for s in S:
    busy[s['q']] += s['end'] - s['start']; wait[s['q']] += s['wait']; calls[s['q']] += 1
    blocked[s['q']] += s['res'] == 'B'
kbusy = sum(e - b for b, e, _ in K)
for q, name in enumerate(('graphics', 'compute')):
    print(f'  {name}: {busy[q] / 1e6 / span * 1000:.0f} ms/s in {calls[q]} calls ({wait[q] / 1e6 / span * 1000:.0f} waiting for the GPU), '
          f'{blocked[q]} calls ended blocked on a guest wait')
print(f'  commands: {kbusy / 1e6 / span * 1000:.0f} ms/s; idle: {(t1 - t0 - busy[0] - busy[1] - kbusy) / 1e6 / span * 1000:.0f} ms/s')
kinds = collections.Counter((s['q'], s['kind']) for s in S if s['res'] == 'B')
print('  blocked calls by (queue, kind 1 wait_reg_mem 2 semaphore 3 occlusion 5 other):', dict(kinds))

# --- labels: issue -> deferred -> written ---------------------------------------------------------------------------
by_addr_L = collections.defaultdict(list)
for i, l in enumerate(L): by_addr_L[l['addr']].append(i)
l_def = {}   # L index -> time its deferred operation ran
ptr = collections.defaultdict(int)
for addr, t in sorted(D, key=lambda d: d[1]):
    idx = by_addr_L.get(addr, [])
    p = ptr[addr]
    while p < len(idx) and L[idx[p]]['op'] != 'release_mem': p += 1
    if p < len(idx) and L[idx[p]]['t'] <= t:
        l_def[idx[p]] = t; ptr[addr] = p + 1
w_by_addr = collections.defaultdict(list)
for addr, t in W: w_by_addr[addr].append(t)
for times in w_by_addr.values(): times.sort()
lat = sorted((l_def[i] - L[i]['t']) / 1e3 for i in l_def)
if lat:
    print(f'  deferred labels: {len(lat)}; issue -> host tick done: median {lat[len(lat) // 2]:.0f} us, 90% {lat[len(lat) * 9 // 10]:.0f} us')

# --- replay ---------------------------------------------------------------------------------------------------------
def replay(threads, causal=True):
    free = [t0] * 2
    events_t, events_sim = [], []           # guest-visible events: original time -> replay time
    writes_t   = collections.defaultdict(list)  # addr -> original times of its writes (sorted)
    writes_sim = collections.defaultdict(list)  # addr -> their replay times
    def add_write(addr, t, sim):
        ts = writes_t[addr]; i = bisect.bisect(ts, t); ts.insert(i, t); writes_sim[addr].insert(i, sim)
    def add_event(t, sim):
        i = bisect.bisect(events_t, t); events_t.insert(i, t); events_sim.insert(i, sim)
    def shift_at(t):                         # how much earlier the latest guest-visible event before t happened
        i = bisect.bisect(events_t, t) - 1
        return (events_t[i] - events_sim[i]) if i >= 0 else 0
    li = 0
    Ls = sorted(range(len(L)), key=lambda i: L[i]['t'])
    episode = {}                             # submission id -> (addr, kind, original time of the first block)
    limited = collections.Counter()
    total_end = t0
    for s in S:
        q = s['q'] if threads == 2 else 0
        d = s['end'] - s['start']
        prev = episode.get(s['id'])
        if prev and s['res'] == 'B' and s['addr'] == prev[0] and s['kind'] == prev[1]:
            limited['failed retry dropped'] += 1
            if threads == 1: free[0] += d    # the single thread did spend it
            continue
        ready = free[q]; why = 'thread'
        if prev is None:
            arrive = s['enq'] - (shift_at(s['enq']) if causal else 0)
            if arrive > ready: ready, why = arrive, 'guest'
        else:
            addr, kind, since = prev
            ts = writes_t.get(addr, [])
            i = bisect.bisect(ts, s['start']) - 1
            if i >= 0 and ts[i] >= since:
                rel = writes_sim[addr][i]; tag = 'label'
            else:
                rel = s['start'] - shift_at(s['start']); tag = 'unknown release'
            if rel > ready: ready, why = rel, tag
        limited[why] += 1
        start = ready; end = start + d
        free[q] = end; total_end = max(total_end, end)
        delta = s['start'] - start            # this segment runs this much earlier than it did
        while li < len(Ls) and L[Ls[li]]['t'] <= s['end']:
            i = Ls[li]; li += 1
            l = L[i]
            if l['t'] < s['start']: continue
            sim = l['t'] - delta
            if i in l_def:
                done = l_def[i]
                ws = w_by_addr.get(l['addr'], [])
                j = bisect.bisect_left(ws, done)
                wt = ws[j] if j < len(ws) else done
                sim_w = sim + (done - l['t']) + 20_000   # deferred: the tick's delay is kept, then written
                add_write(l['addr'], wt, sim_w); add_event(wt, sim_w)
            else:
                add_write(l['addr'], l['t'], sim); add_event(l['t'], sim)
        if s['type'] == 1: add_event(s['end'], end)
        if s['res'] == 'B': episode[s['id']] = (s['addr'], s['kind'], s['start'])
        else: episode.pop(s['id'], None)
    return (total_end - t0) / 1e6, limited

one, lim1 = replay(1)
two, lim2 = replay(2)
two_fixed, lim3 = replay(2, causal=False)
print(f'replay on ONE thread (check of the model): {one:.0f} ms vs {span:.0f} ms recorded -> {flips / one * 1000:.2f} fps')
print(f'replay on TWO threads, guest keeps its reaction delays: {two:.0f} ms -> {flips / two * 1000:.2f} fps ({(span / two - 1) * 100:+.0f}% vs recorded, {(one / two - 1) * 100:+.0f}% vs one-thread replay)')
print('   what each kept call waited for last:', dict(lim2))
print(f'replay on TWO threads, guest enqueues at the recorded times (no guest speed-up): {two_fixed:.0f} ms -> {flips / two_fixed * 1000:.2f} fps')
print('   what each kept call waited for last:', dict(lim3))
