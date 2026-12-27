# 12-25: replays a queue trace taken under the STAGED PIPELINE (C:/Dev/kyty_trace_on, see TraceOn() in graphicsRun.cpp)
# as if each guest queue had an execution thread of its own. Units = pieces of the command processor's work (a unit
# begins with a Process() call, behind a guest wait, behind a noted label, behind a wait for the execution); each has
# the time its operations took on the execution thread (X). A unit may start when:
#   - the unit before it on its queue's thread is done;
#   - (first unit of a submission) the guest has enqueued it: its delay after the latest guest-visible event (a label
#     landing, a flip) before the enqueue is kept;
#   - a guest wait in front of it that passed: the operation that wrote the label it read (the latest noted write to
#     that address) has executed - on whichever thread;
#   - the command processor waited for an operation there (E): that operation has executed;
#   - (after a block that is not a label wait) the same delay after the latest guest-visible event.
# Commands from other threads (K: faults, label landings) are a load put on one of the threads or on none.
# Not modelled, so the result is an UPPER BOUND: the two threads meeting in shared caches (locks), the GPU's own
# timing with two streams, the operation queues' back-pressure.
import sys, bisect, collections

path = sys.argv[1]
P, X, N, E, R, K, Wl = [], {}, [], [], [], [], []
for line in open(path, errors='ignore'):
    f = line.split()
    if not f: continue
    try:
        k = f[0]
        if k == 'P' and len(f) >= 12:
            P.append(dict(unit=int(f[1]), id=int(f[2]), q=min(int(f[3]), 1), type=int(f[4]), enq=int(f[5]), start=int(f[6]),
                          end=int(f[7]), blocked=int(f[8]), res=f[9], kind=int(f[10]), addr=int(f[11], 16)))
        elif k == 'X' and len(f) >= 10:
            u = int(f[1])
            x = dict(first=int(f[3]), last=int(f[4]), start=int(f[5]), end=int(f[6]), busy=int(f[7]), wait=int(f[8]), count=int(f[9]))
            if u in X:   # (a unit cut in two by the trace switch: join)
                o = X[u]; o['last'] = x['last']; o['end'] = x['end']; o['busy'] += x['busy']; o['wait'] += x['wait']; o['count'] += x['count']
            else: X[u] = x
        elif k == 'N' and len(f) >= 6: N.append((int(f[2]), int(f[1]), int(f[3], 16), int(f[5])))      # unit, seq, addr, known
        elif k == 'E' and len(f) >= 5: E.append((int(f[1]), int(f[2]), int(f[3]), int(f[4])))          # unit, seq, begin, end
        elif k == 'R' and len(f) >= 6: R.append((int(f[5]), int(f[2], 16), int(f[3]), int(f[4])))      # unit, addr, time, passed
        elif k == 'K' and len(f) >= 5: K.append((int(f[1]), int(f[2]), int(f[3]), int(f[4])))          # start, end, wait, nested
        elif k == 'W' and len(f) >= 3: Wl.append((int(f[2]), int(f[1], 16)))
    except ValueError:
        pass
P.sort(key=lambda p: p['unit'])
if len(P) < 10 or not X:
    print('not a pipeline trace (no P / X lines)'); sys.exit(0)
u0 = P[0]['unit']
u1 = max(max(X), P[-1]['unit'])
p_units = [p['unit'] for p in P]
def seg(u): return bisect.bisect_right(p_units, u) - 1
units = range(u0, u1 + 1)
n = u1 - u0 + 1
segq = [P[seg(u)]['q'] for u in units]
busy = [0] * n; gwait = [0] * n; count = [0] * n; o_start = [0] * n; o_end = [0] * n
last_end = P[0]['start']
for i, u in enumerate(units):
    x = X.get(u)
    if x:
        busy[i] = x['busy']; gwait[i] = x['wait']; count[i] = x['count']; o_start[i] = x['start']; o_end[i] = x['end']; last_end = x['end']
    else:
        o_start[i] = o_end[i] = last_end
t0 = min(P[0]['start'], next(o_start[i] for i in range(n) if busy[i]))
t1 = max(o_end)
span = t1 - t0
flips = sum(1 for p in P if p['type'] == 1 and p['res'] == 'C')
x_starts = [o_start[i] for i in range(n)]
# K: its own time, put on the unit that executes next
kload = [0] * n; ktotal = 0
for s, e, w, nested in K:
    if s < t0 or e > t1: continue
    d = max(e - s - nested, 0); ktotal += d
    i = bisect.bisect_left(x_starts, s)
    while i < n and not busy[i]: i += 1
    if i < n: kload[i] += d
qb = [sum(busy[i] for i in range(n) if segq[i] == q) for q in (0, 1)]
qw = [sum(gwait[i] for i in range(n) if segq[i] == q) for q in (0, 1)]
ms = lambda ns: ns / 1e6 / (span / 1e9)
print(f'trace {span / 1e9:.1f} s, {flips} flips = {flips / span * 1e9:.2f} fps; {len(P)} Process() calls, {n} units ({sum(1 for b in busy if b)} with '
      f'operations, {sum(count)} operations), {len(N)} noted writes, {len(R)} guest waits ({sum(1 for r in R if r[3])} passed), {len(E)} waits '
      f'for execution, {len(K)} commands')
