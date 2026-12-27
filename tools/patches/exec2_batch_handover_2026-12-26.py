# 12-26: two execution lanes: the walker's WINDOW BATCH hands the renderer over for its one GPU wait (run-time file
# C:/Dev/kyty_exec2_batchpause, with C:/Dev/kyty_threadsplit_pause). Until the bytes are published the other lane keeps off
# every window of the batch; published and not yet settled windows are settled by whoever meets them first.
import sys
root = 'C:/Dev/KytyPS5/src/'

def load(rel):
    data = open(root + rel, 'rb').read()
    return data.decode('utf-8').replace('\r\n', '\n'), b'\r\n' in data

def sub(text, rel, old, new, count=1):
    if text.count(old) != count:
        print('MISMATCH', rel, text.count(old), repr(old[:90])); sys.exit(1)
    return text.replace(old, new)

rel = 'graphics/host_gpu/renderer/cache/bufferCache.cpp'
t, crlf = load(rel)

# ---- the window sets
t = sub(t, rel,
        'std::array<DownloadWindow, 2> g_download_settle;\n',
        'std::array<DownloadWindow, 2> g_download_settle;\n'
        '// The same for a walker window batch that handed the renderer over for its wait (two execution lanes; run-time file\n'
        '// C:/Dev/kyty_exec2_batchpause): every window of the batch. Written by the batch\'s lane - the entries, then the count -\n'
        '// before it gives up the renderer; read by the other lane while it holds the renderer.\n'
        'struct DownloadWindowSet {\n'
        '\tstatic constexpr uint32_t Max = 130; // the walk\'s own window + the batch\'s (MaxWindows)\n'
        '\tstd::atomic<uint32_t>                  count {0};\n'
        '\tstd::array<std::atomic<uint64_t>, Max> begin {}, end {};\n'
        '\t[[nodiscard]] bool Covers(uint64_t vaddr, uint64_t size) const {\n'
        '\t\tconst auto n = count.load(std::memory_order_acquire);\n'
        '\t\tfor (uint32_t i = 0; i < n; ++i) {\n'
        '\t\t\tif (begin[i].load(std::memory_order_relaxed) < vaddr + size && vaddr < end[i].load(std::memory_order_relaxed)) return true;\n'
        '\t\t}\n'
        '\t\treturn false;\n'
        '\t}\n'
        '};\n'
        'std::array<DownloadWindowSet, 2> g_batch_windows; // waiting: the other lane keeps off\n'
        'std::array<DownloadWindowSet, 2> g_batch_settle;  // published, not settled (an entry\'s end is 0 once somebody settled it)\n'
        'std::atomic<uint64_t>            g_diag_batch_handed {0}, g_diag_batch_handed_ns {0}, g_diag_batch_settled_by_other {0};\n')

t = sub(t, rel,
        'bool DownloadPauseOn() {\n'
        '\tstatic int64_t checked = 0; // read and written with the renderer\n'
        '\tstatic bool    on      = false;\n'
        '\tif (const auto now = Common::CoarseNowNs(); now - checked > 2\'000\'000\'000ll) {\n'
        '\t\tchecked = now;\n'
        '\t\ton      = std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_dl");\n'
        '\t}\n'
        '\treturn on;\n'
        '}\n',
        'bool DownloadPauseOn() {\n'
        '\tstatic int64_t checked = 0; // read and written with the renderer\n'
        '\tstatic bool    on      = false;\n'
        '\tif (const auto now = Common::CoarseNowNs(); now - checked > 2\'000\'000\'000ll) {\n'
        '\t\tchecked = now;\n'
        '\t\ton      = std::filesystem::exists("C:/Dev/kyty_threadsplit_pause_dl");\n'
        '\t}\n'
        '\treturn on;\n'
        '}\n'
        '// Two execution lanes: the walker window batch stays on and hands the renderer over for its wait.\n'
        'bool BatchPauseOn() {\n'
        '\tstatic int64_t checked = 0; // read and written with the renderer\n'
        '\tstatic bool    on      = false;\n'
        '\tif (const auto now = Common::CoarseNowNs(); now - checked > 2\'000\'000\'000ll) {\n'
        '\t\tchecked = now;\n'
        '\t\ton      = GpuExecStreams() && std::filesystem::exists("C:/Dev/kyty_exec2_batchpause");\n'
        '\t}\n'
        '\treturn on;\n'
        '}\n')

# ---- keep-off
t = sub(t, rel,
        'bool OtherDownloadCovers(uint64_t vaddr, uint64_t size) {\n'
        '\tconst auto& window = g_download_windows[1u - g_gpu_thread_role];\n'
        '\tconst auto  end    = window.end.load(std::memory_order_acquire);\n'
        '\treturn end != 0u && window.begin.load(std::memory_order_acquire) < vaddr + size && vaddr < end;\n'
        '}\n',
        'bool OtherDownloadCovers(uint64_t vaddr, uint64_t size) {\n'
        '\tif (g_batch_windows[1u - g_gpu_thread_role].Covers(vaddr, size)) return true;\n'
        '\tconst auto& window = g_download_windows[1u - g_gpu_thread_role];\n'
        '\tconst auto  end    = window.end.load(std::memory_order_acquire);\n'
        '\treturn end != 0u && window.begin.load(std::memory_order_acquire) < vaddr + size && vaddr < end;\n'
        '}\n')
