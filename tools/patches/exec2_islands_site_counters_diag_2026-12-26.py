# 12-26: [diag] on top of p48: per thread slot, the time and calls at the two materialization sites (Program::FindModule
# in the lookup's hit path), how many began as an island, and why IslandBegin refused.
import sys
root = 'C:/Dev/KytyPS5/src/'

def load(rel):
    data = open(root + rel, 'rb').read()
    return data.decode('utf-8').replace('\r\n', '\n'), b'\r\n' in data

def sub(text, rel, old, new, count=1):
    if text.count(old) != count:
        print('MISMATCH', rel, text.count(old), repr(old[:90])); sys.exit(1)
    return text.replace(old, new)

out = {}

rel = 'graphics/host_gpu/renderer/masterSemaphore.h'
t, crlf = load(rel)
t = sub(t, rel, 'uint64_t DiagTakeIslandRedos();\n',
        'uint64_t DiagTakeIslandRedos();\n'
        '// [diag] One visit of a materialization site by the thread slot (0/1 = lanes, 2 = resolve thread).\n'
        'void DiagIslandSite(uint32_t slot, uint64_t ns, bool began);\n'
        'void DiagTakeIslandSites(uint64_t calls[3], uint64_t ns[3], uint64_t began[3]);\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/masterSemaphore.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'uint64_t DiagTakeIslandRedos() {\n',
        'namespace {\n'
        'std::atomic<uint64_t> g_diag_site_calls[3] {}, g_diag_site_ns[3] {}, g_diag_site_began[3] {};\n'
        '} // namespace\n'
        'void DiagIslandSite(uint32_t slot, uint64_t ns, bool began) {\n'
        '\tg_diag_site_calls[slot].fetch_add(1, std::memory_order_relaxed);\n'
        '\tg_diag_site_ns[slot].fetch_add(ns, std::memory_order_relaxed);\n'
        '\tif (began) g_diag_site_began[slot].fetch_add(1, std::memory_order_relaxed);\n'
        '}\n'
        'void DiagTakeIslandSites(uint64_t calls[3], uint64_t ns[3], uint64_t began[3]) {\n'
        '\tfor (uint32_t i = 0; i < 3u; ++i) {\n'
        '\t\tcalls[i] = g_diag_site_calls[i].exchange(0, std::memory_order_relaxed);\n'
        '\t\tns[i]    = g_diag_site_ns[i].exchange(0, std::memory_order_relaxed);\n'
        '\t\tbegan[i] = g_diag_site_began[i].exchange(0, std::memory_order_relaxed);\n'
        '\t}\n'
        '}\n'
        'uint64_t DiagTakeIslandRedos() {\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/pipeline/pipelineCache.cpp'
t, crlf = load(rel)
SLOT = 'g_gpu_resolve_thread ? 2u : g_gpu_recorder'
NS = 'static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - diag_site_start).count())'
t = sub(t, rel,
        '\t\t\t\tconst auto touches = ImageHeapTouchesByOthers();\n'
        '\t\t\t\tbool       island  = false;\n'
        '\t\t\t\t{\n'
        '\t\t\t\t\tconst RendererIsland scope;\n'
        '\t\t\t\t\tisland = scope.Began();\n'
        '\t\t\t\t\tmodule = cached.FindModule<true>(runtime, push_data, prewalk);\n'
        '\t\t\t\t}\n',
        '\t\t\t\tconst auto touches = ImageHeapTouchesByOthers();\n'
        '\t\t\t\tbool       island  = false;\n'
        '\t\t\t\tconst auto diag_site_start = std::chrono::steady_clock::now();\n'
        '\t\t\t\t{\n'
        '\t\t\t\t\tconst RendererIsland scope;\n'
        '\t\t\t\t\tisland = scope.Began();\n'
        '\t\t\t\t\tmodule = cached.FindModule<true>(runtime, push_data, prewalk);\n'
        '\t\t\t\t}\n'
        '\t\t\t\tDiagIslandSite(' + SLOT + ', ' + NS + ', island);\n')
t = sub(t, rel,
        '\t\t\t\t\tconst auto touches = ImageHeapTouchesByOthers();\n'
        '\t\t\t\t\tbool       island  = false;\n'
        '\t\t\t\t\tif (may_yield) {\n',
        '\t\t\t\t\tconst auto touches = ImageHeapTouchesByOthers();\n'
        '\t\t\t\t\tbool       island  = false;\n'
        '\t\t\t\t\tconst auto diag_site_start = std::chrono::steady_clock::now();\n'
        '\t\t\t\t\tif (may_yield) {\n')
t = sub(t, rel,
        '\t\t\t\t\t\tisland = scope.Began();\n'
        '\t\t\t\t\t\tmodule = cached.FindModule<false>(runtime, push_data, prewalk, premat);\n'
        '\t\t\t\t\t}\n',
        '\t\t\t\t\t\tisland = scope.Began();\n'
        '\t\t\t\t\t\tmodule = cached.FindModule<false>(runtime, push_data, prewalk, premat);\n'
        '\t\t\t\t\t}\n'
        '\t\t\t\t\tDiagIslandSite(' + SLOT + ', ' + NS + ', island);\n')
out[rel] = (t, crlf)

rel = 'graphics/guest_gpu/graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        'std::atomic<uint64_t> g_diag_islands {0}, g_diag_island_ns {0}, g_diag_island_back_ns {0};\n',
        'std::atomic<uint64_t> g_diag_islands {0}, g_diag_island_ns {0}, g_diag_island_back_ns {0};\n'
        'std::atomic<uint64_t> g_diag_island_no_waiter {0}, g_diag_island_in_command {0};\n')
t = sub(t, rel,
        '\tif (gpu == nullptr || !gpu->m_exec_streams || !t_pipeline_execution || gpu->m_urgent_running || !Exec2IslandOn()) return false;\n'
        '\t// Only while the other lane waits for the renderer: otherwise nothing would run in the island\'s place.\n'
        '\tif (!gpu->m_turn.HasWaiter()) return false;\n',
        '\tif (gpu == nullptr || !gpu->m_exec_streams || !t_pipeline_execution || !Exec2IslandOn()) return false;\n'
        '\tif (gpu->m_urgent_running) {\n'
        '\t\tg_diag_island_in_command.fetch_add(1, std::memory_order_relaxed);\n'
        '\t\treturn false;\n'
        '\t}\n'
        '\t// Only while the other lane waits for the renderer: otherwise nothing would run in the island\'s place.\n'
        '\tif (!gpu->m_turn.HasWaiter()) {\n'
        '\t\tg_diag_island_no_waiter.fetch_add(1, std::memory_order_relaxed);\n'
        '\t\treturn false;\n'
        '\t}\n')
t = sub(t, rel,
        '\t\t\t             static_cast<double>(g_diag_island_back_ns.exchange(0)) / 1e6 / seconds,\n'
        '\t\t\t             static_cast<unsigned long long>(DiagTakeIslandRedos()));\n',
        '\t\t\t             static_cast<double>(g_diag_island_back_ns.exchange(0)) / 1e6 / seconds,\n'
        '\t\t\t             static_cast<unsigned long long>(DiagTakeIslandRedos()));\n'
        '\t\t\tuint64_t site_calls[3], site_ns[3], site_began[3];\n'
        '\t\t\tDiagTakeIslandSites(site_calls, site_ns, site_began);\n'
        '\t\t\tstd::fprintf(stderr,\n'
        '\t\t\t             "[diag] exec2 sites 2s: materialization of cached programs: lane 0 %llu calls %.0f ms/s (%llu islands), "\n'
        '\t\t\t             "lane 1 %llu calls %.0f ms/s (%llu islands), resolve thread %llu calls %.0f ms/s; islands refused: %llu "\n'
        '\t\t\t             "nobody waited, %llu inside a command of another thread\\n",\n'
        '\t\t\t             static_cast<unsigned long long>(site_calls[0]), static_cast<double>(site_ns[0]) / 1e6 / seconds,\n'
        '\t\t\t             static_cast<unsigned long long>(site_began[0]), static_cast<unsigned long long>(site_calls[1]),\n'
        '\t\t\t             static_cast<double>(site_ns[1]) / 1e6 / seconds, static_cast<unsigned long long>(site_began[1]),\n'
        '\t\t\t             static_cast<unsigned long long>(site_calls[2]), static_cast<double>(site_ns[2]) / 1e6 / seconds,\n'
        '\t\t\t             static_cast<unsigned long long>(g_diag_island_no_waiter.exchange(0)),\n'
        '\t\t\t             static_cast<unsigned long long>(g_diag_island_in_command.exchange(0)));\n')
out[rel] = (t, crlf)

for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
