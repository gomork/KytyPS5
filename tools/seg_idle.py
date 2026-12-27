# 12-25: per A/B segment (marks of ab_abba.ps1): the "[diag] exec idle 2s" numbers averaged, beside fps and the
# execution thread's busy time. usage: python seg_idle.py <log> <marks>
import collections
import re
import statistics
import sys

log, marks = sys.argv[1], sys.argv[2]
data = open(log, 'rb').read()
tok = open(marks).read().split()
segs = []
cur = None
for i in range(0, len(tok) - 1, 2):
    k, p = tok[i], int(tok[i + 1])
    if k == 'end':
        if cur:
            segs.append((cur[0], cur[1], p))
            cur = None
    else:
        cur = (k, p)
fb = re.compile(r'frame breakdown 2s: ([\d.]+) fps; GPU busy (\d+) ms/s.*?working (\d+) ms/s of which waiting on the GPU (\d+) ms/s, idle (\d+)')
idle = re.compile(r'exec idle 2s: (\d+) gaps (\d+) ms/s \(commands from other threads ran inside for (\d+)\): until a label or '
                  r'interrupt reached the guest (\d+), guest until its submission (\d+), command processor takes it (\d+), '
                  r'parses to the first operation (\d+), resolve thread \+ wake (\d+).*?under 5 ms (\d+) \((\d+)\), longer (\d+) \((\d+)\)')
names = ('fps', 'gpu busy', 'work', 'gpuwait', 'idle', 'gaps', 'gap ms/s', 'urgent', 'signal', 'guest', 'cp', 'parse', 'wake',
         '1-5ms n', '1-5ms', '>5ms n', '>5ms')
tot = collections.defaultdict(list)
for st, b, e in segs:
    text = data[b:e].decode('utf-8', 'ignore')
    f = [tuple(map(float, m.groups())) for m in fb.finditer(text)]
    g = [tuple(map(float, m.groups())) for m in idle.finditer(text)]
    if not f or not g:
        continue
    row = [statistics.mean(c) for c in zip(*f)] + [statistics.mean(c) for c in zip(*g)]
    tot[st].append(row)
    fps = row[0]
    print('%-8s fps %5.2f (frame %5.1f ms) busy %4.0f ms/s = %5.1f ms/frame (GPU wait %3.0f ms/s) | idle gaps %4.0f ms/s = %5.1f '
          'ms/frame: signal %5.1f guest %5.1f other %4.1f ms/frame | gaps over 5 ms: %4.1f per frame, 1-5 ms: %4.1f per frame' % (
              st, fps, 1000 / fps, row[2], row[2] / fps, row[3], row[6], row[6] / fps, row[8] / fps, row[9] / fps,
              (row[10] + row[11] + row[12]) / fps, row[15] / 2 / fps, row[13] / 2 / fps))
for st, rows in tot.items():
    m = [statistics.mean(c) for c in zip(*rows)]
    fps = m[0]
    print('MEAN %-8s fps %5.2f (frame %5.1f ms): busy %5.1f ms/frame, idle %5.1f ms/frame (signal %5.1f, guest %5.1f)' % (
        st, fps, 1000 / fps, m[2] / fps, m[6] / fps, m[8] / fps, m[9] / fps))
