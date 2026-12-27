# Per-operation numbers of the last N "frame breakdown" windows of a log (scene-independent): execution-thread
# time, CPU and wait per executed operation, GPU time per operation, and the walker waits by reader.
import re, sys, statistics
log = sys.argv[1]; n = int(sys.argv[2]) if len(sys.argv) > 2 else 25
text = open(log, errors='ignore').read()
fb = [tuple(map(float, m.groups())) for m in re.finditer(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s \((\d+) buffers.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)', text)][-n:]
pl = [float(m.group(1)) / 2 for m in re.finditer(r'pipeline 2s: command processor thread \d+ ms/s in submissions, (\d+) operations emitted', text)][-n:]
a = [statistics.mean(c) for c in zip(*fb)]; ops = statistics.mean(pl)
print(f'{log}: last {len(fb)} windows: fps {a[0]:.2f}, {ops:.0f} ops/s, thread {a[3]/ops*1000:.3f} us per op = cpu {(a[3]-a[4])/ops*1000:.3f} + wait {a[4]/ops*1000:.3f}; gpu {a[1]/ops*1000:.3f} us per op; waiting {a[4]:.0f} ms/s')
last = [m.group(0) for m in re.finditer(r'\[0x[0-9a-f]+ q[-0-9]+ [a-z ]+uses \d+: \d+x [\d.]+ ms', text)][-14:]
seen = {}
for item in last: seen[item.split(':')[0]] = item
print('  readers:', '; '.join(v for v in seen.values() if not v.endswith(' 0x 0.0 ms')))