t = sub(t, rel,
        '\tif (g_download_windows[1u - g_gpu_thread_role].end.load(std::memory_order_relaxed) == 0u) return;\n',
        '\tif (g_download_windows[1u - g_gpu_thread_role].end.load(std::memory_order_relaxed) == 0u &&\n'
        '\t    g_batch_windows[1u - g_gpu_thread_role].count.load(std::memory_order_relaxed) == 0u)\n'
        '\t\treturn;\n')

# ---- settle by whoever meets it
t = sub(t, rel,
        '\tconst auto& pending = g_download_settle[1u - g_gpu_thread_role];\n'
        '\tconst auto  end     = pending.end.load(std::memory_order_acquire);\n'
        '\tif (end == 0u) return;\n',
        '\tif (auto& set = g_batch_settle[1u - g_gpu_thread_role]; set.count.load(std::memory_order_acquire) != 0u) {\n'
        '\t\tconst auto n = set.count.load(std::memory_order_acquire);\n'
        '\t\tfor (uint32_t i = 0; i < n; ++i) {\n'
        '\t\t\tconst auto window_begin = set.begin[i].load(std::memory_order_relaxed);\n'
        '\t\t\tconst auto window_end   = set.end[i].load(std::memory_order_relaxed);\n'
        '\t\t\tif (window_end == 0u || window_begin >= vaddr + size || vaddr >= window_end) continue;\n'
        '\t\t\tif (set.end[i].exchange(0u, std::memory_order_acq_rel) == 0u) continue;\n'
        '\t\t\tSettleDownloaded(window_begin, window_end);\n'
        '\t\t\tg_diag_batch_settled_by_other.fetch_add(1, std::memory_order_relaxed);\n'
        '\t\t}\n'
        '\t}\n'
        '\tconst auto& pending = g_download_settle[1u - g_gpu_thread_role];\n'
        '\tconst auto  end     = pending.end.load(std::memory_order_acquire);\n'
        '\tif (end == 0u) return;\n')

# ---- the fast fault path stays off those windows too
t = sub(t, rel,
        '\t// Nor the window of a download whose thread handed the renderer over (either thread\'s).\n',
        '\t// Nor a window of a walker batch whose lane handed the renderer over (either lane\'s).\n'
        '\tfor (const auto& set: g_batch_windows) {\n'
        '\t\tif (set.Covers(start, end - start)) return false;\n'
        '\t}\n'
        '\t// Nor the window of a download whose thread handed the renderer over (either thread\'s).\n')

# ---- the batch stays on with the new switch
t = sub(t, rel,
        '\tif (batch.active || !WalkerBatchOn() || DownloadPauseOn()) return false;\n',
        '\tif (batch.active || !WalkerBatchOn() || (DownloadPauseOn() && !BatchPauseOn())) return false;\n')

