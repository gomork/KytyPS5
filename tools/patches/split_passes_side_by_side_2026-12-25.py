# 12-25: split dispatches: the passes 1..N of one dispatch side by side on the GPU (opt-in file
# C:/Dev/kyty_splitpar_on / KYTY_SPLIT_PAR=1).
import sys


def patch(path, edits):
    with open(path, 'rb') as f:
        raw = f.read().decode('utf-8')
    crlf = '\r\n' in raw
    data = raw.replace('\r\n', '\n')
    for old, new in edits:
        if data.count(old) != 1:
            print('ANCHOR', path, data.count(old), repr(old[:90]))
            sys.exit(1)
        data = data.replace(old, new)
    with open(path, 'wb') as f:
        f.write((data.replace('\n', '\r\n') if crlf else data).encode('utf-8'))
    print('patched', path)


R = 'C:/Dev/KytyPS5/src/graphics/host_gpu/renderer/'
patch(R + 'renderCompute.cpp', [
    (
        '''namespace {
// [diag] "[diag] split census no-wait 2s", per thread.
''',
        '''// Split passes side by side. Opt-in: polled file C:/Dev/kyty_splitpar_on, or KYTY_SPLIT_PAR=1.
// The passes 1..N of a split dispatch are the same guest dispatch, each with one function linked: a lane runs to
// its end in the pass of its function and is killed in every other (docs/table-calls-design.md), so the passes
// write different pixels and none reads what another writes - on the console they are ONE dispatch whose waves
// run side by side. Here every pass stood between two global barriers and every bind of an output image added a
// barrier of its own, so the GPU ran them one after the other: a used pass takes 0.2-1.3 ms and none less than
// 0.2 ms however few pixels it shades (2026-12-25), ~20 of them a frame in one 15-25 ms command buffer that the
// frame's last label waits for. With the switch the first pass recorded keeps the barrier in front of it (pass 0
// and the census come first), the passes after it get none, and one barrier follows the last. Nothing is
// reordered and no command is dropped but those barriers.
// t_split_par: 0 = off, 1 = the first pass of such a run, 2 = a later one.
static bool SplitParOn() {
	static const bool forced = [] {
		const char* value = std::getenv("KYTY_SPLIT_PAR");
		return value != nullptr && value[0] == '1';
	}();
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_splitpar_on");
	}
	return forced || on;
}
static thread_local uint32_t t_split_par = 0;
// A pass after the first of a side-by-side run is being recorded: a repeated barrier of an image it writes (same
// layout, same access as the pass before left it in) is left out (Image::Transit).
bool SplitPassSideBySide() {
	return t_split_par == 2u;
}
namespace {
// [diag] "[diag] split census no-wait 2s", per thread.
'''
    ),
    # the record loop
    (
        '''		for (uint32_t pass = 1; pass < count; ++pass) {
			if (!wanted(pass)) continue;
			cache.SetSplitPass(pass);
			g_diag_split_pass = pass;
''',
        '''		const bool side_by_side = SplitParOn();
		uint32_t   in_run       = 0;
		for (uint32_t pass = 1; pass < count; ++pass) {
			if (!wanted(pass)) continue;
			cache.SetSplitPass(pass);
			g_diag_split_pass = pass;
			t_split_par       = side_by_side ? (in_run == 0u ? 1u : 2u) : 0u;
			++in_run;
'''
    ),
    (
        '''				cache.SetSplitPass(pass);
				dispatch_pass();
			}
			done[pass] = 1u;
		}
	};
''',
        '''				cache.SetSplitPass(pass);
				dispatch_pass();
			}
			done[pass] = 1u;
		}
		t_split_par = 0;
		if (side_by_side && in_run != 0u) {
			// The barrier every pass used to end with, once for the run.
			auto& run_buffer = scheduler.Current();
			run_buffer.EndRendering();
			ShaderAccessBarrier(run_buffer.Handle(), vk::PipelineStageFlagBits::eComputeShader);
			static uint64_t diag_runs = 0, diag_passes = 0;
			static auto     diag_last = std::chrono::steady_clock::now();
			++diag_runs;
			diag_passes += in_run;
			if (const auto now = std::chrono::steady_clock::now(); now - diag_last > std::chrono::seconds(2)) {
				std::fprintf(stderr, "[diag] split passes side by side 2s: %llu runs, %llu passes\\n",
				             static_cast<unsigned long long>(diag_runs), static_cast<unsigned long long>(diag_passes));
				diag_runs = diag_passes = 0;
				diag_last               = now;
			}
		}
	};
'''
    ),
    # direct pass
    (
        '''		// A host fence used to serialize every dispatch. Preserve its read-before-write ordering
		// while allowing the queue to execute asynchronously.
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
''',
        '''		// A host fence used to serialize every dispatch. Preserve its read-before-write ordering
		// while allowing the queue to execute asynchronously.
		if (t_split_par != 2u) ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
'''
    ),
    (
        '''	// The removed host fence also ordered read-only dispatches before later writers. A batched
	// dispatch gets this barrier when its batch is closed.
	if (!batched) ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
''',
        '''	// The removed host fence also ordered read-only dispatches before later writers. A batched
	// dispatch gets this barrier when its batch is closed (a side-by-side split pass: after its run).
	if (!batched && t_split_par == 0u) ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
'''
    ),
    # indirect pass
    (
        '''	} else if (HasStorageWrites(input_info, bindings)) {
		ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	const int diag_timer''',
        '''	} else if (HasStorageWrites(input_info, bindings)) {
		if (t_split_par != 2u) ShaderWriteHazardBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	}
	vk_buffer.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline.pipeline);
	const int diag_timer'''
    ),
    (
        '''	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	if (!batched) ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	batch_scope.reset();
''',
        '''	Common::DebugCounters::Add(Common::DebugCounters::Counter::Dispatches);
	if (!batched && t_split_par == 0u) ShaderAccessBarrier(vk_buffer, vk::PipelineStageFlagBits::eComputeShader);
	batch_scope.reset();
'''
    ),
])
patch(R + 'image/image.cpp', [(
    '''	if (barriers.empty()) {
		return;
	}
	// A storage image written by consecutive draws of one render pass (OPT-IN for now: file
''',
    '''	if (barriers.empty()) {
		return;
	}
	// Split passes side by side (opt-in, RenderExecutor::RunSplitPasses): the passes after the first write the
	// same output images in the same layout, and the barrier "a written image gets one before every further use"
	// would run them one after the other again. A real change of layout or access still gets its barrier.
	if (SplitPassSideBySide() &&
	    std::ranges::all_of(barriers, [](const vk::ImageMemoryBarrier2& barrier) {
		    return barrier.oldLayout == barrier.newLayout && barrier.srcAccessMask == barrier.dstAccessMask;
	    })) {
		return;
	}
	// A storage image written by consecutive draws of one render pass (OPT-IN for now: file
'''
)])
