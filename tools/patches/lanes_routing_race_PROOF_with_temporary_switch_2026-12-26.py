# 12-26: two execution lanes, the loading deadlock: the resolve thread stored "handed out" (m_routed) AFTER the push. A
# lane that executed the operation and looked for the prefix before that store saw the old value, published a prefix one
# operation short and went to sleep - nobody published again, and a command processor waiting for that operation waited
# for ever. Fix: m_routed is stored BEFORE the push (still after "handed to the lane"); the resolve thread also publishes
# the prefix when it runs out of operations.
# TEMPORARY [diag] KYTY_DIAG_ROUTE_RACE: 1 = the OLD order with a 100 us pause in the window (to prove the mechanism),
# 2 = the new order with the same pause between the stores and the push.
import sys
root = 'C:/Dev/KytyPS5/src/'
rel = 'graphics/guest_gpu/graphicsRun.cpp'
data = open(root + rel, 'rb').read()
t = data.decode('utf-8'); crlf = '\r\n' in t; t = t.replace('\r\n', '\n')

def sub(old, new, count=1):
    global t
    if t.count(old) != count:
        print('MISMATCH', t.count(old), repr(old[:90])); sys.exit(1)
    t = t.replace(old, new)

sub('\t\tif (m_exec2) {\n'
    '\t\t\t// (In this order: PublishPrefix reads them against each other.)\n'
    '\t\t\tconst auto     sequence = operation->sequence;\n'
    '\t\t\tconst uint32_t lane     = operation->processor != m_gfx_cp.get() ? 1u : 0u;\n'
    '\t\t\tm_lane_pushed[lane].store(sequence, std::memory_order_seq_cst);\n'
    '\t\t\t(lane != 0u ? m_resolved1 : m_resolved).Push(std::move(*operation));\n'
    '\t\t\tm_routed.store(sequence, std::memory_order_seq_cst);\n'
    '\t\t} else {\n',
    '\t\tif (m_exec2) {\n'
    '\t\t\t// "Handed to the lane", then "handed out", THEN the push (PublishPrefix reads them against each other). With\n'
    '\t\t\t// "handed out" stored after the push, a lane that executed the operation at once computed its frontier from\n'
    '\t\t\t// the old value, published a prefix one operation short and went to sleep: nobody published again, and a\n'
    '\t\t\t// command processor that waited for this operation waited for ever (the loading deadlock, 2026-12-26).\n'
    '\t\t\tconst auto     sequence = operation->sequence;\n'
    '\t\t\tconst uint32_t lane     = operation->processor != m_gfx_cp.get() ? 1u : 0u;\n'
    '\t\t\t// TEMPORARY [diag] KYTY_DIAG_ROUTE_RACE: 1 = the old order with a pause in its window, 2 = the new order\n'
    '\t\t\t// with the same pause before the push.\n'
    '\t\t\tstatic const int diag_race = [] {\n'
    '\t\t\t\tconst char* value = std::getenv("KYTY_DIAG_ROUTE_RACE");\n'
    '\t\t\t\treturn value != nullptr ? std::atoi(value) : 0;\n'
    '\t\t\t}();\n'
    '\t\t\tconst auto diag_pause = [] {\n'
    '\t\t\t\tconst auto until = TraceNs() + 100\'000u;\n'
    '\t\t\t\twhile (TraceNs() < until) _mm_pause();\n'
    '\t\t\t};\n'
    '\t\t\tm_lane_pushed[lane].store(sequence, std::memory_order_seq_cst);\n'
    '\t\t\tif (diag_race == 1) {\n'
    '\t\t\t\t(lane != 0u ? m_resolved1 : m_resolved).Push(std::move(*operation));\n'
    '\t\t\t\tdiag_pause();\n'
    '\t\t\t\tm_routed.store(sequence, std::memory_order_seq_cst);\n'
    '\t\t\t} else {\n'
    '\t\t\t\tm_routed.store(sequence, std::memory_order_seq_cst);\n'
    '\t\t\t\tif (diag_race == 2) diag_pause();\n'
    '\t\t\t\t(lane != 0u ? m_resolved1 : m_resolved).Push(std::move(*operation));\n'
    '\t\t\t}\n'
    '\t\t} else {\n')
sub('\t\tauto operation = m_operations.TryPop();\n'
    '\t\tif (!operation) {\n'
    '\t\t\toperation = m_operations.Pop();\n',
    '\t\tauto operation = m_operations.TryPop();\n'
    '\t\tif (!operation) {\n'
    '\t\t\tif (m_exec2) {\n'
    '\t\t\t\t// Out of operations: whatever the lanes saw of the routing while they went idle, the prefix is published\n'
    '\t\t\t\t// once more from the final state before this thread sleeps.\n'
    '\t\t\t\tPublishPrefix();\n'
    '\t\t\t\tm_executed.Notify();\n'
    '\t\t\t}\n'
    '\t\t\toperation = m_operations.Pop();\n')
sub('\t\t\t// operations among those handed out have executed. (Read in this order - the resolve thread stores\n'
    '\t\t\t// "handed to the lane" before the push and "handed out" after it.)\n',
    '\t\t\t// operations among those handed out have executed. (Read in this order - the resolve thread stores\n'
    '\t\t\t// "handed to the lane", then "handed out", then pushes.)\n')
if crlf: t = t.replace('\n', '\r\n')
open(root + rel, 'wb').write(t.encode('utf-8'))
print('ok')
