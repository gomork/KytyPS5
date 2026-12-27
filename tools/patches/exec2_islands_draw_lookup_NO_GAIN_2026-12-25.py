# 12-25: exec2 stage 3a (experiment E1): ISLANDS. While the other lane waits for the renderer, a lane releases it
# while it looks up a draw's programs (PipelineCache::GetGraphicsPrograms); what that calls and needs the renderer
# takes it for the call. Run-time file C:/Dev/kyty_exec2island_on (with two execution threads).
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
INC = '#include "graphics/host_gpu/renderer/masterSemaphore.h"\n'
SLOT = 'g_exec2_lane1 ? 2u : g_gpu_recorder'

def add_include(t):
    if INC in t: return t
    i = t.index('#include')
    return t[:i] + INC + t[i:]

# ---- masterSemaphore.h / .cpp
rel = 'graphics/host_gpu/renderer/masterSemaphore.h'
t, crlf = load(rel)
t = sub(t, rel, 'bool RendererPaused(); // the calling thread has handed the renderer over\n',
        'bool RendererPaused(); // the calling thread has handed the renderer over\n'
        '// Two execution lanes (GuestGpu, exec2): an ISLAND is a stretch inside an operation in which the lane works on\n'
        '// something of its own WITHOUT the renderer, so the other lane executes meanwhile. What an island calls that needs\n'
        '// the renderer takes it for the call (RendererNeeded at its entry); RendererIslandLeave ends the island for good\n'
        '// (the RendererIsland object then does nothing more). begin() returns false where no island is possible.\n'
        'void     SetRendererIsland(bool (*begin)(), void (*end)());\n'
        'bool     RendererInIsland();\n'
        'void     RendererIslandLeave();\n'
        'void     DiagIslandRedo(); // [diag] a lookup made again with the renderer\n'
        'uint64_t DiagTakeIslandRedos();\n'
        'class RendererIsland {\n'
        'public:\n'
        '\tRendererIsland();\n'
        '\t~RendererIsland();\n'
        '\tRendererIsland(const RendererIsland&)            = delete;\n'
        '\tRendererIsland& operator=(const RendererIsland&) = delete;\n'
        '\t[[nodiscard]] bool Began() const noexcept { return m_began; }\n'
        '\n'
        'private:\n'
        '\tbool m_began;\n'
        '};\n'
        'class RendererNeeded {\n'
        'public:\n'
        '\tRendererNeeded();\n'
        '\t~RendererNeeded();\n'
        '\tRendererNeeded(const RendererNeeded&)            = delete;\n'
        '\tRendererNeeded& operator=(const RendererNeeded&) = delete;\n'
        '\n'
        'private:\n'
        '\tbool m_inside;\n'
        '};\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/masterSemaphore.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'bool RendererPaused() {\n\treturn t_renderer_paused;\n}\n',
        'bool RendererPaused() {\n\treturn t_renderer_paused;\n}\n'
        '\n'
        'namespace {\n'
        'bool (*g_island_begin)()              = nullptr;\n'
        'void (*g_island_end)()                = nullptr;\n'
        'thread_local bool     t_renderer_island = false;\n'
        'std::atomic<uint64_t> g_diag_island_redos {0};\n'
        '} // namespace\n'
        'void SetRendererIsland(bool (*begin)(), void (*end)()) {\n'
        '\tg_island_begin = begin;\n'
        '\tg_island_end   = end;\n'
        '}\n'
        'void DiagIslandRedo() {\n'
        '\tg_diag_island_redos.fetch_add(1, std::memory_order_relaxed);\n'
        '}\n'
        'uint64_t DiagTakeIslandRedos() {\n'
        '\treturn g_diag_island_redos.exchange(0, std::memory_order_relaxed);\n'
        '}\n'
        'bool RendererInIsland() {\n'
        '\treturn t_renderer_island;\n'
        '}\n'
        'void RendererIslandLeave() {\n'
        '\tif (!t_renderer_island) return;\n'
        '\tg_island_end(); // (still an island until the renderer is back)\n'
        '\tt_renderer_island = false;\n'
        '}\n'
        'RendererIsland::RendererIsland(): m_began(g_island_begin != nullptr && !t_renderer_island && g_island_begin()) {\n'
        '\tif (m_began) t_renderer_island = true;\n'
        '}\n'
        'RendererIsland::~RendererIsland() {\n'
        '\tif (m_began) RendererIslandLeave();\n'
        '}\n'
        'RendererNeeded::RendererNeeded(): m_inside(t_renderer_island) {\n'
        '\tif (m_inside) RendererIslandLeave();\n'
        '}\n'
        'RendererNeeded::~RendererNeeded() {\n'
        '\tif (m_inside && g_island_begin()) t_renderer_island = true;\n'
        '}\n')
