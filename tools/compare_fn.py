# Compare pass functions of two boots: pair by normalized body (own address words zeroed), then compare
# the SPIR-V each boot produced for that (program, pass address) and whether it compiled slowly.
import os, re, struct, sys, collections

def load_dumps(folder):
    out = {}
    for f in os.listdir(folder):
        m = re.match(r'fn_([0-9a-f]+)_(\d+)_([0-9a-f]+)_([0-9a-f]+)\.bin', f)
        if not m:
            continue
        prog, words, code, addr = m.group(1), int(m.group(2)), m.group(3), int(m.group(4), 16)
        data = open(os.path.join(folder, f), 'rb').read()
        w = list(struct.unpack('<%dI' % (len(data) // 4), data))
        lo, hi = addr & 0xffffffff, addr >> 32
        norm = tuple(0 if x in (lo, hi) else x for x in w)
        out[(prog, addr)] = (norm, code)
    return out

def load_log(path):
    # pass address -> {program: (spirv, slow)}
    res = collections.defaultdict(dict)
    for l in open(path, 'rb').read().decode('utf-8', 'replace').splitlines():
        m = re.search(r'cs #\d+ shader=0x([0-9a-f]+) .* driver=(\d+) ms spirv=([0-9a-f]+) .*pass=0x([0-9a-f]+)', l)
        if m:
            res[int(m.group(4), 16)][m.group(1)] = (m.group(3), int(m.group(2)) >= 1000)
    return res

c_dumps, d_dumps = load_dumps(sys.argv[1]), load_dumps(sys.argv[2])
c_log, d_log = load_log(sys.argv[3]), load_log(sys.argv[4])
c_by_body = collections.defaultdict(list)
for (prog, addr), (norm, code) in c_dumps.items():
    c_by_body[(prog, norm)].append(addr)

pairs = same_spirv = diff_spirv = 0
d_slow = [(p, a) for (p, a) in d_dumps if d_log.get(a, {}).get(p, ('', False))[1]]
d_slow_seen_body = 0
examples = []
for (prog, addr), (norm, code) in d_dumps.items():
    match = c_by_body.get((prog, norm))
    if not match:
        continue
    pairs += 1
    sd = d_log.get(addr, {}).get(prog)
    sc = next((c_log.get(a, {}).get(prog) for a in match if c_log.get(a, {}).get(prog)), None)
    if sd and sc:
        if sd[0] == sc[0]:
            same_spirv += 1
        else:
            diff_spirv += 1
            if len(examples) < 5:
                examples.append((prog, hex(addr), [hex(a) for a in match], sc[0], sd[0], sd[1]))
    if sd and sd[1]:
        d_slow_seen_body += 1
print('D functions', len(d_dumps), 'C functions', len(c_dumps))
print('D functions whose body C had', pairs, '| same spirv', same_spirv, '| different spirv', diff_spirv)
print('D slow compiles', len(d_slow), 'of which body seen in C', d_slow_seen_body)
for e in examples:
    print('  diff:', e)