print(f'execution thread, ms/s: graphics {ms(qb[0]):.0f} (GPU waits {ms(qw[0]):.0f}), compute {ms(qb[1]):.0f} (GPU waits {ms(qw[1]):.0f}), '
      f'commands from other threads {ms(ktotal):.0f}, idle {ms(span - qb[0] - qb[1] - ktotal):.0f}')
cp = [0, 0]; cpb = [0, 0]
for p in P:
    cp[p['q']] += p['end'] - p['start']; cpb[p['q']] += p['blocked']
print(f'command processor thread, ms/s: graphics {ms(cp[0]):.0f} (of it blocked on the execution thread {ms(cpb[0]):.0f}), '
      f'compute {ms(cp[1]):.0f} ({ms(cpb[1]):.0f})')
print(f'ceiling if the queues were independent: x{span / max(max(qb) + 0, 1) :.2f} (graphics alone) ... x{span / (max(qb) + ktotal):.2f} '
      f'(graphics + the commands)')

# per unit: waits in front of it, waits for execution, writes it ends with
r_by = collections.defaultdict(list)
for u, addr, t, passed in R: r_by[u].append((addr, t, passed))
e_by = collections.defaultdict(list)
for u, seq, b, e in E: e_by[u].append(seq)
n_by = collections.defaultdict(list)
for j, (u, seq, addr, known) in enumerate(N): n_by[u].append(j)
# operation sequence -> unit
xs = sorted((x['first'], u) for u, x in X.items())
xs_first = [a for a, _ in xs]
def unit_of_seq(seq):
    i = bisect.bisect_right(xs_first, seq) - 1
    if i < 0: return None
    u = xs[i][1]
    return u if X[u]['last'] >= seq else None
# label landings: W (addr, time) -> the noted write it lands
n_addr = collections.defaultdict(list)
for j, (u, seq, addr, known) in enumerate(N):
    if u0 <= u <= u1: n_addr[addr].append(j)
landing = {}                       # N index -> delay from its unit's end to the landing
ptr = collections.defaultdict(int); prev_w = collections.defaultdict(int)
for t, addr in sorted(Wl):
    lst = n_addr.get(addr)
    if not lst: continue
    p = ptr[addr]
    while p < len(lst) and o_end[N[lst[p]][0] - u0] < prev_w[addr]: p += 1    # executed before the previous landing: never lands
    if p < len(lst) and o_end[N[lst[p]][0] - u0] <= t:
        landing[lst[p]] = t - o_end[N[lst[p]][0] - u0]; p += 1
    ptr[addr] = p; prev_w[addr] = t
if landing:
    d = sorted(landing.values())
    print(f'label landings matched: {len(d)} (execution -> landing: median {d[len(d) // 2] / 1e3:.0f} us, 90% {d[len(d) * 9 // 10] / 1e3:.0f} us)')

first_seg_unit = set(p_units)
seg_cost = {}                      # unit -> the command processor's own time for it (segment cost by operation count)
for gi, p in enumerate(P):
    a = p['unit']; b = (P[gi + 1]['unit'] if gi + 1 < len(P) else u1 + 1)
    cost = max(p['end'] - p['start'] - p['blocked'], 0)
    ops = sum(count[u - u0] for u in range(a, b))
    for u in range(a, b):
        seg_cost[u] = cost * count[u - u0] // ops if ops else (cost if u == a else 0)