out[rel] = (t, crlf)

# ---- the lane's own slot of per-thread renderer state
rel = 'graphics/host_gpu/renderer/commandScheduler.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'thread_local uint32_t g_gpu_recorder = 0;\n',
        'thread_local uint32_t g_gpu_recorder = 0;\n'
        '// Two execution lanes (GuestGpu, exec2): true on lane 1. It records into the same command buffer as lane 0\n'
        '// (recorder 0) but has a third set of what belongs to "the operation a thread is working on" (bound registers,\n'
        '// pipeline-cache lookup state, image heap draw): an island of lane 0 runs beside lane 1\'s operations.\n'
        'thread_local bool g_exec2_lane1 = false;\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/render.h'
t, crlf = load(rel)
t = sub(t, rel, 'extern thread_local uint32_t g_gpu_thread_role;\n',
        'extern thread_local uint32_t g_gpu_thread_role;\n'
        '// Two execution lanes: true on lane 1 (commandScheduler.cpp), which has a binding of its own.\n'
        'extern thread_local bool g_exec2_lane1;\n')
t = sub(t, rel, 'm_bound[g_gpu_thread_role]', 'm_bound[g_exec2_lane1 ? 2u : g_gpu_thread_role]', 5)
t = sub(t, rel, '\tstd::array<Binding, 2> m_bound {};\n', '\tstd::array<Binding, 3> m_bound {};\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/pipeline/pipelineCache.h'
t, crlf = load(rel)
t = sub(t, rel, 'extern thread_local uint32_t g_gpu_recorder;\n',
        'extern thread_local uint32_t g_gpu_recorder;\n'
        '// Two execution lanes: true on lane 1, which has lookup state of its own (commandScheduler.cpp).\n'
        'extern thread_local bool g_exec2_lane1;\n')
t = sub(t, rel,
        '\tstd::array<PerRecorder, 2>       m_per_recorder {PerRecorder {}, PerRecorder {.split_generation = uint64_t {1} << 62u}};\n'
        '\t[[nodiscard]] PerRecorder&       Rec() noexcept { return m_per_recorder[g_gpu_recorder]; }\n'
        '\t[[nodiscard]] const PerRecorder& Rec() const noexcept { return m_per_recorder[g_gpu_recorder]; }\n',
        '\t// (The third set: lane 1 of two execution lanes.)\n'
        '\tstd::array<PerRecorder, 3>       m_per_recorder {PerRecorder {}, PerRecorder {.split_generation = uint64_t {1} << 62u},\n'
        '\t                                                PerRecorder {.split_generation = uint64_t {1} << 61u}};\n'
        '\t[[nodiscard]] PerRecorder&       Rec() noexcept { return m_per_recorder[' + SLOT + ']; }\n'
        '\t[[nodiscard]] const PerRecorder& Rec() const noexcept { return m_per_recorder[' + SLOT + ']; }\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/pipeline/imageHeap.h'
t, crlf = load(rel)
t = sub(t, rel, 'extern thread_local uint32_t g_gpu_recorder;\n',
        'extern thread_local uint32_t g_gpu_recorder;\n'
        '// Two execution lanes: true on lane 1, which has a draw number and an active list of its own.\n'
        'extern thread_local bool g_exec2_lane1;\n')
t = sub(t, rel, '\tvoid BeginDraw() { m_current[g_gpu_recorder] = ++m_draw; }\n',
        '\tvoid BeginDraw() { m_current[' + SLOT + '] = ++m_draw; }\n'
        '\t// Two execution lanes: how often the acquires of the OTHER threads resized or refreshed a table. A lane that\n'
        '\t// looked a draw\'s programs up without the renderer looks again when this changed meanwhile (the slots and\n'
        '\t// kinds it took may be another table state\'s).\n'
        '\t[[nodiscard]] uint64_t OtherTouches() const noexcept {\n'
        '\t\tconst auto mine = ' + SLOT + ';\n'
        '\t\tuint64_t   sum  = 0;\n'
        '\t\tfor (uint32_t i = 0; i < m_touched.size(); ++i) {\n'
        '\t\t\tif (i != mine) sum += m_touched[i];\n'
        '\t\t}\n'
        '\t\treturn sum;\n'
        '\t}\n')
t = sub(t, rel, '\tstd::array<std::vector<View*>, 2>    m_active_by; // Per recorder: acquired since its last commit.\n',
        '\tstd::array<std::vector<View*>, 3>    m_active_by; // Per recorder: acquired since its last commit.\n')
t = sub(t, rel, 'return m_active_by[g_gpu_recorder]; }', 'return m_active_by[' + SLOT + ']; }')
t = sub(t, rel, '\tstd::array<uint64_t, 2>              m_current {1, 1};   // Per recorder: the draw it is in.\n',
        '\tstd::array<uint64_t, 3>              m_current {1, 1, 1}; // Per recorder: the draw it is in.\n'
        '\tstd::array<uint64_t, 3>              m_touched {};        // Per recorder: tables resized or refreshed.\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/pipeline/imageHeap.cpp'
t, crlf = load(rel)
t = add_include(t)
t = sub(t, rel, 'm_current[g_gpu_recorder]', 'm_current[' + SLOT + ']', 3)
t = sub(t, rel, '\t\t++g_heap_diag.resizes;\n', '\t\t++g_heap_diag.resizes;\n\t\t++m_touched[' + SLOT + '];\n')
t = sub(t, rel, '\t\t++g_heap_diag.refreshes;\n', '\t\t++g_heap_diag.refreshes;\n\t\t++m_touched[' + SLOT + '];\n')
t = sub(t, rel, 'bool ImageHeap::SamplerGroup(const DescriptorValue& value, uint32_t& group) {\n',
        'bool ImageHeap::SamplerGroup(const DescriptorValue& value, uint32_t& group) {\n'
        '\tconst RendererNeeded renderer; // (called from materialization, which a lane may run as an island)\n')
t = sub(t, rel, 'bool ImageHeap::Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& result) {\n'
                '\tKYTY_PROFILER_FUNCTION();\n',
        'bool ImageHeap::Acquire(const IR::ImageHeapRequest& request, IR::ImageHeapView& result) {\n'
        '\tKYTY_PROFILER_FUNCTION();\n'
        '\tconst RendererNeeded renderer; // (called from materialization, which a lane may run as an island)\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/renderContext.cpp'
t, crlf = load(rel)
t = add_include(t)
t = sub(t, rel, 'bool RenderContext::HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept {\n',
        'bool RenderContext::HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept {\n'
        '\t// (A lane that faults inside an island handles the fault as the GPU thread does: with the renderer.)\n'
        '\tconst RendererNeeded renderer;\n')
out[rel] = (t, crlf)

rel = 'graphics/shader/recompiler/ir/passes/SrtWalker.cpp'
t, crlf = load(rel)
t = sub(t, rel, 'uint32_t SrtWalkerSlowLoad(uint64_t address, uint64_t rip) {\n',
        'uint32_t SrtWalkerSlowLoad(uint64_t address, uint64_t rip) {\n'
        '\tconst RendererNeeded renderer; // (a walk inside a lane\'s island: the slow path belongs to the buffer cache)\n')
out[rel] = (t, crlf)

rel = 'graphics/shader/recompiler/ir/passes/ResourceMaterialization.cpp'
t, crlf = load(rel)
t = add_include(t)
t = sub(t, rel,
        '\t\t\t\tconst auto&   image = program.info.images[resource_index];\n'
        '\t\t\t\tImageHeapView view;\n',
        '\t\t\t\tconst auto&   image = program.info.images[resource_index];\n'
        '\t\t\t\t// (A lane\'s island: the renderer from the acquire until the view is copied - the view is the heap\'s.)\n'
        '\t\t\t\tstd::optional<RendererNeeded> renderer;\n'
        '\t\t\t\tif (dword_count == 8u && runtime.image_heap != nullptr && HeapReadable(image) &&\n'
        '\t\t\t\t    image.mip_mode != ImageMipMode::Dynamic)\n'
        '\t\t\t\t\trenderer.emplace();\n'
        '\t\t\t\tImageHeapView view;\n')
t = sub(t, rel,
        '\t\t\t\tconst bool heap_eligible = image_heap && runtime.image_heap != nullptr && HeapReadable(image) &&\n'
        '\t\t\t\t                           image.mip_mode != ImageMipMode::Dynamic;\n',
        '\t\t\t\tconst bool heap_eligible = image_heap && runtime.image_heap != nullptr && HeapReadable(image) &&\n'
        '\t\t\t\t                           image.mip_mode != ImageMipMode::Dynamic;\n'
        '\t\t\t\t// (A lane\'s island: the renderer from the acquire until the view is copied - the view is the heap\'s.)\n'
        '\t\t\t\tstd::optional<RendererNeeded> renderer;\n'
        '\t\t\t\tif (heap_eligible) renderer.emplace();\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/renderDraw.cpp'
t, crlf = load(rel)
t = add_include(t)
t = sub(t, rel,
        '\tm_context.GetImageHeap().BeginDraw();\n'
        '\tm_context.GetPipelineCache().GetGraphicsPrograms(buffer, state);\n',
        '\tm_context.GetImageHeap().BeginDraw();\n'
        '\t{\n'
        '\t\t// Two execution lanes: while the other lane waits for the renderer, the draw\'s programs are looked up and\n'
        '\t\t// their resources materialized without it (an island): the programs of draws are this lane\'s alone, and\n'
        '\t\t// what the lookup needs of the renderer takes it for the call. Nothing of the draw was recorded or kept\n'
        '\t\t// in the executor so far. Should the other lane have changed an image heap table meanwhile, the lookup\n'
        '\t\t// is made again with the renderer.\n'
        '\t\tauto&                          heap    = m_context.GetImageHeap();\n'
        '\t\tconst auto                     touches = heap.OtherTouches();\n'
        '\t\tstd::optional<DrawRenderState> before;\n'
        '\t\t{\n'
        '\t\t\tconst RendererIsland island;\n'
        '\t\t\tif (island.Began()) before = state;\n'
        '\t\t\tm_context.GetPipelineCache().GetGraphicsPrograms(buffer, state);\n'
        '\t\t}\n'
        '\t\tif (before && heap.OtherTouches() != touches) {\n'
        '\t\t\tDiagIslandRedo();\n'
        '\t\t\tstate = *before;\n'
        '\t\t\theap.BeginDraw();\n'
        '\t\t\tm_context.GetPipelineCache().GetGraphicsPrograms(buffer, state);\n'
        '\t\t}\n'
        '\t}\n')
out[rel] = (t, crlf)

rel = 'graphics/host_gpu/renderer/pipeline/pipelineCache.cpp'
t, crlf = load(rel)
t = add_include(t)
t = sub(t, rel,
        '\tauto entry = m_program_cache.find(Rec().lookup_key);\n'
        '\tif (m_draw_scan) {\n',
        '\t// (An island of a lane: the other lane may add a program, which it does with the mutex held.)\n'
        '\tauto entry = m_program_cache.end();\n'
        '\tif (RendererInIsland()) {\n'
        '\t\tconst std::shared_lock lock(m_program_mutex);\n'
        '\t\tentry = m_program_cache.find(Rec().lookup_key);\n'
        '\t} else {\n'
        '\t\tentry = m_program_cache.find(Rec().lookup_key);\n'
        '\t}\n'
        '\tif (m_draw_scan) {\n')
t = sub(t, rel,
        '\t\tShaderModule* module = nullptr;\n'
        '\t\tif (cached.call_source) {\n',
        '\t\tShaderModule* module = nullptr;\n'
        '\t\tif (cached.call_source) RendererIslandLeave(); // (call tables: with the renderer, as dispatches)\n'
        '\t\tif (cached.call_source) {\n')
t = sub(t, rel,
        '\tif (Rec().split_prewalk) return nullptr; // nothing is translated while collecting pre-walks\n',
        '\tRendererIslandLeave(); // (an unknown program or module: translated and compiled with the renderer)\n'
        '\tif (Rec().split_prewalk) return nullptr; // nothing is translated while collecting pre-walks\n')
out[rel] = (t, crlf)

# ---- GuestGpu: the hooks
rel = 'graphics/guest_gpu/graphicsRun.h'
t, crlf = load(rel)
t = sub(t, rel, '\tvoid ExecutionLane(uint32_t lane);\n',
        '\tvoid ExecutionLane(uint32_t lane);\n'
        '\t// Islands (masterSemaphore.h; run-time file C:/Dev/kyty_exec2island_on): the calling lane gives up the renderer\n'
        '\t// and its holds on the context mutex inside an operation, and takes them again.\n'
        '\tstatic bool           IslandBegin();\n'
        '\tstatic void           IslandEnd();\n'
        '\tstd::atomic<uint32_t> m_island_back {0}; // lanes waiting for the renderer at the end of an island\n')
out[rel] = (t, crlf)

rel = 'graphics/guest_gpu/graphicsRun.cpp'
t, crlf = load(rel)
t = sub(t, rel,
        '// Two execution threads (m_exec2). A lane executes the operations of its guest queues in the order the command\n',
        '// Two execution lanes, islands (stage 3a): a lane works inside an operation without the renderer. Run-time file\n'
        '// C:/Dev/kyty_exec2island_on.\n'
        'namespace {\n'
        'std::atomic<uint64_t> g_diag_islands {0}, g_diag_island_ns {0}, g_diag_island_back_ns {0};\n'
        'thread_local uint32_t t_island_context_depth = 0;\n'
        'thread_local uint64_t t_island_begin_ns      = 0;\n'
        'bool Exec2IslandOn() {\n'
        '\tstatic std::atomic<int64_t> checked {0};\n'
        '\tstatic std::atomic<bool>    on {false};\n'
        '\tconst auto now = Common::CoarseNowNs();\n'
        '\tif (auto last = checked.load(std::memory_order_relaxed);\n'
        '\t    now - last > 2\'000\'000\'000ll && checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {\n'
        '\t\tstd::error_code ec;\n'
        '\t\ton.store(std::filesystem::exists("C:/Dev/kyty_exec2island_on", ec), std::memory_order_relaxed);\n'
        '\t}\n'
        '\treturn on.load(std::memory_order_relaxed);\n'
        '}\n'
        '} // namespace\n'
        '\n'
        'bool GuestGpu::IslandBegin() {\n'
        '\tauto* const gpu = g_gpu_state;\n'
        '\t// Only a lane inside one of its operations holds the renderer here; not inside a command of another thread\n'
        '\t// (those run with the renderer, and the operations a waiting command executes with them).\n'
        '\tif (gpu == nullptr || !gpu->m_exec2 || !t_pipeline_execution || gpu->m_urgent_running || !Exec2IslandOn()) return false;\n'
        '\t// Only while the other lane waits for the renderer: otherwise nothing would run in the island\'s place.\n'
        '\tif (!gpu->m_turn.HasWaiter()) return false;\n'
        '\tt_island_context_depth = ReleaseContextLocks(gpu->m_renderer);\n'
        '\tt_island_begin_ns      = TraceNs();\n'
        '\tgpu->m_turn.Unlock();\n'
        '\treturn true;\n'
        '}\n'
        '\n'
        'void GuestGpu::IslandEnd() {\n'
        '\tauto* const gpu   = g_gpu_state;\n'
        '\tconst auto  begin = TraceNs();\n'
        '\t// (The lane that holds the renderer lets a lane that comes back from an island in after its operation.)\n'
        '\tgpu->m_island_back.fetch_add(1, std::memory_order_relaxed);\n'
        '\tgpu->m_turn.LockPatient();\n'
        '\tgpu->m_island_back.fetch_sub(1, std::memory_order_relaxed);\n'
        '\tRestoreContextLocks(gpu->m_renderer, t_island_context_depth);\n'
        '\tg_diag_islands.fetch_add(1, std::memory_order_relaxed);\n'
        '\tg_diag_island_ns.fetch_add(begin - t_island_begin_ns, std::memory_order_relaxed);\n'
        '\tg_diag_island_back_ns.fetch_add(TraceNs() - begin, std::memory_order_relaxed);\n'
        '}\n'
        '\n'
        '// Two execution threads (m_exec2). A lane executes the operations of its guest queues in the order the command\n')
t = sub(t, rel,
        '\t\t\tif ((++since_check & 7u) == 0u && m_turn.HasWaiter() && TraceNs() - hold_begin > slice_ns) {\n',
        '\t\t\tif (m_island_back.load(std::memory_order_relaxed) != 0u) {\n'
        '\t\t\t\t++diag_yields;\n'
        '\t\t\t\tbreak;\n'
        '\t\t\t}\n'
        '\t\t\tif ((++since_check & 7u) == 0u && m_turn.HasWaiter() && TraceNs() - hold_begin > slice_ns) {\n')
t = sub(t, rel,
        '\tt_exec_lane          = lane;\n'
        '\tSetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);\n',
        '\tt_exec_lane          = lane;\n'
        '\tg_exec2_lane1        = lane == 1u;\n'
        '\tSetRendererIsland(&GuestGpu::IslandBegin, &GuestGpu::IslandEnd);\n'
        '\tSetMasterWaitService(&ServeFastRequestsInWait, &FastRequestsInWaitApply);\n')
t = sub(t, rel,
        '\t\t\t             static_cast<unsigned long long>(g_diag_exec2_free_ops.exchange(0)),\n'
        '\t\t\t             static_cast<unsigned long long>(g_diag_exec2_synced.exchange(0)));\n',
        '\t\t\t             static_cast<unsigned long long>(g_diag_exec2_free_ops.exchange(0)),\n'
        '\t\t\t             static_cast<unsigned long long>(g_diag_exec2_synced.exchange(0)));\n'
        '\t\t\tstd::fprintf(stderr,\n'
        '\t\t\t             "[diag] exec2 islands 2s: %llu stretches without the renderer (islands and the pieces between their "\n'
        '\t\t\t             "calls into it), %.0f ms/s in them, %.0f ms/s waiting to get the renderer back, %llu lookups made "\n'
        '\t\t\t             "again with it\\n",\n'
        '\t\t\t             static_cast<unsigned long long>(g_diag_islands.exchange(0)),\n'
        '\t\t\t             static_cast<double>(g_diag_island_ns.exchange(0)) / 1e6 / seconds,\n'
        '\t\t\t             static_cast<double>(g_diag_island_back_ns.exchange(0)) / 1e6 / seconds,\n'
        '\t\t\t             static_cast<unsigned long long>(DiagTakeIslandRedos()));\n')
out[rel] = (t, crlf)

for rel, (text, crlf) in out.items():
    if crlf: text = text.replace('\n', '\r\n')
    open(root + rel, 'wb').write(text.encode('utf-8'))
print('ok')
