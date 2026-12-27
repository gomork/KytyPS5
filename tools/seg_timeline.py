# 12-25: the fps timeline of an A/B log with the marks of ab_abba.ps1 beside it (which 2 s line falls in which segment).
# usage: python seg_timeline.py <log> <marks>
import re, sys
data = open(sys.argv[1], 'rb').read()
tok = open(sys.argv[2]).read().split()
marks = [(int(tok[i + 1]), tok[i]) for i in range(0, len(tok) - 1, 2)]
fb = re.compile(rb'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)')
rows = [(m.start(), 'fps %5s gpu %4s work %4s wait %3s idle %4s' % tuple(g.decode() for g in m.groups())) for m in fb.finditer(data)]
ev = sorted([(p, 1, '--- ' + k) for p, k in marks] + [(p, 0, t) for p, t in rows])
out = []
for p, kind, text in ev:
    if kind: out.append('\n' + text + ': ')
    else: out.append(text.split()[1] + ' ')
print(''.join(out))
