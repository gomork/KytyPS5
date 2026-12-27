# What if only some walker waits were left? (sync_sim.py's model) Usage: sync_whatif.py trace
import sys, random
src = open('C:/Dev/kyty_tools/sync_sim.py').read().rsplit('main()', 1)[0]
exec(src)
G, W, F = load(sys.argv[1])
t0, t1, bufs, waits = prepare(G, W, F)
seconds = (t1 - t0) / 1e8; frames = F[-1][1] - F[0][1]
base, _, _ = replay(t0, t1, bufs, waits)
def show(name, ws, removed=()):
    sim, kept, busy = replay(t0, t1, bufs, ws, removed=removed)
    left = sum(kept.values())
    print(f'  {name:58s} {frames / (sim / 1e8):6.2f} fps ({100 * (base / sim - 1):+5.1f}%)  waits left {left / 1e5 / (sim / 1e8):4.0f} ms/s in {len([w for w in ws if w[3] not in removed]) / seconds:5.0f}/s')
show('as it is', waits)
random.seed(1)
walker = [w for w in waits if w[3] == 'walker']
for keep in (0.5, 0.2, 0.1, 0.05, 0.02, 0.01, 0.0):
    ws = [w if w[3] != 'walker' or random.random() < keep else (w[0], w[1], w[2], 'gone') for w in waits]
    show(f'walker waits: {keep * 100:.0f}% left ({len(walker) * keep / frames:.1f} per frame)', ws, removed={'gone'})
    if keep in (0.1, 0.02, 0.0):
        show(f'   ... and no game-fault / other waits', ws, removed={'gone'} | {k for k in set(w[3] for w in waits) if k != 'walker'})
