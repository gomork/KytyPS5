# Replays a sync trace (C:/Dev/kyty_trace_sync.txt, written while C:/Dev/kyty_trace_sync_on exists) to answer
# "what would the frame rate be if this kind of GPU wait were not there / the CPU or GPU work were cheaper".
#   G tick submit begin end queue   one command buffer (host clock, 10 ns units)
#   W tick begin end kind           one wait of the execution thread for a tick
#   F clock frames                  every 2 s: presented frames so far
# Model: the execution thread's time between waits is CPU work that stays as it is (times cpu scale); each
# buffer costs the GPU what it cost (end - max(begin, previous end), times gpu scale) and starts when it is
# submitted and the GPU is free (plus the start latency it showed); a wait that is kept ends when its buffer
# ends in the replay (plus the wake-up time it showed); a removed wait takes no time.
import sys, collections

def load(path):
    G, W, F = {}, [], []
    for line in open(path, errors='ignore'):
        p = line.split()
        try:
            if p[0] == 'G' and len(p) >= 6: G[int(p[1])] = (int(p[2]), int(p[3]), int(p[4]), int(p[5]))
            elif p[0] == 'W' and len(p) >= 5: W.append((int(p[2]), int(p[3]), int(p[1]), p[4]))
            elif p[0] == 'F' and len(p) >= 3: F.append((int(p[1]), int(p[2])))
        except ValueError:
            pass
    return G, W, F

def group(kind):
    if kind.startswith('walker'): return 'walker'
    return kind

def prepare(G, W, F):
    t0, t1 = F[0][0], F[-1][0]
    ticks = sorted(t for t, g in G.items() if t0 <= g[0] <= t1)
    bufs, prev_end = [], None
    for t in ticks:
        s, b, e, q = G[t]
        if prev_end is None: prev_end = b
        dur = max(0, e - max(b, prev_end))
        lat = max(0, b - max(s, prev_end))
        bufs.append((t, s, dur, min(lat, 100000), e))   # latency capped at 1 ms
        prev_end = max(prev_end, e)
    waits = sorted(w for w in W if t0 <= w[0] and w[1] <= t1)
    # (waits that overlap a previous one are clipped)
    clean, last_end = [], t0
    for b, e, tick, kind in waits:
        b = max(b, last_end)
        if e <= b: continue
        clean.append((b, e, tick, group(kind)))
        last_end = e
    return t0, t1, bufs, clean

def replay(t0, t1, bufs, waits, removed=(), cpu=1.0, gpu=1.0):
    by_tick = {b[0]: i for i, b in enumerate(bufs)}
    real_end = {b[0]: b[4] for b in bufs}
    events = [(b[1], 0, i) for i, b in enumerate(bufs)] + [(w[0], 1, i) for i, w in enumerate(waits)]
    events.sort()
    submit = [None] * len(bufs)
    end = [None] * len(bufs)
    done, gpu_free, gpu_busy = 0, 0.0, 0.0   # buffers replayed so far (in tick order)
    real, sim = t0, 0.0
    kept_wait = collections.Counter()
    def run_gpu(upto):
        nonlocal done, gpu_free, gpu_busy
        while done <= upto:
            if submit[done] is None: return False
            start = max(gpu_free, submit[done] + bufs[done][3])
            end[done] = start + bufs[done][2] * gpu
            gpu_busy += bufs[done][2] * gpu
            gpu_free = end[done]
            done += 1
        return True
    for time, what, i in events:
        if time > real:
            sim += (time - real) * cpu
            real = time
        if what == 0:
            submit[i] = sim
            continue
        b, e, tick, kind = waits[i]
        if kind in removed:
            real = max(real, e)
            continue
        j = by_tick.get(tick)
        if j is not None and run_gpu(j):
            after = min(max(0, e - real_end[tick]), 50000)   # wake-up, capped at 0.5 ms
            ended = max(sim, end[j] + after)
        else:
            ended = sim + (e - max(b, real))   # its buffer is not in the trace: as it was
        kept_wait[kind] += ended - sim
        sim = ended
        real = max(real, e)
    if t1 > real: sim += (t1 - real) * cpu
    run_gpu(len(bufs) - 1)
    return sim, kept_wait, gpu_busy

def main():
    path = sys.argv[1] if len(sys.argv) > 1 else 'C:/Dev/kyty_trace_sync.txt'
    G, W, F = load(path)
    if len(F) < 2: print('no F lines'); return
    t0, t1, bufs, waits = prepare(G, W, F)
    seconds = (t1 - t0) / 1e8
    frames = F[-1][1] - F[0][1]
    ms = lambda x: x / 1e5
    print(f'trace: {seconds:.1f} s, {frames} frames = {frames / seconds:.2f} fps, {len(bufs)} buffers, {len(waits)} waits')
    by_kind, count = collections.Counter(), collections.Counter()
    for b, e, tick, kind in waits:
        by_kind[kind] += e - b; count[kind] += 1
    total_wait = sum(by_kind.values())
    print(f'waits {ms(total_wait) / seconds:.0f} ms/s: ' + ', '.join(
        f'{k} {ms(v) / seconds:.0f} ms/s in {count[k] / seconds:.0f}/s ({ms(v) / count[k]:.2f} ms each)' for k, v in by_kind.most_common()))
    print(f'GPU busy {ms(sum(b[2] for b in bufs)) / seconds:.0f} ms/s; execution thread outside waits {1000 - ms(total_wait) / seconds:.0f} ms/s')
    kinds = [k for k, v in by_kind.most_common()]
    base, kept, busy = replay(t0, t1, bufs, waits)
    print(f'replay of the trace as it is: {ms(base) / 1000:.2f} s for {seconds:.2f} s real (model error {100 * (ms(base) / 1000 / seconds - 1):+.1f}%)')
    def show(name, **kw):
        sim, kept, busy = replay(t0, t1, bufs, waits, **kw)
        waits_left = sum(kept.values())
        print(f'  {name:46s} {frames / (ms(sim) / 1000):6.2f} fps ({100 * (base / sim - 1):+5.1f}%)  waits left {ms(waits_left) / (ms(sim) / 1000):4.0f} ms/s')
    show('as it is')
    for k in kinds: show(f'without {k} waits', removed={k})
    faults = {k for k in kinds if 'fault' in k}
    if faults: show('without game-fault waits', removed=faults)
    show('without census + walker', removed={'census', 'walker'})
    show('without census + walker + game faults', removed={'census', 'walker'} | faults)
    show('without any wait', removed=set(kinds))
    show('CPU work x 0.75', cpu=0.75)
    show('CPU work x 0.5', cpu=0.5)
    show('GPU work x 0.75', gpu=0.75)
    show('GPU work x 0.5', gpu=0.5)
    show('CPU x 0.5 and GPU x 0.5', cpu=0.5, gpu=0.5)
    show('CPU x 0.5, without any wait', cpu=0.5, removed=set(kinds))
    show('GPU x 0.5, without any wait', gpu=0.5, removed=set(kinds))

main()
