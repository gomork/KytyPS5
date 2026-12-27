# 12-25: from a profile_<name>_game_<focus>.txt of sampler.exe: the block of the thread that has the focus function,
# its inclusive share and its callees. usage: python prof_focus.py <file> <focus substring> [lines]
import re, sys
t = open(sys.argv[1], encoding='utf-8-sig', errors='ignore').read()
focus = sys.argv[2]
lines = int(sys.argv[3]) if len(sys.argv) > 3 else 45
print(t.split('\n')[0][-60:])
for b in re.split(r'\nthread ', t)[1:]:
    inc = b[b.find('inclusive:'):]
    m = re.search(r'\n\s+([\d.]+)%\s+[^\n]*' + re.escape(focus), inc)
    if not m: continue
    print('thread', b.split('\n')[0], '| focus inclusive', m.group(1) + '%')
    i = b.find('callees of focus')
    for line in b[i:].split('\n')[:lines]:
        parts = [p.strip() for p in line.split(' -> ')]
        short = []
        for p in parts:
            p = re.sub(r'<.*', '<..>', p) if len(p) > 70 else p
            short.append(p.replace('Libs::Graphics::', '').replace('ShaderRecompiler::IR::', 'IR::'))
        print('  ' + ' -> '.join(short)[:230])
    break