# ---- the hand-over at the batch's wait
t = sub(t, rel,
        '\t\tconst auto tick       = m_scheduler.CurrentTick();\n'
        '\t\tconst auto wait_start = std::chrono::steady_clock::now();\n'
        '\t\tDiagSetWaitKind(g_diag_download_site);\n'
        '\t\tm_scheduler.Wait(tick);\n'
        '\t\tm_scheduler.WaitPriorityOperations(tick);\n'
        '\t\tDiagSetWaitKind(nullptr);\n'
        '\t\tfor (const auto& publish: batch.publishes) publish();\n',
        '\t\tconst auto tick       = m_scheduler.CurrentTick();\n'
        '\t\tconst auto wait_start = std::chrono::steady_clock::now();\n'
        '\t\tDiagSetWaitKind(g_diag_download_site);\n'
        '\t\tbool handed = false;\n'
        '\t\tif (BatchPauseOn() && !t_no_handover && batch.windows.size() + 1u <= DownloadWindowSet::Max &&\n'
        '\t\t    m_scheduler.SubmitForHandOver(tick)) {\n'
        '\t\t\t// Two execution lanes: every copy is submitted and this lane\'s command buffer holds nothing, so the other\n'
        '\t\t\t// lane may have the renderer while the GPU copies. It keeps off the batch\'s windows (they are clean in the\n'
        '\t\t\t// books, their bytes are not in guest memory yet) until the publish, which needs no renderer.\n'
        '\t\t\tconst auto role = g_gpu_thread_role;\n'
        '\t\t\tauto&      set  = g_batch_windows[role];\n'
        '\t\t\tuint32_t   n    = 0;\n'
        '\t\t\tset.begin[n].store(start, std::memory_order_relaxed);\n'
        '\t\t\tset.end[n++].store(end, std::memory_order_relaxed);\n'
        '\t\t\tfor (const auto& [begin, stop]: batch.windows) {\n'
        '\t\t\t\tset.begin[n].store(begin, std::memory_order_relaxed);\n'
        '\t\t\t\tset.end[n++].store(stop, std::memory_order_relaxed);\n'
        '\t\t\t}\n'
        '\t\t\tset.count.store(n, std::memory_order_release);\n'
        '\t\t\t// (In the middle of a draw or dispatch the context mutex is held.)\n'
        '\t\t\tconst auto context_depth = ReleaseContextLocks(m_scheduler.Context());\n'
        '\t\t\tif (RendererPauseRelease()) {\n'
        '\t\t\t\tm_scheduler.GetMasterSemaphore().Wait(tick);\n'
        '\t\t\t\tm_scheduler.WaitPriorityOperationsRaw(tick);\n'
        '\t\t\t\tfor (const auto& publish: batch.publishes) publish();\n'
        '\t\t\t\t// Published, the tracker not settled: whoever meets a window first settles it. (This list first, then\n'
        '\t\t\t\t// the end of the keep-off: a lane that leaves the keep-off finds the window here.)\n'
        '\t\t\t\tauto& settle = g_batch_settle[role];\n'
        '\t\t\t\tfor (uint32_t i = 0; i < n; ++i) {\n'
        '\t\t\t\t\tsettle.begin[i].store(set.begin[i].load(std::memory_order_relaxed), std::memory_order_relaxed);\n'
        '\t\t\t\t\tsettle.end[i].store(set.end[i].load(std::memory_order_relaxed), std::memory_order_relaxed);\n'
        '\t\t\t\t}\n'
        '\t\t\t\tsettle.count.store(n, std::memory_order_release);\n'
        '\t\t\t\tset.count.store(0u, std::memory_order_release);\n'
        '\t\t\t\tRendererPauseAcquire();\n'
        '\t\t\t\tRestoreContextLocks(m_scheduler.Context(), context_depth);\n'
        '\t\t\t\thanded = true;\n'
        '\t\t\t\tg_diag_batch_handed.fetch_add(1, std::memory_order_relaxed);\n'
        '\t\t\t\tg_diag_batch_handed_ns.fetch_add(\n'
        '\t\t\t\t    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - wait_start).count()),\n'
        '\t\t\t\t    std::memory_order_relaxed);\n'
        '\t\t\t} else {\n'
        '\t\t\t\tset.count.store(0u, std::memory_order_release);\n'
        '\t\t\t\tRestoreContextLocks(m_scheduler.Context(), context_depth);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\tif (!handed) {\n'
        '\t\t\tm_scheduler.Wait(tick);\n'
        '\t\t\tm_scheduler.WaitPriorityOperations(tick);\n'
        '\t\t\tfor (const auto& publish: batch.publishes) publish();\n'
        '\t\t}\n'
        '\t\tDiagSetWaitKind(nullptr);\n')
t = sub(t, rel,
        '\t\tfor (const auto& [begin, stop]: batch.windows) SettleDownloaded(begin, stop);\n'
        '\t}\n'
        '\tbatch.publishes.clear();\n',
        '\t\t// (With the renderer again. The other lane may have recorded GPU writes into a window meanwhile, or settled\n'
        '\t\t// it: SettleDownloaded settles what is left. The walk\'s own window: ReadMemory, told by t_download_handed.)\n'
        '\t\tfor (const auto& [begin, stop]: batch.windows) SettleDownloaded(begin, stop);\n'
        '\t\tif (handed) {\n'
        '\t\t\tg_batch_settle[g_gpu_thread_role].count.store(0u, std::memory_order_release);\n'
        '\t\t\tt_download_handed = true;\n'
        '\t\t}\n'
        '\t}\n'
        '\tbatch.publishes.clear();\n')

# ---- the report
t = sub(t, rel,
        '\t\t\tif (DownloadPauseOn())\n'
        '\t\t\t\tstd::fprintf(stderr, "[diag] download hand-over 2s: %llu downloads waited with the renderer handed over (%.0f ms); the "\n',
        '\t\t\tif (BatchPauseOn())\n'
        '\t\t\t\tstd::fprintf(stderr, "[diag] batch hand-over 2s: %llu walker batches waited with the renderer handed over (%.0f ms); "\n'
        '\t\t\t\t             "the other lane kept off a window %llu times (%.1f ms) and settled %llu published windows itself\\n",\n'
        '\t\t\t\t             (unsigned long long)g_diag_batch_handed.exchange(0),\n'
        '\t\t\t\t             static_cast<double>(g_diag_batch_handed_ns.exchange(0)) / 1e6,\n'
        '\t\t\t\t             (unsigned long long)g_diag_dl_window_waits.exchange(0),\n'
        '\t\t\t\t             static_cast<double>(g_diag_dl_window_wait_ns.exchange(0)) / 1e6,\n'
        '\t\t\t\t             (unsigned long long)g_diag_batch_settled_by_other.exchange(0));\n'
        '\t\t\tif (DownloadPauseOn())\n'
        '\t\t\t\tstd::fprintf(stderr, "[diag] download hand-over 2s: %llu downloads waited with the renderer handed over (%.0f ms); the "\n')

if crlf: t = t.replace('\n', '\r\n')
open(root + rel, 'wb').write(t.encode('utf-8'))
print('ok')
