# 12-25: table of "[diag] exec idle 2s" lines (KYTY_DIAG_IDLE=1) beside the frame breakdown before each.
# usage: python idle_lines.py <log> [last N]
import re
import sys

path = sys.argv[1]
last = int(sys.argv[2]) if len(sys.argv) > 2 else 40
rows = []
fb = ''
with open(path, 'r', errors='replace') as f:
    for line in f:
        if 'frame breakdown 2s' in line:
            m = re.search(r'2s: ([\d.]+) fps.*working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)', line)
            if m:
                fb = 'fps %5s work %4s gpuwait %3s idle %3s' % m.groups()
        elif 'exec idle 2s' in line:
            m = re.search(r'2s: (\d+) gaps (\d+) ms/s \(commands from other threads ran inside for (\d+)\): until a label or '
                          r'interrupt reached the guest (\d+), guest until its submission (\d+), command processor takes it '
                          r'(\d+), parses to the first operation (\d+), resolve thread \+ wake (\d+)', line)
            n = re.search(r'enqueued inside the gap (\d+) \((\d+) ms/s\), enqueued before but taken inside (\d+) \((\d+)\), '
                          r'taken before (\d+) \((\d+)\)', line)
            g = re.search(r'under 50 us (\d+) \((\d+) ms/s\), under 200 us (\d+) \((\d+)\), under 1 ms (\d+) \((\d+)\), '
                          r'under 5 ms (\d+) \((\d+)\), longer (\d+) \((\d+)\)', line)
            d = re.search(r'run dry: (\d+), (\d+) ms/s', line)
            if m and n and g and d:
                rows.append('%s | gaps %4s idle %3s (urgent %2s): signal %3s guest %3s cp %s parse %s wake %s | new-sub %3s (%3s) '
                            'before %3s taken-before %3s (%s) | <1ms %4d (%2d) 1-5ms %3s (%3s) >5ms %2s (%3s) | drain %4s %3s' % (
                                fb, m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], n[1], n[2], n[3], n[5], n[6],
                                int(g[1]) + int(g[3]) + int(g[5]), int(g[2]) + int(g[4]) + int(g[6]), g[7], g[8], g[9], g[10],
                                d[1], d[2]))
for row in rows[-last:]:
    print(row)
print(len(rows), 'lines')
