# 12-25: for each "frame breakdown 2s" line of a log: fps, GPU wait, idle, and from the same 2 s block the walker window
# batch line, the sync downloads line and the top walker waits. usage: python phase_lines.py <log> [last N] [min gpuwait]
import re
import sys

path = sys.argv[1]
last = int(sys.argv[2]) if len(sys.argv) > 2 else 30
blocks = []
cur = None
with open(path, 'r', errors='replace') as f:
    for line in f:
        if 'frame breakdown 2s' in line:
            m = re.search(r'2s: ([\d.]+) fps.*working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)', line)
            cur = {'fb': 'fps %5s work %4s gpuwait %3s idle %3s' % m.groups() if m else '?', 'lines': []}
            blocks.append(cur)
        elif cur is not None:
            if 'walker window batch 2s' in line:
                m = re.search(r'2s: (\d+) walk downloads.*?\((\d+) ms\); (\d+) remembered windows joined them \((\d+) with', line)
                n = re.search(r'(\d+) windows remembered, (\d+) forgotten', line)
                if m and n:
                    cur['lines'].append('batch %s (%s ms) joined %s (%s bytes) remembered %s forgotten %s' % (m[1], m[2], m[3], m[4], n[1], n[2]))
            elif 'sync downloads 2s' in line:
                cur['lines'].append(line.strip()[7:160])
            elif 'walker waits by reader 2s' in line:
                tops = re.findall(r'\[(0x[0-9a-f]{6})[0-9a-f]* q\d \w+ uses \d+: (\d+)x ([\d.]+) ms', line)
                cur['lines'].append('waits: ' + ' '.join('%s %sx %sms' % t for t in tops[:5]))
            elif 'flush causes 2s' in line:
                cur['lines'].append(line.strip()[7:330])
for b in blocks[-last:]:
    print(b['fb'])
    for line in b['lines']:
        print('    ' + line)