def replay(lanes, k_on, cp_mode, locked=0.0):
    # lanes 1|2; k_on: None (the commands cost nothing), 0 / 1 (on that queue's thread), 'same' (one thread: where they were);
    # cp_mode: 'free' (the command processor is never the limit), 'two' (one per queue), 'one' (one for both)
    free = [t0, t0]; cpfree = [t0, t0]
    spans = ([], [])
    r_end = [0] * n; r_cp = [0] * n
    ev_t, ev_s = [], []
    def add_event(t, s):
        i = bisect.bisect(ev_t, t); ev_t.insert(i, t); ev_s.insert(i, s)
    def shift_at(t):
        i = bisect.bisect(ev_t, t) - 1
        return (ev_t[i] - ev_s[i]) if i >= 0 else 0
    last_write = {}                # addr -> N index of the latest noted write
    started = set(); episode = {}
    why = collections.Counter(); cross = collections.Counter()
    prev_end = t0
    for i, u in enumerate(units):
        q = segq[i]; lane = q if lanes == 2 else 0
        pr, er = t0, t0; pw, ew = 'thread', 'thread'      # parse-ready, exec-ready
        if u in first_seg_unit:
            p = P[seg(u)]
            if p['id'] not in started:
                started.add(p['id'])
                if p['enq']:
                    a = p['enq'] - shift_at(p['enq'])
                    if a > pr: pr, pw = a, 'guest'
            else:
                ep = episode.get(p['id'])
                if ep and ep != 1:
                    a = p['start'] - shift_at(p['start'])
                    if a > pr: pr, pw = a, 'unknown release'
            if p['res'] == 'B': episode[p['id']] = p['kind']
            else: episode.pop(p['id'], None)
        for addr, t, passed in r_by.get(u, ()):
            if not passed: continue
            j = last_write.get(addr)
            if j is None:
                cross['wait passed, writer not in the trace'] += 1
                continue
            wu = N[j][0] - u0
            other = segq[wu] != q
            cross['wait passed on a label of the OTHER queue' if other else 'wait passed on a label of its own queue'] += 1
            a = r_end[wu]
            if not N[j][3] and j in landing: a += landing[j]
            if a > er: er, ew = a, ('label of the other queue' if other else 'own label')
            if r_cp[wu] > pr: pr, pw = r_cp[wu], 'label parsed'
        for seq in e_by.get(u, ()):
            wu = unit_of_seq(seq)
            if wu is None or wu < u0 or wu >= u: continue
            other = segq[wu - u0] != q
            cross['waited for an operation of the OTHER queue' if other else 'waited for an operation of its own queue'] += 1
            if r_end[wu - u0] > pr: pr, pw = r_end[wu - u0], ('execution of the other queue' if other else 'own execution')
        if cp_mode == 'free':
            done = pr
        else:
            c = q if cp_mode == 'two' else 0
            if cpfree[c] > pr: pw = 'command processor'
            done = max(cpfree[c], pr) + seg_cost[u]
            cpfree[c] = done
        r_cp[i] = done
        ready = max(done, er)
        tag = ew if er >= done else pw
        d = busy[i]
        if k_on == 'same' or k_on == lane: d += kload[i]
        if busy[i] or d:
            start = max(free[lane], ready)
            why[tag if ready > free[lane] else 'thread'] += 1
            end = start + d
            free[lane] = end
            if lanes == 2: spans[lane].append((start, end))
        else:
            end = max(ready, prev_end if lanes == 1 else free[lane])
        r_end[i] = end
        prev_end = end
        for j in n_by.get(u, ()):
            last_write[N[j][2]] = j
            if j in landing: add_event(o_end[i] + landing[j], end + landing[j])
            elif N[j][3]: add_event(o_end[i], end)
        if u in first_seg_unit and P[seg(u)]['type'] == 1: add_event(o_end[i], end)
    # time both threads work at once
    both = 0; a, b = spans; i = j = 0
    while i < len(a) and j < len(b):
        lo = max(a[i][0], b[j][0]); hi = min(a[i][1], b[j][1])
        if hi > lo: both += hi - lo
        if a[i][1] < b[j][1]: i += 1
        else: j += 1
    replay.both = both
    return max(max(free), max(r_end)) - t0, why, cross

def show(name, lanes, k_on, cp_mode, base=None, locked=0.0, quiet=False):
    total, why, cross = replay(lanes, k_on, cp_mode, locked)
    fps = flips / total * 1e9
    gain = f' = {(span / total - 1) * 100:+.0f}% vs recorded' + (f', {(base / total - 1) * 100:+.0f}% vs the one-thread replay' if base else '')
    print(f'{name}: {total / 1e6:.0f} ms -> {fps:.2f} fps{gain}')
    if not quiet: print('     a unit with operations last waited for:', dict(why.most_common()))
    return total, cross

one, cross = show('ONE execution thread (check of the model; recorded %.0f ms)' % (span / 1e6), 1, 'same', 'free')
print('     guest waits and waits for execution:', dict(cross.most_common()))
show('TWO threads, commands from other threads free, command processor free (ceiling of the model)', 2, None, 'free', one)
show('TWO threads, the commands on the COMPUTE thread, command processor free', 2, 1, 'free', one)
show('TWO threads, the commands on the GRAPHICS thread, command processor free', 2, 0, 'free', one)
show('TWO threads, the commands on the compute thread, ONE command processor thread per queue', 2, 1, 'two', one)
show('TWO threads, the commands on the compute thread, ONE command processor thread for both', 2, 1, 'one', one)
# One lock both threads need for a share f of their work: while both work, each advances at 1/(2f) of its speed when
# 2f > 1 (a fluid estimate: the time both work stretches by 2f - 1).
total, _, _ = replay(2, 1, 'free')
both = replay.both
print(f'with the commands on the compute thread both threads work at once for {both / 1e6:.0f} ms of {total / 1e6:.0f} ms')
for share in (0.5, 0.6, 0.7, 0.8, 0.9, 1.0):
    est = total + both * max(2 * share - 1, 0)
    print(f'   if {share * 100:.0f}% of the work needs ONE shared lock: {est / 1e6:.0f} ms = {(span / est - 1) * 100:+.0f}% vs recorded')
