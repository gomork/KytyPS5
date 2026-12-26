#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "common/diagSwitch.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/sync.h"

#include "gpu_blit_shaders/gpu_queue_probe_spv.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <vector>
#include <cstring>
#include <filesystem>
#include <map>
#include <functional>
#include <string>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <deque>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <vk_mem_alloc.h>

namespace Libs::Graphics {

// The caller's place in the thread split by guest queue (render.h).
thread_local uint32_t g_gpu_thread_role = 0;
// The caller's recorder (render.h): follows the role once the compute-queue thread has its own buffer.
thread_local uint32_t g_gpu_recorder = 0;
// The resolve thread of the staged pipeline: it records nothing (role 0, recorder 0) and has a third set of what
// belongs to "the draw a thread is working on" (bound registers, pipeline-cache lookup state, executor), so role
// and recorder 1 are the second execution lane's.
thread_local bool g_gpu_resolve_thread = false;
// [diag] Early labels that the rule "before the oldest open tick" alone would have released before their
// own queue's submitted work.
static std::atomic<uint64_t> g_diag_label_too_early {0};
// [diag] Times an older operation was queued in front of one whose tick the operations runner waited for.
static std::atomic<uint64_t> g_diag_runner_looked_again {0};

namespace {
// Thread split, recorders ordered by conflict: inside a submission there are no access notes and no
// conflicts (its closing barriers are not new work).
thread_local int t_recorder_submitting = 0;
struct RecorderSubmitting {
	RecorderSubmitting() { ++t_recorder_submitting; }
	~RecorderSubmitting() { --t_recorder_submitting; }
};
} // namespace

static thread_local CommandScheduler* g_deferred_callback_scheduler = nullptr;

uint64_t PresentedFramesTotal(); // swapchain.cpp

int DiagCurrentGuestQueue(); // [diag] graphicsRun.cpp

namespace {
// [diag] Frame breakdown: GPU busy time from timestamps at the start and end of every command buffer
// (the union of their intervals, so overlap counts once), with the GPU thread's split into idle,
// working and waiting on the GPU; "[diag] frame breakdown 2s". Off with KYTY_DIAG_FRAME=0.
struct DiagFrame {
	vk::Device                                    device;
	vk::QueryPool                                 pool;
	double                                        period_ns = 1.0;
	static constexpr uint32_t                     Slots     = 4096;
	uint32_t                                      next      = 0;
	std::deque<uint32_t>                          pending;
	std::unordered_map<const void*, uint32_t>     open; // by command buffer wrapper
	uint64_t                                      last_end      = 0;
	double                                        busy_ms       = 0.0;
	double                                        max_buffer_ms = 0.0;
	uint64_t                                      buffers       = 0;
	uint64_t                                      submits       = 0;
	uint64_t                                      frames0       = 0;
	std::chrono::steady_clock::time_point         last          = std::chrono::steady_clock::now();
	// [diag] The guest queue each command buffer was recorded for (0 graphics, 1 compute, 2 neither),
	// and the busy time and buffer count by it (what a host queue per guest queue would separate).
	std::array<uint8_t, Slots> owner {};
	// [diag] Compute-queue buffers' busy time by the kinds of other work they hold (measure only).
	std::array<uint32_t, Slots>                               other_work {};
	std::unordered_map<uint32_t, std::pair<double, uint64_t>> busy_by_other_work;
	// [diag] Buffers that record nothing (kind 0): what a submission by itself costs. Own time is
	// begin to end stamp; "late" ones begin after the previous buffer's end (the GPU had nothing
	// queued), with the idle gap before them.
	double   empty_own_ms = 0.0, empty_gap_ms = 0.0, empty_early_ms = 0.0;
	uint64_t empty_late = 0, empty_count = 0;
	std::array<double, 3>      owner_busy_ms {};
	std::array<double, 3>      owner_own_ms {}; // begin to end of each buffer, overlap not removed
	std::array<uint64_t, 3>    owner_buffers {};
	// [diag] Anatomy of the GPU thread's waits. Per buffer: its host tick and the host clock at its
	// submission; when its stamps arrive, its begin and end on the host clock (10 ns units, through
	// the shader clock offset). Per wait: the tick waited for, and the host clock around the wait.
	std::array<uint64_t, Slots> tick {}, submit_host {}; // tick: 0 not assigned yet, UINT64_MAX none (another thread's)
	std::array<const MasterSemaphore*, Slots> master {};
	struct TickTimes {
		uint64_t tick = 0, submit = 0, begin = 0, end = 0;
	};
	std::array<TickTimes, 8192> tick_times {};
	struct TickWait {
		uint64_t tick = 0, begin = 0, end = 0;
	};
	std::vector<TickWait> waits;
	int                   last_slot = -1; // the slot of the buffer DiagFrameEnd just closed
	std::array<uint64_t, 2> lane_end {};        // host clock: end of each guest queue's newest buffer
	std::array<double, 2>   lane_lost_ms {};    // time its buffers stood behind the other queue's
	std::array<uint64_t, 2> lane_begin {};      // host clock: begin of each guest queue's newest buffer
	double                  concurrent_ms    = 0.0; // time buffers of the two queues ran side by side
	uint64_t                concurrent_count = 0;
	std::array<const char*, Slots> category {}; // [diag] overlap category of each buffer (a literal)
	int                            noted_slot = -1;
	std::array<std::map<const char*, std::pair<double, uint64_t>>, 2> lost_by_category;
	std::array<uint64_t, 2> lane_lost_count {};
	uint64_t              diag_ticks_noted = 0, diag_stamps_placed = 0;
	// [diag] Sync trace (file C:/Dev/kyty_trace_sync_on -> C:/Dev/kyty_trace_sync.txt), for an offline replay
	// of "what if this kind of wait were not there": "G tick submit begin end queue" per command buffer and
	// "W tick begin end kind" per wait of the GPU thread, all on the host clock in 10 ns units.
	std::FILE* trace = nullptr;
};
std::mutex            g_frame_mutex;
// [diag] What the calling thread's next GPU waits are for (a literal; null = other).
thread_local const char* t_diag_wait_kind = nullptr;
DiagFrame*            g_frame         = nullptr;
thread_local bool     g_is_gpu_thread = false;
std::atomic<uint64_t> g_gpu_thread_work_ns {0};
std::atomic<uint64_t> g_gpu_thread_wait_ns {0};

bool DiagFrameOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DIAG_FRAME");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

void DiagFrameCollect(DiagFrame& f, bool all) {
	while (!f.pending.empty()) {
		const auto              slot = f.pending.front();
		std::array<uint64_t, 4> data {}; // begin, availability, end, availability
		const auto result = f.device.getQueryPoolResults(f.pool, slot * 2u, 2u, sizeof(data), data.data(),
		                                                 2u * sizeof(uint64_t),
		                                                 vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
		bool ready = (result == vk::Result::eSuccess || result == vk::Result::eNotReady) && data[1] != 0u && data[3] != 0u;
		// The stamps are this buffer's only once it has run: until its reset command executes, the
		// slot still reports the stamps of the buffer that used it before (available at once, and
		// wrong: every per-buffer attribution before 2026-12-20 18:15 paired a buffer's owner with
		// the times of the buffer 4096 submissions earlier). So a slot is read when its host tick is
		// done. Buffers of other threads have no tick here and are left out.
		const auto tick = f.tick[slot];
		if (tick == 0u && !all) break; // closed, its tick is being assigned
		const bool done = tick != 0u && tick != UINT64_MAX && f.master[slot] != nullptr &&
		                  f.master[slot]->KnownGpuTick() >= tick;
		if (tick != UINT64_MAX && !done && !all) break;
		if (done && !ready && !all) break; // done, results arrive in a moment
		ready = ready && done;
		f.pending.pop_front();
		if (!ready || data[2] < data[0]) {
			f.tick[slot] = 0;
			continue;
		}
		const auto begin = std::max(data[0], f.last_end);
		if (data[2] > begin) f.busy_ms += static_cast<double>(data[2] - begin) * f.period_ns / 1e6;
		const auto owner = f.owner[slot] < 3u ? f.owner[slot] : uint8_t {2};
		if (data[2] > begin) f.owner_busy_ms[owner] += static_cast<double>(data[2] - begin) * f.period_ns / 1e6;
		f.owner_own_ms[owner] += static_cast<double>(data[2] - data[0]) * f.period_ns / 1e6;
		if (owner == 1u && f.other_work[slot] != UINT32_MAX) {
			auto& entry = f.busy_by_other_work[f.other_work[slot]];
			if (data[2] > begin) entry.first += static_cast<double>(data[2] - begin) * f.period_ns / 1e6;
			entry.second++;
			if (f.other_work[slot] == 0u) {
				f.empty_count++;
				f.empty_own_ms += static_cast<double>(data[2] - data[0]) * f.period_ns / 1e6;
				if (data[0] >= f.last_end) {
					f.empty_late++;
					f.empty_gap_ms += static_cast<double>(data[0] - f.last_end) * f.period_ns / 1e6;
				} else {
					f.empty_early_ms += static_cast<double>(f.last_end - data[0]) * f.period_ns / 1e6;
				}
			}
		}
		f.owner_buffers[owner]++;
		{
			const double ticks  = f.period_ns / 10.0; // 10 ns units per timestamp count
			const auto   offset = Sync::ShaderClockOffset();
			f.tick_times[f.tick[slot] % f.tick_times.size()] = {
			    f.tick[slot], f.submit_host[slot],
			    static_cast<uint64_t>(static_cast<int64_t>(static_cast<double>(data[0]) * ticks) + offset),
			    static_cast<uint64_t>(static_cast<int64_t>(static_cast<double>(data[2]) * ticks) + offset)};
			if (f.trace != nullptr) {
				const auto& placed = f.tick_times[f.tick[slot] % f.tick_times.size()];
				std::fprintf(f.trace, "G %llu %llu %llu %llu %u\n", static_cast<unsigned long long>(placed.tick),
				             static_cast<unsigned long long>(placed.submit), static_cast<unsigned long long>(placed.begin),
				             static_cast<unsigned long long>(placed.end), static_cast<unsigned>(owner));
			}
			f.tick[slot] = 0;
			f.diag_stamps_placed++;
			// [diag] What the single line costs: how much earlier this buffer could have begun if it had
			// not stood behind the other guest queue's buffers (it was submitted, and its own queue's
			// previous buffer was done). An upper bound for what overlapping the queues can give.
			if (owner < 2u) {
				const auto& t      = f.tick_times[(f.tick_times.size() + 0u) % f.tick_times.size()];
				(void)t;
				const auto begin_h = static_cast<uint64_t>(static_cast<int64_t>(static_cast<double>(data[0]) * ticks) + offset);
				const auto end_h   = static_cast<uint64_t>(static_cast<int64_t>(static_cast<double>(data[2]) * ticks) + offset);
				const auto ready   = std::max(f.submit_host[slot], f.lane_end[owner]);
				const auto other   = std::min(f.lane_end[1u - owner], begin_h);
				if (other > ready) {
					f.lane_lost_ms[owner] += static_cast<double>(other - ready) / 1e5;
					f.lane_lost_count[owner]++;
					if (f.category[slot] != nullptr) {
						auto& entry = f.lost_by_category[owner][f.category[slot]];
						entry.first += static_cast<double>(other - ready) / 1e5;
						entry.second++;
					}
				}
				// [diag] Did the GPU really run it beside the other queue's work? The time this buffer and
				// the other queue's newest buffer were both between their begin and end stamps.
				if (begin_h < f.lane_end[1u - owner] && f.lane_begin[1u - owner] < end_h) {
					const auto both = std::min(end_h, f.lane_end[1u - owner]) - std::max(begin_h, f.lane_begin[1u - owner]);
					f.concurrent_ms += static_cast<double>(both) / 1e5;
					f.concurrent_count++;
				}
				f.lane_begin[owner] = begin_h;
				f.lane_end[owner]   = std::max(f.lane_end[owner], end_h);
			}
		}
		f.max_buffer_ms = std::max(f.max_buffer_ms, static_cast<double>(data[2] - data[0]) * f.period_ns / 1e6);
		f.last_end      = std::max(f.last_end, data[2]);
		f.buffers++;
	}
}

// Epoch of shader clocks. Shaders' S_MEMREALTIME reads the host GPU's device clock (100 MHz), while
// RELEASE_MEM/COPY_DATA reference-clock values come from the CPU clock; their epochs differ, so a
// deadline the game derives from a CPU-side timestamp looked far in the future to a shader (Wolverine's
// frame pacer CS 0x46a9dd4051711346 then spun its whole cap, 8-33 ms per frame). Moving the reference
// clock to the GPU epoch instead stalled the level load (CPU-side code relates it to CPU time), so
// shaders add the offset (shader data, Bindings::clock_offset_dword).
// The offset is measured with one-time command buffers that only write a timestamp, each bracketed by
// host clock reads: before any guest work (calibration), then every half second on a thread of its own
// (the clocks drift apart by ~15 ppm). A tracking sample's host clock before the submission minus the
// timestamp is a lower bound of the offset, tight when the queue was idle; the offset follows the
// maximum over the last 30 s. (Timestamps in every guest command buffer, the first way of tracking,
// may have reset queries still in use: GPU hangs.) KYTY_CLOCK_SYNC=0 turns it all off.
bool ClockSyncOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_CLOCK_SYNC");
		return value == nullptr || value[0] != '0';
	}();
	return on;
}

class ClockProbe {
public:
	explicit ClockProbe(GraphicContext& graphics): m_graphics(graphics), m_device(graphics.device) {
		m_ticks_per_timestamp = static_cast<double>(graphics.GetPhysicalDeviceProperties().limits.timestampPeriod) / 10.0;
		vk::CommandPoolCreateInfo pool_info {};
		pool_info.queueFamilyIndex = graphics.queue_family;
		pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
		if (m_device.createCommandPool(&pool_info, nullptr, &m_pool) != vk::Result::eSuccess) return;
		vk::QueryPoolCreateInfo query_info {};
		query_info.queryType  = vk::QueryType::eTimestamp;
		query_info.queryCount = 1;
		if (m_device.createQueryPool(&query_info, nullptr, &m_queries) != vk::Result::eSuccess) return;
		vk::CommandBufferAllocateInfo alloc {};
		alloc.commandPool        = m_pool;
		alloc.level              = vk::CommandBufferLevel::ePrimary;
		alloc.commandBufferCount = 1;
		vk::FenceCreateInfo fence_info {};
		m_valid = m_device.allocateCommandBuffers(&alloc, &m_buffer) == vk::Result::eSuccess &&
		          m_device.createFence(&fence_info, nullptr, &m_fence) == vk::Result::eSuccess;
	}
	~ClockProbe() {
		if (m_fence) m_device.destroyFence(m_fence);
		if (m_queries) m_device.destroyQueryPool(m_queries);
		if (m_pool) m_device.destroyCommandPool(m_pool);
	}
	ClockProbe(const ClockProbe&)            = delete;
	ClockProbe& operator=(const ClockProbe&) = delete;

	// One timestamp: host clock before the submission and after the fence, and the GPU clock between.
	bool Sample(uint64_t& before, uint64_t& after, int64_t& gpu) {
		if (!m_valid) return false;
		vk::CommandBufferBeginInfo begin {};
		begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
		if (m_buffer.begin(&begin) != vk::Result::eSuccess) return false;
		m_buffer.resetQueryPool(m_queries, 0, 1);
		m_buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, m_queries, 0);
		if (m_buffer.end() != vk::Result::eSuccess) return false;
		vk::SubmitInfo submit {};
		submit.commandBufferCount = 1;
		submit.pCommandBuffers    = &m_buffer;
		{
			Common::LockGuard lock(m_graphics.queue_mutex);
			before = Sync::ReadHostReferenceClock();
			if (m_graphics.queue.submit(1, &submit, m_fence) != vk::Result::eSuccess) return m_valid = false;
		}
		if (m_device.waitForFences(1, &m_fence, VK_TRUE, 2'000'000'000ull) != vk::Result::eSuccess) return m_valid = false;
		after = Sync::ReadHostReferenceClock();
		(void)m_device.resetFences(1, &m_fence);
		std::array<uint64_t, 2> data {}; // timestamp, availability
		const bool read = m_device.getQueryPoolResults(m_queries, 0, 1, sizeof(data), data.data(), sizeof(data),
		                                               vk::QueryResultFlagBits::e64 |
		                                                   vk::QueryResultFlagBits::eWithAvailability) == vk::Result::eSuccess &&
		                  data[1] != 0u;
		(void)m_buffer.reset();
		gpu = static_cast<int64_t>(static_cast<double>(data[0]) * m_ticks_per_timestamp);
		return read;
	}

private:
	GraphicContext&   m_graphics;
	vk::Device        m_device;
	double            m_ticks_per_timestamp = 1.0;
	vk::CommandPool   m_pool;
	vk::QueryPool     m_queries;
	vk::CommandBuffer m_buffer;
	vk::Fence         m_fence;
	bool              m_valid = false;
};

// Follows drift on a thread of its own (it waits on its fences, never on the GPU thread's work).
void ClockSyncTrack(GraphicContext& graphics) {
	static std::once_flag started;
	std::call_once(started, [&graphics] {
		std::thread([&graphics] {
			ClockProbe                   probe(graphics);
			constexpr uint32_t           Windows = 60; // of 0.5 s: 30 s
			std::array<int64_t, Windows> window_max {};
			std::array<bool, Windows>    window_set {};
			for (uint64_t sample_index = 0;; ++sample_index) {
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
				uint64_t before = 0, after = 0;
				int64_t  gpu = 0;
				if (!probe.Sample(before, after, gpu)) {
					std::fprintf(stderr, "[clock] tracking stopped: sample failed\n");
					return; // device lost or shutting down
				}
				const auto sample = static_cast<int64_t>(before) - gpu;
				// Not drift: a sample over 1 s from the current offset.
				const auto slot = sample_index % Windows;
				window_set[slot] = std::llabs(sample - Sync::ShaderClockOffset()) <= 100'000'000;
				window_max[slot] = sample;
				if (sample_index + 1u < Windows) continue; // the calibration stands for the first 30 s
				int64_t offset = INT64_MIN;
				for (uint32_t i = 0; i < Windows; ++i)
					if (window_set[i]) offset = std::max(offset, window_max[i]);
				if (offset == INT64_MIN) continue;
				const auto previous = Sync::ShaderClockOffset();
				Sync::SetShaderClockOffset(offset);
				if (std::llabs(offset - previous) > 100'000 || sample_index % 120u == 0u)
					std::fprintf(stderr, "[clock] offset now %lld ticks (%+.3f ms; last sample %+.3f ms, bracket %.0f us)\n",
					             static_cast<long long>(offset), static_cast<double>(offset - previous) / 1e5,
					             static_cast<double>(sample - offset) / 1e5, static_cast<double>(after - before) / 100.0);
			}
		}).detach();
	});
}

// Measured once before the guest sees any reference-clock value: the narrowest of eight brackets gives
// the offset to within its width (microseconds on an idle GPU).
void ClockSyncCalibrate(GraphicContext& graphics) {
	if (!ClockSyncOn()) return;
	bool     have  = false;
	int64_t  best  = 0;
	uint64_t width = UINT64_MAX;
	{
		ClockProbe probe(graphics);
		for (int attempt = 0; attempt < 8; ++attempt) {
			uint64_t before = 0, after = 0;
			int64_t  gpu = 0;
			if (!probe.Sample(before, after, gpu)) break;
			if (after - before < width) {
				width = after - before;
				// The timestamp lies within [before, after]: the midpoint errs by at most half the width.
				best = static_cast<int64_t>(before + (after - before) / 2u) - gpu;
				have = true;
			}
		}
	}
	if (!have) return;
	Sync::SetShaderClockOffset(best);
	std::fprintf(stderr, "[clock] calibrated: reference clock minus GPU device clock %lld ticks (%.3f s), +-%.1f us\n",
	             static_cast<long long>(best), static_cast<double>(best) / 1e8, static_cast<double>(width) / 200.0);
	ClockSyncTrack(graphics);
}

void DiagFrameBegin(GraphicContext& graphics, const void* key, CommandRecorder buffer) {
	if (!DiagFrameOn() || !Common::DiagTimingOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr) {
		auto* f      = new DiagFrame;
		f->device    = graphics.device;
		f->period_ns = graphics.GetPhysicalDeviceProperties().limits.timestampPeriod;
		vk::QueryPoolCreateInfo info {};
		info.queryType  = vk::QueryType::eTimestamp;
		info.queryCount = DiagFrame::Slots * 2u;
		if (f->device.createQueryPool(&info, nullptr, &f->pool) != vk::Result::eSuccess) {
			delete f;
			return;
		}
		f->frames0 = PresentedFramesTotal();
		g_frame    = f;
	}
	auto& f = *g_frame;
	if (f.pending.size() + f.open.size() >= DiagFrame::Slots - 1u) DiagFrameCollect(f, true);
	const auto slot = f.next++ % DiagFrame::Slots;
	buffer.resetQueryPool(f.pool, slot * 2u, 2u);
	buffer.writeTimestamp2(vk::PipelineStageFlagBits2::eNone, f.pool, slot * 2u);
	f.open[key] = slot;
}

void DiagFrameEnd(const void* key, CommandRecorder buffer) {
	if (!DiagFrameOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr) return;
	auto& f  = *g_frame;
	auto  it = f.open.find(key);
	if (it == f.open.end()) return;
	// [diag] C:/Dev/kyty_endstamp_top: the end stamp without waiting for the end of the pipeline, to
	// tell a buffer's work from the latency of the end-of-pipe stamp itself.
	static int64_t stamp_checked = 0;
	static bool    stamp_top     = false;
	if (const auto now_ns = Common::CoarseNowNs(); now_ns - stamp_checked > 2'000'000'000ll) {
		stamp_checked = now_ns;
		stamp_top     = std::filesystem::exists("C:/Dev/kyty_endstamp_top");
	}
	buffer.writeTimestamp2(stamp_top ? vk::PipelineStageFlagBits2::eNone : vk::PipelineStageFlagBits2::eAllCommands, f.pool,
	                       it->second * 2u + 1u);
	const auto queue    = DiagCurrentGuestQueue();
	f.owner[it->second] = queue == 0 ? uint8_t {0} : queue > 0 ? uint8_t {1} : uint8_t {2};
	f.other_work[it->second] = g_is_gpu_thread ? CommandBufferOtherWork() : UINT32_MAX;
	f.pending.push_back(it->second);
	f.last_slot            = g_is_gpu_thread ? static_cast<int>(it->second) : -1;
	f.tick[it->second]     = g_is_gpu_thread ? uint64_t {0} : UINT64_MAX;
	f.open.erase(it);
	f.submits++;
	DiagFrameCollect(f, false);
	const auto now = std::chrono::steady_clock::now();
	if (now - f.last < std::chrono::seconds(2)) return;
	const double seconds = std::chrono::duration<double>(now - f.last).count();
	const auto   frames  = PresentedFramesTotal();
	{
		std::error_code ec;
		const bool      want = std::filesystem::exists("C:/Dev/kyty_trace_sync_on", ec);
		if (want && f.trace == nullptr) f.trace = std::fopen("C:/Dev/kyty_trace_sync.txt", "ab");
		if (f.trace != nullptr) {
			std::fprintf(f.trace, "F %llu %llu\n", static_cast<unsigned long long>(Sync::ReadHostReferenceClock()),
			             static_cast<unsigned long long>(frames));
			if (!want) {
				std::fclose(f.trace);
				f.trace = nullptr;
			}
		}
	}
	const double work    = static_cast<double>(g_gpu_thread_work_ns.exchange(0)) / 1e6;
	const double wait    = static_cast<double>(g_gpu_thread_wait_ns.exchange(0)) / 1e6;
	std::fprintf(stderr,
	             "[diag] frame breakdown 2s: %.1f fps; GPU busy %.0f ms/s (%llu buffers done of %llu submitted, longest "
	             "%.1f ms); GPU thread working %.0f ms/s of which waiting on the GPU %.0f ms/s, idle %.0f ms/s\n",
	             static_cast<double>(frames - f.frames0) / seconds, f.busy_ms / seconds,
	             static_cast<unsigned long long>(f.buffers), static_cast<unsigned long long>(f.submits),
	             f.max_buffer_ms, work / seconds, wait / seconds, std::max(0.0, 1000.0 - work / seconds));
	std::fprintf(stderr, "[diag] gpu busy by guest queue 2s: graphics %.0f ms/s in %llu buffers, compute %.0f ms/s in %llu, "
	             "neither %.0f ms/s in %llu (begin to end of the buffers: %.0f / %.0f / %.0f ms/s)\n",
	             f.owner_busy_ms[0] / seconds, static_cast<unsigned long long>(f.owner_buffers[0]), f.owner_busy_ms[1] / seconds,
	             static_cast<unsigned long long>(f.owner_buffers[1]), f.owner_busy_ms[2] / seconds,
	             static_cast<unsigned long long>(f.owner_buffers[2]), f.owner_own_ms[0] / seconds, f.owner_own_ms[1] / seconds,
	             f.owner_own_ms[2] / seconds);
	// [diag] Where the waits' time went. Each wait is for one tick: until the GPU began that tick's
	// buffer it was working on what was queued in front; then the buffer itself; then the time from
	// its end stamp until the wait returned.
	{
		double                in_front = 0.0, own = 0.0, after = 0.0, total = 0.0, before_submit = 0.0;
		uint64_t              matched = 0, missing = 0;
		std::vector<double>   afters;
		std::vector<DiagFrame::TickWait> keep;
		for (const auto& w: f.waits) {
			const auto& t = f.tick_times[w.tick % f.tick_times.size()];
			if (t.tick != w.tick) {
				// its stamps have not arrived yet (keep recent ones for the next report)
				if (keep.size() < 512u && f.waits.size() - static_cast<size_t>(&w - f.waits.data()) < 512u) keep.push_back(w);
				else missing++;
				continue;
			}
			matched++;
			const auto ms = [](uint64_t a, uint64_t b) { return a > b ? static_cast<double>(a - b) / 1e5 : 0.0; };
			total += ms(w.end, w.begin);
			in_front += ms(std::min(t.begin, w.end), w.begin);
			own += ms(std::min(t.end, w.end), std::max(t.begin, w.begin));
			after += ms(w.end, std::max(t.end, w.begin));
			afters.push_back(ms(w.end, t.end) * 1000.0 - (t.end > w.end ? static_cast<double>(t.end - w.end) / 100.0 : 0.0));
			before_submit += ms(w.begin, t.submit);
		}
		std::fprintf(stderr, "[diag] behind the other queue 2s: graphics buffers %.0f ms/s in %llu buffers, compute buffers %.0f "
		             "ms/s in %llu (submitted, own queue done, waiting for the other queue's buffer to end)\n",
		             f.lane_lost_ms[0] / seconds, static_cast<unsigned long long>(f.lane_lost_count[0]),
		             f.lane_lost_ms[1] / seconds, static_cast<unsigned long long>(f.lane_lost_count[1]));
		std::fprintf(stderr, "[diag] side by side 2s: buffers of the two guest queues were both running for %.0f ms/s (%llu "
		             "pairs)\n", f.concurrent_ms / seconds, static_cast<unsigned long long>(f.concurrent_count));
		f.concurrent_ms    = 0.0;
		f.concurrent_count = 0;
		f.lane_lost_ms    = {};
		f.lane_lost_count = {};
		for (size_t lane = 0; lane < 2u; ++lane) {
			if (f.lost_by_category[lane].empty()) continue;
			std::vector<std::pair<double, const char*>> list;
			for (const auto& [name, entry]: f.lost_by_category[lane]) list.emplace_back(entry.first, name);
			std::sort(list.begin(), list.end(), std::greater<>());
			std::string text;
			for (size_t i = 0; i < list.size() && i < 10u; ++i) {
				char item[200];
				std::snprintf(item, sizeof(item), " [%.0f ms/s in %llu: %s]", list[i].first / seconds,
				              static_cast<unsigned long long>(f.lost_by_category[lane][list[i].second].second), list[i].second);
				text += item;
			}
			std::fprintf(stderr, "[diag] behind the other queue, %s buffers by overlap category:%s\n",
			             lane == 0 ? "graphics" : "compute", text.c_str());
			f.lost_by_category[lane].clear();
		}
		std::fprintf(stderr, "[diag] wait anatomy counts: %zu waits noted, %llu matched, %llu dropped, %zu kept; ticks noted %llu, "
		             "stamps placed %llu\n", f.waits.size(), static_cast<unsigned long long>(matched),
		             static_cast<unsigned long long>(missing), keep.size(), static_cast<unsigned long long>(f.diag_ticks_noted),
		             static_cast<unsigned long long>(f.diag_stamps_placed));
		f.diag_ticks_noted = f.diag_stamps_placed = 0;
		f.waits = std::move(keep);
		if (matched != 0u) {
			std::sort(afters.begin(), afters.end());
			std::fprintf(stderr,
			             "[diag] wait anatomy 2s: %llu waits, %.0f ms/s: GPU on work queued in front %.0f, on the awaited buffer %.0f, "
			             "from its end stamp to the wait's return %.0f ms/s (per wait: median %.0f us, 90%% %.0f us, max %.0f us); "
			             "%llu waits without stamps\n",
			             static_cast<unsigned long long>(matched), total / seconds, in_front / seconds, own / seconds,
			             after / seconds, afters[afters.size() / 2], afters[afters.size() * 9 / 10], afters.back(),
			             static_cast<unsigned long long>(missing));
		}
	}
	if (!f.busy_by_other_work.empty()) {
		std::vector<std::pair<double, uint32_t>> kinds;
		for (const auto& [mask, entry]: f.busy_by_other_work) kinds.emplace_back(entry.first, mask);
		std::sort(kinds.begin(), kinds.end(), std::greater<>());
		std::fprintf(stderr, "[diag] queue2 sizing: GPU busy time of compute buffers by what they hold (ms/s, buffers per 2 s):");
		for (size_t i = 0; i < kinds.size() && i < 12u; ++i)
			std::fprintf(stderr, " [%.0f ms/s in %llu: %s]", kinds[i].first / seconds,
			             static_cast<unsigned long long>(f.busy_by_other_work[kinds[i].second].second),
			             CommandBufferOtherWorkNames(kinds[i].second).c_str());
		std::fprintf(stderr, "\n");
		f.busy_by_other_work.clear();
		if (f.empty_count != 0u) {
			const auto count = static_cast<double>(f.empty_count);
			std::fprintf(stderr, "[diag] queue2 sizing: %llu compute buffers recording nothing: begin to end %.0f us each; "
			             "%llu began after the buffer before them had ended (GPU idle for %.0f us each before), the others "
			             "began %.0f us before it ended\n",
			             static_cast<unsigned long long>(f.empty_count), f.empty_own_ms * 1000.0 / count,
			             static_cast<unsigned long long>(f.empty_late),
			             f.empty_late != 0u ? f.empty_gap_ms * 1000.0 / static_cast<double>(f.empty_late) : 0.0,
			             f.empty_count != f.empty_late
			                 ? f.empty_early_ms * 1000.0 / static_cast<double>(f.empty_count - f.empty_late) : 0.0);
			f.empty_own_ms = f.empty_gap_ms = f.empty_early_ms = 0.0;
			f.empty_late = f.empty_count = 0;
		}
	}
	f.owner_busy_ms = {};
	f.owner_own_ms  = {};
	f.owner_buffers = {};
	f.frames0       = frames;
	f.busy_ms       = 0.0;
	f.max_buffer_ms = 0.0;
	f.buffers       = 0;
	f.submits       = 0;
	f.last          = now;
}
} // namespace

void DiagMarkGpuThread() {
	g_is_gpu_thread = true;
}

int  DiagGpuScopeBegin(const CommandBuffer& command, const char* name); // renderCompute.cpp
void DiagGpuScopeEnd(const CommandBuffer& command, int pair);

static int g_diag_gpu_scope_depth = 0;
DiagGpuScope::DiagGpuScope(CommandScheduler& scheduler, const char* name): m_scheduler(scheduler) {
	if (!g_is_gpu_thread || !Common::DiagGpuTimersOn()) return;
	m_counted = true;
	if (g_diag_gpu_scope_depth++ > 0) return; // nested: the outer scope counts
	auto& command = m_scheduler.Current();
	if (command.Rendering()) return; // its queries are reset in the buffer, which a render pass does not allow
	m_pair = DiagGpuScopeBegin(command, name);
}
DiagGpuScope::~DiagGpuScope() {
	if (!m_counted) return;
	g_diag_gpu_scope_depth--;
	if (m_pair < 0) return;
	// After a submit inside the scope (a download waits) the stamp lands at the start of the next
	// buffer, which is when the copy has finished.
	auto& command = m_scheduler.Current();
	if (command.Rendering()) command.EndRendering();
	DiagGpuScopeEnd(command, m_pair);
}

void DiagAddGpuThreadWork(uint64_t ns) {
	g_gpu_thread_work_ns.fetch_add(ns, std::memory_order_relaxed);
}

// [diag] Thread split: GPU waits a guest queue thread made WITHOUT handing the renderer over, per thread.
static std::array<std::atomic<uint64_t>, 2> g_diag_wait_with_renderer {};
uint64_t DiagTakeWaitWithRenderer(uint32_t role) {
	return g_diag_wait_with_renderer[role].exchange(0, std::memory_order_relaxed);
}
void DiagAddGpuThreadWait(uint64_t ns) {
	if (g_is_gpu_thread) {
		g_gpu_thread_wait_ns.fetch_add(ns, std::memory_order_relaxed);
		if (!RendererPaused()) g_diag_wait_with_renderer[g_gpu_thread_role].fetch_add(ns, std::memory_order_relaxed);
	}
}

CommandScheduler::CommandPool::CommandPool(GraphicContext& graphics, MasterSemaphore& master, uint32_t family)
    : m_graphics(graphics), m_master(master) {
	EXIT_IF(family == static_cast<uint32_t>(-1));
	vk::CommandPoolCreateInfo create {};
	create.queueFamilyIndex = family;
	create.flags            = vk::CommandPoolCreateFlagBits::eTransient |
	                          vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
	const auto result       = graphics.device.createCommandPool(&create, nullptr, &m_pool);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_pool == nullptr);
}

CommandScheduler::CommandPool::~CommandPool() {
	m_graphics.device.destroyCommandPool(m_pool, nullptr);
}

size_t CommandScheduler::CommandPool::Grow() {
	const auto first = m_ticks.size();
	m_ticks.resize(first + GrowStep);
	m_buffers.resize(first + GrowStep);

	vk::CommandBufferAllocateInfo allocate {};
	allocate.commandPool        = m_pool;
	allocate.level              = vk::CommandBufferLevel::ePrimary;
	allocate.commandBufferCount = static_cast<uint32_t>(GrowStep);
	EXIT_IF(m_graphics.device.allocateCommandBuffers(&allocate, m_buffers.data() + first) !=
	        vk::Result::eSuccess);
	return first;
}

vk::CommandBuffer CommandScheduler::CommandPool::Commit() {
	auto       gpu_tick = m_master.KnownGpuTick();
	const auto search   = [this, &gpu_tick](size_t begin, size_t end) -> std::optional<size_t> {
		for (size_t index = begin; index < end; ++index) {
			if (gpu_tick >= m_ticks[index]) {
				m_ticks[index] = m_master.CurrentTick();
				return index;
			}
		}
		return std::nullopt;
	};

	auto found = search(m_hint, m_ticks.size());
	if (!found) {
		m_master.Refresh();
		gpu_tick = m_master.KnownGpuTick();
		found    = search(m_hint, m_ticks.size());
	}
	if (!found) {
		found = search(0, m_hint);
	}
	if (!found) {
		found           = Grow();
		m_ticks[*found] = m_master.CurrentTick();
	}

	m_hint = (*found + 1) % m_ticks.size();
	m_last = *found;
	return m_buffers[*found];
}

std::pair<vk::CommandBuffer, size_t> CommandScheduler::CommandPool::CommitDeferred() {
	constexpr auto Busy     = std::numeric_limits<uint64_t>::max();
	auto           gpu_tick = m_master.KnownGpuTick();
	const auto     search   = [this, &gpu_tick](size_t begin, size_t end) -> std::optional<size_t> {
		for (size_t index = begin; index < end; ++index) {
			if (gpu_tick >= m_ticks[index]) return index;
		}
		return std::nullopt;
	};
	auto found = search(m_hint, m_ticks.size());
	if (!found) {
		m_master.Refresh();
		gpu_tick = m_master.KnownGpuTick();
		found    = search(m_hint, m_ticks.size());
	}
	if (!found) found = search(0, m_hint);
	if (!found) found = Grow();
	m_ticks[*found] = Busy;
	m_hint          = (*found + 1) % m_ticks.size();
	return {m_buffers[*found], *found};
}

void CommandScheduler::CommandPool::Retire(size_t index, uint64_t tick) {
	EXIT_IF(index >= m_ticks.size() || m_ticks[index] != std::numeric_limits<uint64_t>::max());
	m_ticks[index] = tick;
}

bool CommandScheduler::InDeferredOperation() noexcept {
	return g_deferred_callback_scheduler != nullptr;
}

namespace {
// [diag] KYTY_QUEUE_PROBE=1: do this driver's queues run work side by side? Once, on the idle GPU
// before any guest work. A job is one compute invocation looping for ~30 ms (shaders/
// gpu_queue_probe.comp): it occupies one wave, so two jobs on two queues take the time of one if
// the queues run concurrently and the time of two if their work is taken in turn. Measured for two
// queues of the main family and for the main family beside the compute-only family.
void QueueConcurrencyProbe(GraphicContext& g) {
	static bool done = false;
	if (done) return;
	done = true;
	const char* wanted = std::getenv("KYTY_QUEUE_PROBE");
	if (wanted == nullptr || wanted[0] != '1') return;
	const auto device = g.device;
	const vk::PushConstantRange  push {vk::ShaderStageFlagBits::eCompute, 0, 16u};
	vk::PipelineLayoutCreateInfo layout_info {};
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges    = &push;
	vk::PipelineLayout layout;
	RequireVulkanSuccess(device.createPipelineLayout(&layout_info, nullptr, &layout), "create queue probe layout");
	const auto pipeline = CreateComputePipeline(device, GPU_QUEUE_PROBE_SPV, layout, "create queue probe pipeline");
	// The result buffer, usable from both families.
	const std::array<uint32_t, 2> families {g.queue_family, g.async_family};
	vk::BufferCreateInfo          buffer_info {};
	buffer_info.size  = 256;
	buffer_info.usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;
	if (g.async_queue) {
		buffer_info.sharingMode           = vk::SharingMode::eConcurrent;
		buffer_info.queueFamilyIndexCount = 2;
		buffer_info.pQueueFamilyIndices   = families.data();
	}
	vk::Buffer buffer;
	RequireVulkanSuccess(device.createBuffer(&buffer_info, nullptr, &buffer), "create queue probe buffer");
	const auto requirements = device.getBufferMemoryRequirements(buffer);
	const auto memory_props = g.physical_device.getMemoryProperties();
	uint32_t   memory_type  = UINT32_MAX;
	for (uint32_t i = 0; i < memory_props.memoryTypeCount; ++i) {
		if (((requirements.memoryTypeBits >> i) & 1u) != 0u &&
		    (memory_props.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
			memory_type = i;
			break;
		}
	}
	if (memory_type == UINT32_MAX) return;
	vk::MemoryAllocateFlagsInfo allocate_flags {};
	allocate_flags.flags = vk::MemoryAllocateFlagBits::eDeviceAddress;
	vk::MemoryAllocateInfo allocate {};
	allocate.pNext           = &allocate_flags;
	allocate.allocationSize  = requirements.size;
	allocate.memoryTypeIndex = memory_type;
	vk::DeviceMemory memory;
	RequireVulkanSuccess(device.allocateMemory(&allocate, nullptr, &memory), "allocate queue probe memory");
	RequireVulkanSuccess(device.bindBufferMemory(buffer, memory, 0), "bind queue probe memory");
	vk::BufferDeviceAddressInfo address_info {};
	address_info.buffer = buffer;
	const uint64_t address = device.getBufferAddress(&address_info);

	struct Lane {
		const char*       name;
		vk::Queue         queue;
		uint32_t          family;
		vk::CommandPool   pool;
		vk::CommandBuffer commands;
		vk::Fence         fence;
	};
	std::vector<Lane> lanes;
	lanes.push_back({"queue 0 of the main family", g.queue, g.queue_family, nullptr, nullptr, nullptr});
	if (g.compute_queue) lanes.push_back({"queue 1 of the main family", g.compute_queue, g.queue_family, nullptr, nullptr, nullptr});
	if (g.async_queue) lanes.push_back({"the compute-only family's queue", g.async_queue, g.async_family, nullptr, nullptr, nullptr});
	for (auto& lane: lanes) {
		vk::CommandPoolCreateInfo pool_info {};
		pool_info.queueFamilyIndex = lane.family;
		pool_info.flags            = vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
		RequireVulkanSuccess(device.createCommandPool(&pool_info, nullptr, &lane.pool), "create queue probe pool");
		vk::CommandBufferAllocateInfo allocate_commands {};
		allocate_commands.commandPool        = lane.pool;
		allocate_commands.level              = vk::CommandBufferLevel::ePrimary;
		allocate_commands.commandBufferCount = 1;
		RequireVulkanSuccess(device.allocateCommandBuffers(&allocate_commands, &lane.commands), "allocate queue probe commands");
		vk::FenceCreateInfo fence_info {};
		RequireVulkanSuccess(device.createFence(&fence_info, nullptr, &lane.fence), "create queue probe fence");
	}
	// Runs one job on each of the given lanes at once; milliseconds until all are done.
	const auto run = [&](std::initializer_list<size_t> set, uint32_t iterations) {
		std::vector<vk::Fence> fences;
		uint32_t               slot = 0;
		for (const auto index: set) {
			auto& lane = lanes[index];
			vk::CommandBufferBeginInfo begin {};
			begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
			(void)lane.commands.begin(&begin);
			lane.commands.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
			struct {
				uint64_t result;
				uint32_t iterations, slot;
			} parameters {address, iterations, slot++};
			lane.commands.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(parameters), &parameters);
			lane.commands.dispatch(1, 1, 1);
			(void)lane.commands.end();
			fences.push_back(lane.fence);
		}
		const auto start = std::chrono::steady_clock::now();
		for (const auto index: set) {
			auto&          lane = lanes[index];
			vk::SubmitInfo submit {};
			submit.commandBufferCount = 1;
			submit.pCommandBuffers    = &lane.commands;
			Common::LockGuard lock(g.queue_mutex);
			(void)lane.queue.submit(1, &submit, lane.fence);
		}
		const auto result = device.waitForFences(static_cast<uint32_t>(fences.size()), fences.data(), VK_TRUE, 20'000'000'000ull);
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		(void)device.resetFences(static_cast<uint32_t>(fences.size()), fences.data());
		return result == vk::Result::eSuccess ? ms : -1.0;
	};
	// The loop length for ~30 ms on the first lane (the first runs also wake the GPU up).
	uint32_t iterations = 1u << 18u;
	for (int i = 0; i < 4; ++i) (void)run({0}, iterations);
	while (iterations < (1u << 30u)) {
		const auto ms = run({0}, iterations);
		if (ms < 0.0 || ms >= 25.0) break;
		iterations *= 2u;
	}
	const auto best = [&](std::initializer_list<size_t> set) {
		double value = 1e9;
		for (int i = 0; i < 5; ++i) {
			const auto ms = run(set, iterations);
			if (ms > 0.0) value = std::min(value, ms);
		}
		return value;
	};
	std::fprintf(stderr, "[probe] queue concurrency: one job = one compute invocation looping %u times\n", iterations);
	std::vector<double> alone;
	for (size_t i = 0; i < lanes.size(); ++i) {
		alone.push_back(best({i}));
		std::fprintf(stderr, "[probe]   alone on %s: %.1f ms\n", lanes[i].name, alone.back());
	}
	for (size_t i = 1; i < lanes.size(); ++i) {
		const auto both = best({0, i});
		const auto one  = std::max(alone[0], alone[i]);
		const auto sum  = alone[0] + alone[i];
		std::fprintf(stderr, "[probe]   %s + %s at once: %.1f ms (side by side would be ~%.1f, in turn ~%.1f) -> %s\n",
		             lanes[0].name, lanes[i].name, both, one, sum,
		             both < one * 1.3 ? "CONCURRENT" : both > sum * 0.8 ? "IN TURN" : "in between");
	}
	if (lanes.size() >= 3u) {
		const auto both = best({1, 2});
		std::fprintf(stderr, "[probe]   %s + %s at once: %.1f ms (alone %.1f and %.1f)\n", lanes[1].name, lanes[2].name, both,
		             alone[1], alone[2]);
	}
	std::fflush(stderr);
	for (auto& lane: lanes) {
		device.destroyFence(lane.fence);
		device.destroyCommandPool(lane.pool);
	}
	device.destroyBuffer(buffer);
	device.freeMemory(memory);
	device.destroyPipeline(pipeline);
	device.destroyPipelineLayout(layout);
}
} // namespace

CommandScheduler::CommandScheduler(RenderContext& context, GraphicContext& graphics)
    : m_master(graphics), m_context(context), m_graphics(graphics),
      m_command_pool(graphics, m_master, graphics.queue_family), m_command(*this), m_command1(*this),
      m_priority_thread([this](std::stop_token stop) { PriorityOperationsThread(stop); }) {
	ClockSyncCalibrate(graphics);
	QueueConcurrencyProbe(graphics);
	if (graphics.async_shared) m_async_pool = std::make_unique<CommandPool>(graphics, m_master, graphics.async_family);
}

namespace {
bool AsyncRouteOn() {
	static int64_t checked = 0;
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_asyncqueue_route");
	}
	return on;
}
uint64_t g_diag_lane_switches = 0, g_diag_lane_flushes = 0, g_diag_lane_required = 0, g_diag_async_buffers = 0;
} // namespace

void SetOverlapHostLane(int lane); // shaderResourceBarrier.cpp

void CommandScheduler::EnableRecordingThread() {
	// One recorder and one lane: the stream stands for the one open command buffer.
	EXIT_IF(m_deferred || m_streams || m_reserve || m_async_pool != nullptr);
	// What the renderer's start recorded into a Vulkan buffer of its own goes to the queue first.
	const bool open = !m_command.IsInvalid();
	if (open) Submit();
	m_deferred         = true;
	m_command.m_stream = &m_stream;
	m_recording_thread = std::jthread([this] { RecordingThread(0); });
	if (open) BeginCommand();
}

// Until the recording thread has given every submission handed to it to the queue.
void CommandScheduler::WaitRecorded() {
	if (!m_deferred) return;
	const auto target = m_submit_seq.load(std::memory_order_acquire);
	for (auto done = m_queued_seq.load(std::memory_order_acquire); done < target;
	     done = m_queued_seq.load(std::memory_order_acquire)) {
		m_queued_seq.wait(done, std::memory_order_acquire);
	}
}

// One per recorder (two with a command stream per execution lane): each replays its recorder's stream into Vulkan
// buffers of its own pool.
void CommandScheduler::RecordingThread(uint32_t recorder) {
	auto& pool  = recorder != 0u ? *m_stream_pool : m_command_pool;
	auto& queue = recorder != 0u ? m_chunk_queue1 : m_chunk_queue;
	vk::CommandBuffer buffer       = nullptr;
	size_t            buffer_index = 0;
	const auto        acquire      = [&pool, &buffer, &buffer_index] {
		if (buffer == nullptr) {
			std::tie(buffer, buffer_index) = pool.CommitDeferred();
			vk::CommandBufferBeginInfo begin_info {};
			begin_info.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
			EXIT_NOT_IMPLEMENTED(buffer.begin(&begin_info) != vk::Result::eSuccess);
		}
		return buffer;
	};
	for (;;) {
		auto chunk = queue.Pop();
		if (chunk == nullptr) break;
		CommandStream::Replay(*chunk, acquire, [&](const CommandStream::Entry& entry) {
			EXIT_IF(entry.kind != CommandStream::RecordKind::Submit);
			SubmitRecorded(recorder, buffer, buffer_index, *static_cast<const RecordedSubmit*>(entry.Payload()));
		});
		queue.Recycle(std::move(chunk));
	}
	// A scheduler only stops after its last submission.
	EXIT_IF(buffer != nullptr);
}

void CommandScheduler::SubmitRecorded(uint32_t recorder, vk::CommandBuffer& buffer, size_t buffer_index,
                                      const RecordedSubmit& recorded) {
	// Two streams: the queue gets the submissions in the order they were made (the scheduler makes them in the
	// order the GPU has to run them), whichever recording thread reaches its record first.
	for (auto done = m_queued_seq.load(std::memory_order_acquire); done + 1u != recorded.seq;
	     done = m_queued_seq.load(std::memory_order_acquire)) {
		m_queued_seq.wait(done, std::memory_order_acquire);
	}
	// (A reserved tick that nothing was recorded with is signalled without ending the buffer being replayed.)
	const bool with_buffer = buffer != nullptr && !recorded.signal_only;
	if (with_buffer) {
		EXIT_NOT_IMPLEMENTED(buffer.end() != vk::Result::eSuccess);
	}
	// A submission without commands still signals its tick.
	auto                            submit = recorded.info;
	vk::TimelineSemaphoreSubmitInfo timeline_info {};
	timeline_info.waitSemaphoreValueCount   = submit.num_wait_semaphores;
	timeline_info.pWaitSemaphoreValues      = submit.wait_ticks.data();
	timeline_info.signalSemaphoreValueCount = submit.num_signal_semaphores;
	timeline_info.pSignalSemaphoreValues    = submit.signal_ticks.data();
	vk::SubmitInfo submit_info {};
	submit_info.pNext                = &timeline_info;
	submit_info.waitSemaphoreCount   = submit.num_wait_semaphores;
	submit_info.pWaitSemaphores      = submit.wait_semaphores.data();
	submit_info.pWaitDstStageMask    = submit.wait_stages.data();
	submit_info.commandBufferCount   = with_buffer ? 1u : 0u;
	submit_info.pCommandBuffers      = with_buffer ? &buffer : nullptr;
	submit_info.signalSemaphoreCount = submit.num_signal_semaphores;
	submit_info.pSignalSemaphores    = submit.signal_semaphores.data();
	vk::Result result;
	{
		Common::LockGuard lock(m_graphics.queue_mutex);
		result = m_graphics.queue.submit(1, &submit_info, nullptr);
	}
	if (result != vk::Result::eSuccess) {
		if (result == vk::Result::eErrorDeviceLost) {
			DiagMeshCountersOnDeviceLost();
			DiagReportDeviceFault(m_graphics);
		}
		EXIT("vkQueueSubmit (recording thread) failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), recorded.tick);
	}
	if (with_buffer) {
		(recorder != 0u ? *m_stream_pool : m_command_pool).Retire(buffer_index, recorded.tick);
		buffer = nullptr;
	}
	m_queued_seq.store(recorded.seq, std::memory_order_release);
	m_queued_seq.notify_all();
}

// Begins the caller's command buffer (m_buffer already set) for the open lane.
void CommandScheduler::BeginOpenBuffer() {
	if (Cmd().m_stream == nullptr) {
		vk::CommandBufferBeginInfo begin {};
		begin.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
		EXIT_NOT_IMPLEMENTED(Cmd().m_buffer.begin(&begin) != vk::Result::eSuccess);
	}
	Cmd().m_recorded = false;
	DiagFrameBegin(m_graphics, &Cmd(), Cmd().Recorder());
	// The dynamic state describes the graphics recorder's buffer.
	if (!OnStream1()) m_dynamic_state.Invalidate();
	if (g_is_gpu_thread && m_async_pool) {
		SetOverlapHostLane(m_open_async ? 1 : 0);
		g_open_buffer_async = m_open_async;
	}
}

// The open command buffer changes its lane. What is recorded is submitted first (callers are at points
// where that is safe: nothing of the next piece of work is bound or recorded yet); an unrecorded
// buffer is ended and left to its pool.
void CommandScheduler::SelectLane(bool async) {
	if (!m_async_pool || async == m_open_async || Cmd().IsInvalid()) return;
	if (Cmd().Recorded() || HostRead() || ComputeBatchPending()) {
		g_diag_lane_flushes++;
		Flush();
	}
	Cmd().EndRendering();
	(void)Cmd().m_buffer.end();
	m_open_async       = async;
	m_async_armed      = false;
	Cmd().m_buffer = (async ? *m_async_pool : m_command_pool).Commit();
	BeginOpenBuffer();
	g_diag_lane_switches++;
}

void CommandScheduler::SelectDispatchLane(bool safe) {
	if (!m_async_pool || !g_is_gpu_thread) return;
	const bool async = safe && AsyncRouteOn() && DiagCurrentGuestQueue() > 0;
	SelectLane(async);
	m_async_armed = async;
	static auto last = std::chrono::steady_clock::now();
	if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] compute lane 2s: %llu buffers on the compute-only queue; %llu lane changes, %llu of them "
		             "after submitting what was recorded; %llu times a recorder needed the main queue\n",
		             static_cast<unsigned long long>(g_diag_async_buffers), static_cast<unsigned long long>(g_diag_lane_switches),
		             static_cast<unsigned long long>(g_diag_lane_flushes), static_cast<unsigned long long>(g_diag_lane_required));
		g_diag_async_buffers = g_diag_lane_switches = g_diag_lane_flushes = g_diag_lane_required = 0;
		last = now;
	}
}

// The first recorder of the open buffer. If no dispatch chose the compute lane for this buffer, it
// records for the main family: draws, image work, anything not known to suit a compute-only queue.
void CommandScheduler::OnFirstUse() {
	if (m_open_async && !m_async_armed && g_is_gpu_thread) SelectLane(false);
	if (m_reserve && g_is_gpu_thread) {
		// Reserved ticks, first policy: what the other recorder recorded goes to the GPU before what
		// this buffer is about to hold. (If the caller's own tick is the older one, Submit signals it
		// first and the caller reserves a newer one below.)
		if (!OverlapPolicy()) SubmitOtherRecorder();
		(void)CurrentTick();
	}
}

// Something that a compute-only queue cannot take (a render pass, an image transition) is about to
// be recorded.
void CommandScheduler::RequireMainLane() {
	if (!m_open_async || !g_is_gpu_thread) return;
	g_diag_lane_required++;
	SelectLane(false);
}

CommandScheduler::~CommandScheduler() {
	Shutdown();
}

void CommandScheduler::Shutdown() {
	{
		std::unique_lock lock(m_operation_mutex);
		if (m_operation_state == OperationState::Closed) {
			return;
		}
		if (g_deferred_callback_scheduler == this) {
			EXIT_IF(m_operation_state == OperationState::Open);
			// A priority callback cannot join its own runner, while a normal callback can be
			// executing inside the shutdown owner's final PopPendingOperations. The owning
			// thread will finish shutdown after this callback returns.
			return;
		}
		if (m_operation_state == OperationState::Draining) {
			m_operation_available.wait(
			    lock, [this] { return m_operation_state == OperationState::Closed; });
			return;
		}
		m_operation_state = OperationState::Draining;
	}
	if (m_reserve) {
		for (uint32_t recorder = 0; recorder < 2u; ++recorder) {
			if (m_reserved[recorder] != 0u) SignalReserved(recorder);
		}
	}
	if (!Cmd().IsInvalid()) {
		Submit();
	}
	m_master.Wait(m_master.CurrentTick() - 1);
	if (m_recording_thread.joinable()) {
		// Every recorded submission has completed.
		m_chunk_queue.Stop();
		m_recording_thread.join();
	}
	if (m_recording_thread1.joinable()) {
		m_chunk_queue1.Stop();
		m_recording_thread1.join();
	}
	PopPendingOperations();
	DrainPriorityOperations();
	m_priority_thread.request_stop();
	m_operation_available.notify_all();
	if (m_priority_thread.joinable()) {
		m_priority_thread.join();
	}
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(!m_pending_operations.empty() || !m_priority_operations.empty() ||
		        m_priority_active_tick != 0);
		m_operation_state = OperationState::Closed;
	}
	m_operation_available.notify_all();
}

void CommandScheduler::Begin(HW::Context& registers, HW::UserConfig& user_config,
                             HW::Shader& shaders) {
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(m_operation_state != OperationState::Open);
	}
	Cmd().Bind(registers, user_config, shaders);

	if (Cmd().IsInvalid()) {
		BeginNext();
	}
}

void CommandScheduler::Flush() {
	SubmitInfo submit;
	Flush(submit);
}

void CommandScheduler::Flush(SubmitInfo& submit) {
	Submit(submit);
	BeginNext();
}

void CommandScheduler::Finish() {
	CheckActive();
	if (!Cmd().IsInvalid()) {
		Submit();
	}
	if (m_reserve && g_is_gpu_thread) {
		// Everything given a tick so far, the other recorder's open buffer included.
		SubmitOtherRecorder();
		m_master.Wait(m_master.CurrentTick() - 1);
	} else {
		m_master.Wait(CurrentTick() - 1);
	}
	BeginNext();
	PopPendingOperations();
}

void CommandScheduler::Wait(uint64_t tick) {
	if (m_reserve && g_is_gpu_thread) {
		// Reserved ticks: "tick is done" means every buffer up to it. An open buffer with a tick that
		// old is submitted first, the older of the two first (Submit sees to that).
		// A tick not given out yet is the next one: the caller's buffer takes it, as "the open buffer's
		// tick" always meant.
		if (tick >= m_master.CurrentTick()) (void)CurrentTick();
		EXIT_IF(tick >= m_master.CurrentTick());
		const auto me   = Recorder();
		const bool mine = m_first[me] != 0u && m_first[me] <= tick;
		if (mine) {
			CheckActive();
			Submit();
		}
		if (const auto theirs = m_first[1u - me]; theirs != 0u && theirs <= tick) SubmitOtherRecorder();
		m_master.Wait(tick);
		if (mine) BeginNext();
		return;
	}
	EXIT_IF(tick > CurrentTick());
	if (tick == CurrentTick()) {
		CheckActive();
		// A stream-buffer wrap can wait while a draw is being prepared through a reference to
		// Current(). The wrapper stays stable while its pooled Vulkan buffer is retired. Deferred
		// resources are released only at the next GPU operation boundary.
		const auto submitted_tick = Submit();
		EXIT_IF(submitted_tick != tick);
		m_master.Wait(tick);
		BeginNext();
	} else {
		m_master.Wait(tick);
	}
}

bool CommandScheduler::SubmitForHandOver(uint64_t tick) {
	// (Two execution lanes: also without the conflict order. The caller's buffer is submitted here, and the other
	// lane's before the caller records again - CurrentTick - so the two buffers never both hold work.)
	if (!m_reserve || !g_is_gpu_thread || !(OverlapPolicy() || GpuExecStreams())) return false;
	if (tick >= m_master.CurrentTick()) (void)CurrentTick();
	EXIT_IF(tick >= m_master.CurrentTick());
	const auto me = Recorder();
	if (m_first[me] != 0u && m_first[me] <= tick) {
		CheckActive();
		Submit();
		BeginNext();
	}
	if (const auto theirs = m_first[1u - me]; theirs != 0u && theirs <= tick) SubmitOtherRecorder();
	return !Cmd().IsInvalid() && !Cmd().Recorded();
}

void CommandScheduler::WaitPaused(uint64_t tick) {
	if (!m_reserve || !g_is_gpu_thread || !OverlapPolicy()) {
		Wait(tick);
		return;
	}
	// As Wait: every open buffer up to the tick is submitted first.
	if (tick >= m_master.CurrentTick()) (void)CurrentTick();
	EXIT_IF(tick >= m_master.CurrentTick());
	const auto me = Recorder();
	if (m_first[me] != 0u && m_first[me] <= tick) {
		CheckActive();
		Submit();
		BeginNext();
	}
	if (const auto theirs = m_first[1u - me]; theirs != 0u && theirs <= tick) SubmitOtherRecorder();
	if (IsFree(tick)) return;
	// Only with nothing recorded in the caller's buffer: the other thread may submit it meanwhile.
	if (Cmd().IsInvalid() || Cmd().Recorded()) {
		m_master.Wait(tick);
		return;
	}
	const auto depth = ReleaseContextLocks(m_context);
	if (RendererPauseRelease()) {
		SplitMark(g_gpu_thread_role, 2u);
		m_master.Wait(tick);
		RendererPauseAcquire();
	} else {
		m_master.Wait(tick);
	}
	RestoreContextLocks(m_context, depth);
}

void CommandScheduler::PopPendingOperations() {
	for (;;) {
		PendingOperation operation;
		{
			std::lock_guard lock(m_operation_mutex);
			if (m_pending_operations.empty() || !IsFree(m_pending_operations.front().tick)) {
				return;
			}
			operation = std::move(m_pending_operations.front());
			m_pending_operations.pop_front();
		}
		WaitPriorityOperations(operation.tick);
		RunOperation(std::move(operation.callback));
	}
}

void CommandScheduler::DeferOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(std::move(operation), false);
}

void CommandScheduler::DeferPriorityOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(std::move(operation), true);
}

// Empty submissions (off: file C:/Dev/kyty_skipempty_off). Over a third of the guest's submissions
// record nothing on the host: a lone label write on the compute queue, state packets, a wait. Their
// command buffers were submitted all the same, ~80 of ~215 per frame in Wolverine's gameplay. Such
// a buffer is now left open instead; its label follows the previous buffer's tick, which is the
// work in front of it. Same-session A/B 2026-12-20: gameplay 11.25 / 11.24 fps off, 12.66 / 11.67
// on; title 17.3 / 17.4 off, 17.6 / 17.9 on; 0 errors, picture unchanged.
static bool SkipEmptyOn() {
	static int64_t checked = 0;
	static bool    on      = true;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = !std::filesystem::exists("C:/Dev/kyty_skipempty_off");
	}
	return on;
}

static uint64_t g_diag_flush_skipped = 0, g_diag_flush_done = 0, g_diag_label_early = 0, g_diag_label_at_tick = 0;

// Nothing in the open command buffer: no recorder took its handle, no barrier is owed to it.
bool CommandScheduler::NothingRecorded() const {
	return !Cmd().IsInvalid() && !Cmd().Recorded() && !HostRead() && !ComputeBatchPending();
}

void CommandScheduler::DeferLabelOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(std::move(operation), true, true);
}

bool CommandScheduler::FlushIfRecorded() {
	if (m_reserve && g_is_gpu_thread && SkipEmptyOn() && NothingRecorded()) {
		// Reserved ticks: nothing recorded. A tick reserved meanwhile (resources stamped with it, an
		// operation waiting for it) is signalled; the buffer stays open.
		bool waited_for = false;
		{
			std::lock_guard lock(m_operation_mutex);
			waited_for = OpsAtTick();
		}
		// An operation queued for "the open buffer's tick" by a thread that reserves none waits for the
		// next tick: it is this buffer's.
		if (waited_for && m_reserved[Recorder()] == 0u) (void)CurrentTick();
		if (m_reserved[Recorder()] != 0u) SignalReserved(Recorder());
		g_diag_flush_skipped++;
		return false;
	}
	if (g_is_gpu_thread && SkipEmptyOn() && NothingRecorded()) {
		bool waited_for = false;
		{
			std::lock_guard lock(m_operation_mutex);
			waited_for = OpsAtTick();
		}
		if (!waited_for) {
			g_diag_flush_skipped++;
			return false;
		}
	}
	g_diag_flush_done++;
	Flush();
	return true;
}

void DiagEmptyFlushes() {
	static auto last = std::chrono::steady_clock::now();
	const auto  now  = std::chrono::steady_clock::now();
	if (now - last < std::chrono::seconds(2)) return;
	last = now;
	std::fprintf(stderr, "[diag] end-of-submission flushes 2s: %llu submitted, %llu skipped (nothing recorded); labels: %llu "
	             "follow the previous buffer, %llu the open one\n",
	             static_cast<unsigned long long>(g_diag_flush_done), static_cast<unsigned long long>(g_diag_flush_skipped),
	             static_cast<unsigned long long>(g_diag_label_early), static_cast<unsigned long long>(g_diag_label_at_tick));
	g_diag_flush_done = g_diag_flush_skipped = g_diag_label_early = g_diag_label_at_tick = 0;
}

void CommandScheduler::QueueOperation(Common::UniqueFunction<void>&& operation, bool priority, bool label) {
	CheckActive();
	EXIT_IF(!operation);
	// A label waits for the work recorded before it. While the open buffer holds nothing and no
	// earlier operation waits for its tick (the queues stay in tick order), that is the previous
	// buffer's tick, already submitted.
	const bool nothing_recorded =
	    label && g_is_gpu_thread && SkipEmptyOn() && m_master.CurrentTick() > 1u && NothingRecorded();
	const bool reserve = m_reserve && g_is_gpu_thread;
	std::unique_lock lock(m_operation_mutex);
	if (m_operation_state == OperationState::Open) {
		auto&      queue = priority ? m_priority_operations : m_pending_operations;
		const bool early = nothing_recorded && !OpsAtTick();
		if (label) (early ? g_diag_label_early : g_diag_label_at_tick)++;
		if (!early) OpsAtTick() = true;
		if (reserve) {
			// Two recorders queue with ticks that are not in queueing order: keep the queue in tick order,
			// or one queue's labels would wait behind the other's later tick.
			// An early label waits for the submitted work. Of the other recorder that is everything before
			// the oldest tick an open buffer holds (waiting for an open buffer's tick could wait for a
			// thread that waits for this label). Of the label's OWN queue it is everything it submitted,
			// whatever the other recorder still has open: with both buffers open the other's oldest tick
			// can be older than that, and a label released by it alone would tell the game that work is
			// done which the GPU has not run yet (the game then reuses memory that work still reads).
			uint64_t tick = 0;
			if (early) {
				tick = m_master.CurrentTick() - 1u;
				for (const auto first: m_first) {
					if (first != 0u) tick = std::min(tick, first - 1u);
				}
				if (const auto own = m_last_submitted[Recorder()]; own > tick) {
					g_diag_label_too_early.fetch_add(1, std::memory_order_relaxed);
					tick = own;
				}
			} else {
				tick = CurrentTick(); // reserves the caller's tick
			}
			auto at = queue.end();
			while (at != queue.begin() && std::prev(at)->tick > tick) --at;
			queue.insert(at, PendingOperation {std::move(operation), tick});
		} else {
			queue.push_back({std::move(operation), early ? CurrentTick() - 1u : CurrentTick()});
		}
		lock.unlock();
		if (priority) {
			m_operation_available.notify_one();
		}
		return;
	}
	if (g_deferred_callback_scheduler != this) {
		m_operation_available.wait(lock,
		                           [this] { return m_operation_state == OperationState::Closed; });
	}
	lock.unlock();
	operation();
}

bool CommandScheduler::HasPendingPriorityOperations() {
	std::lock_guard lock(m_operation_mutex);
	return !m_priority_operations.empty() || m_priority_active_tick != 0;
}

void CommandScheduler::PriorityOperationsThread(std::stop_token stop) {
	uint64_t overdue = 0; // the front tick the last wait ended without
	while (!stop.stop_requested()) {
		PendingOperation operation;
		uint64_t         waited_tick = 0;
		{
			std::unique_lock lock(m_operation_mutex);
			m_operation_available.wait(lock, [this, &stop] {
				return stop.stop_requested() || !m_priority_operations.empty();
			});
			if (stop.stop_requested()) {
				return;
			}
			// Reserved ticks (thread split): the front operation's tick can be one that a recorder's OPEN buffer
			// holds, and an operation with an older tick can be queued in front of it afterwards (an early
			// label of the other queue takes the tick before the oldest open one). Taken out and waited for,
			// the front one would hold up those older, runnable ones - and a thread that waits for them while
			// it holds the renderer then waits for ever, because only the other thread submits that buffer
			// (seen with the compute thread handing over between packets: no tick for 20 s, 57 operations
			// queued for the tick before the open one). So here the front operation stays queued until its
			// tick is done, and the wait for it is short enough to see a new front.
			if (m_reserve) {
				waited_tick = m_priority_operations.front().tick;
				if (overdue != 0u && waited_tick < overdue) g_diag_runner_looked_again.fetch_add(1, std::memory_order_relaxed);
				overdue = 0u;
				if (m_master.IsFree(waited_tick)) waited_tick = 0;
			}
			if (waited_tick == 0u) {
				operation = std::move(m_priority_operations.front());
				m_priority_operations.pop_front();
				m_priority_active_tick = operation.tick;
			}
		}
		if (waited_tick != 0u) {
			overdue = m_master.WaitFor(waited_tick, 500'000u) ? 0u : waited_tick;
			continue;
		}
		m_master.Wait(operation.tick);
		if (!stop.stop_requested()) {
			RunOperation(std::move(operation.callback));
		}
		{
			std::lock_guard lock(m_operation_mutex);
			m_priority_active_tick = 0;
		}
		m_operation_available.notify_all();
	}
}

void CommandScheduler::DrainPriorityOperations() {
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(
	    lock, [this] { return m_priority_operations.empty() && m_priority_active_tick == 0; });
}

void CommandScheduler::WaitPriorityOperations(uint64_t tick) {
	EXIT_IF(g_deferred_callback_scheduler == this);
	if (m_reserve && g_is_gpu_thread && tick < m_master.CurrentTick()) {
		// Reserved ticks: an operation up to `tick` runs once every buffer up to it is done, so an open
		// buffer with a tick that old is submitted first (as in Wait), or the runner would wait for it.
		const auto me = Recorder();
		if (m_first[me] != 0u && m_first[me] <= tick) {
			CheckActive();
			Submit();
			BeginNext();
		}
		if (const auto theirs = m_first[1u - me]; theirs != 0u && theirs <= tick) SubmitOtherRecorder();
	}
	WaitPriorityOperationsRaw(tick);
}

void CommandScheduler::WaitPriorityOperationsRaw(uint64_t tick) {
	// [diag] For the stall report: a guest queue thread that waits here with the renderer in its hands.
	const bool mark = m_reserve && g_is_gpu_thread && !RendererPaused();
	if (mark) SplitMark(g_gpu_thread_role, 6u);
	{
		std::unique_lock lock(m_operation_mutex);
		m_operation_available.wait(lock, [this, tick] {
			const bool active_before_or_at =
			    m_priority_active_tick != 0 && m_priority_active_tick <= tick;
			const bool queued_before_or_at =
			    !m_priority_operations.empty() && m_priority_operations.front().tick <= tick;
			return !active_before_or_at && !queued_before_or_at;
		});
	}
	if (mark) SplitMark(g_gpu_thread_role, 0u);
}

void CommandScheduler::RunOperation(Common::UniqueFunction<void>&& operation) {
	auto* previous                = g_deferred_callback_scheduler;
	g_deferred_callback_scheduler = this;
	operation();
	g_deferred_callback_scheduler = previous;
}

bool CommandScheduler::IsFree(uint64_t tick) {
	if (m_master.IsFree(tick)) {
		return true;
	}
	m_master.Refresh();
	return m_master.IsFree(tick);
}

void CommandScheduler::CheckActive() const {
	EXIT_IF(!Active());
}

CommandBuffer& CommandScheduler::Current() {
	EXIT_IF(Cmd().IsInvalid());
	return Cmd();
}

CommandBuffer& CommandScheduler::BeginCommand() {
	EXIT_IF(!Cmd().IsInvalid());
	// The next buffer starts on the lane of the last one; a dispatch or the first recorder changes it.
	m_async_armed      = false;
	if (Cmd().m_stream != nullptr) {
		Cmd().m_open = true; // the recording thread takes the Vulkan buffer when the first command arrives
	} else {
		Cmd().m_buffer = (OnStream1() ? *m_stream_pool : m_open_async && m_async_pool ? *m_async_pool : m_command_pool).Commit();
	}
	{
		std::lock_guard lock(m_operation_mutex);
		OpsAtTick() = false;
	}
	BeginOpenBuffer();
	if (g_is_gpu_thread) CommandBufferBegin(m_master.CurrentTick());
	return Cmd();
}

namespace {
constexpr uint32_t BreadcrumbSlots = 1u << 14u;
struct Breadcrumb {
	uint32_t id = 0, kind = 0;
	uint64_t a = 0, b = 0;
	uint32_t x = 0, y = 0, z = 0;
};
VkBuffer                g_breadcrumb_buffer = VK_NULL_HANDLE;
VmaAllocation           g_breadcrumb_allocation = nullptr;
volatile uint32_t*      g_breadcrumb_marks = nullptr; // per slot: started id, finished id
std::vector<Breadcrumb> g_breadcrumbs;
uint32_t                g_breadcrumb_next = 0;
} // namespace

void DiagBreadcrumbInit(GraphicContext& graphics) {
	const char* value = std::getenv("KYTY_BREADCRUMBS");
	if (value == nullptr || value[0] != '1') return;
	if (!graphics.buffer_marker_enabled) {
		std::fprintf(stderr, "[diag] breadcrumbs: VK_AMD_buffer_marker unavailable\n");
		return;
	}
	VkBufferCreateInfo info {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	info.size  = uint64_t {BreadcrumbSlots} * 8u;
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo allocation {};
	allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	allocation.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
	allocation.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	VmaAllocationInfo result {};
	if (vmaCreateBuffer(graphics.allocator, &info, &allocation, &g_breadcrumb_buffer, &g_breadcrumb_allocation,
	                    &result) != VK_SUCCESS) {
		std::fprintf(stderr, "[diag] breadcrumbs: buffer creation failed\n");
		return;
	}
	g_breadcrumb_marks = static_cast<volatile uint32_t*>(result.pMappedData);
	std::memset(const_cast<uint32_t*>(g_breadcrumb_marks), 0, static_cast<size_t>(info.size));
	g_breadcrumbs.resize(BreadcrumbSlots);
	std::fprintf(stderr, "[diag] breadcrumbs: on (%u slots)\n", BreadcrumbSlots);
}

uint32_t DiagBreadcrumbBegin(CommandRecorder buffer, uint32_t kind, uint64_t a, uint64_t b, uint32_t x, uint32_t y,
                             uint32_t z) {
	if (g_breadcrumb_marks == nullptr) return 0;
	if (++g_breadcrumb_next == 0u) ++g_breadcrumb_next;
	const auto id   = g_breadcrumb_next;
	const auto slot = id & (BreadcrumbSlots - 1u);
	g_breadcrumbs[slot] = {id, kind, a, b, x, y, z};
	buffer.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eTopOfPipe, vk::Buffer(g_breadcrumb_buffer), slot * 8u, id);
	return id;
}

void DiagBreadcrumbEnd(CommandRecorder buffer, uint32_t id) {
	if (g_breadcrumb_marks == nullptr || id == 0u) return;
	const auto slot = id & (BreadcrumbSlots - 1u);
	buffer.writeBufferMarkerAMD(vk::PipelineStageFlagBits::eBottomOfPipe, vk::Buffer(g_breadcrumb_buffer),
	                            slot * 8u + 4u, id);
}

void DiagBreadcrumbReport() {
	if (g_breadcrumb_marks == nullptr) return;
	static const char* const kinds[] = {"?", "dispatch", "dispatch-indirect", "draw", "draw-indirect", "mesh", "task"};
	uint32_t newest_started = 0, newest_finished = 0;
	std::vector<const Breadcrumb*> open;
	for (uint32_t slot = 0; slot < BreadcrumbSlots; ++slot) {
		const auto& crumb    = g_breadcrumbs[slot];
		const auto  started  = g_breadcrumb_marks[slot * 2u];
		const auto  finished = g_breadcrumb_marks[slot * 2u + 1u];
		if (crumb.id == 0u || started != crumb.id) continue;
		newest_started = std::max(newest_started, started);
		if (finished == crumb.id) {
			newest_finished = std::max(newest_finished, finished);
		} else {
			open.push_back(&crumb);
		}
	}
	std::sort(open.begin(), open.end(), [](const auto* l, const auto* r) { return l->id < r->id; });
	std::fprintf(stderr, "[diag] breadcrumbs: recorded up to %u, GPU started up to %u, finished up to %u; %zu started "
	                     "and not finished:\n",
	             g_breadcrumb_next, newest_started, newest_finished, open.size());
	for (size_t i = 0; i < open.size() && i < 24u; ++i) {
		const auto& c = *open[i];
		std::fprintf(stderr, "[diag]   #%u %s 0x%016llx 0x%016llx (%u, %u, %u)\n", c.id, kinds[c.kind < 7u ? c.kind : 0u],
		             static_cast<unsigned long long>(c.a), static_cast<unsigned long long>(c.b), c.x, c.y, c.z);
	}
	DiagWindowDropsAtLoss();
	std::fflush(stderr);
}

// [diag] VK_EXT_device_fault report after a device loss.
void DiagReportDeviceFault(GraphicContext& graphics) {
	if (!graphics.device_fault_enabled) {
		DiagBreadcrumbReport();
		std::fprintf(stderr, "[diag] device fault: extension unavailable\n");
		return;
	}
	const auto get = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(graphics.device.getProcAddr("vkGetDeviceFaultInfoEXT"));
	if (get == nullptr) return;
	VkDeviceFaultCountsEXT counts {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
	if (get(static_cast<VkDevice>(graphics.device), &counts, nullptr) != VK_SUCCESS && counts.addressInfoCount == 0u &&
	    counts.vendorInfoCount == 0u) {
		DiagBreadcrumbReport();
		std::fprintf(stderr, "[diag] device fault: no information\n");
		return;
	}
	std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
	std::vector<VkDeviceFaultVendorInfoEXT>  vendors(counts.vendorInfoCount);
	counts.vendorBinarySize = 0;
	VkDeviceFaultInfoEXT info {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
	info.pAddressInfos = addresses.data();
	info.pVendorInfos  = vendors.data();
	const auto result  = get(static_cast<VkDevice>(graphics.device), &counts, &info);
	DiagBreadcrumbReport();
	std::fprintf(stderr, "[diag] device fault (%d): %s; %u addresses, %u vendor entries\n", static_cast<int>(result),
	             info.description, counts.addressInfoCount, counts.vendorInfoCount);
	for (const auto& a: addresses) {
		std::fprintf(stderr, "[diag]   address type %d: 0x%016llx precision 0x%llx\n", static_cast<int>(a.addressType),
		             static_cast<unsigned long long>(a.reportedAddress), static_cast<unsigned long long>(a.addressPrecision));
	}
	for (const auto& v: vendors) {
		std::fprintf(stderr, "[diag]   vendor: %s code 0x%llx data 0x%llx\n", v.description,
		             static_cast<unsigned long long>(v.vendorFaultCode), static_cast<unsigned long long>(v.vendorFaultData));
	}
	std::fflush(stderr);
}

// [diag] The last submissions: tick, queue, whether it waits for the tick before it, and its
// numbers of wait and signal semaphores. Printed when a wait for the GPU gets stuck.
struct DiagSubmit {
	uint64_t tick = 0;
	bool     compute = false, cross = false;
	uint32_t waits = 0, signals = 0;
};
static std::array<DiagSubmit, 48> g_diag_submits {};
void DiagDumpSubmits() {
	std::array<DiagSubmit, 48> sorted = g_diag_submits;
	std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.tick < b.tick; });
	std::fprintf(stderr, "[diag] last submissions (tick, M main / C compute queue, x waits for the tick before, waits, "
	             "signals):");
	for (const auto& s: sorted)
		if (s.tick != 0u)
			std::fprintf(stderr, " %llu%s%s/%uw%us", static_cast<unsigned long long>(s.tick), s.compute ? "C" : "M",
			             s.cross ? "x" : "", s.waits, s.signals);
	std::fprintf(stderr, "\n");
}

// [diag] The buffer DiagFrameEnd just closed gets its host tick and submission time.
// [diag] The overlap category of the buffer that just got its tick (OverlapSizing ran after it).
static void DiagFrameNoteCategory(const char* category) {
	if (!DiagFrameOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr || g_frame->noted_slot < 0) return;
	g_frame->category[static_cast<uint32_t>(g_frame->noted_slot)] = category;
	g_frame->noted_slot                                           = -1;
}
static void DiagFrameNoteTick(uint64_t tick, const MasterSemaphore& master) {
	if (!DiagFrameOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr || g_frame->last_slot < 0) return;
	const auto slot             = static_cast<uint32_t>(g_frame->last_slot);
	g_frame->tick[slot]         = tick;
	g_frame->master[slot]       = &master;
	g_frame->submit_host[slot]  = Sync::ReadHostReferenceClock();
	g_frame->category[slot]     = nullptr;
	g_frame->noted_slot         = static_cast<int>(slot);
	g_frame->diag_ticks_noted++;
	g_frame->last_slot          = -1;
}
// [diag] A wait of the GPU thread for a host tick, on the host clock (MasterSemaphore::Wait).
uint64_t DiagHostClock() {
	return Sync::ReadHostReferenceClock();
}
void DiagNoteTickWait(uint64_t tick, uint64_t begin, uint64_t end) {
	if (!g_is_gpu_thread || !DiagFrameOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr) return;
	if (g_frame->trace != nullptr)
		std::fprintf(g_frame->trace, "W %llu %llu %llu %s\n", static_cast<unsigned long long>(tick),
		             static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end),
		             t_diag_wait_kind != nullptr && t_diag_wait_kind[0] != 0 ? t_diag_wait_kind : "other");
	if (g_frame->waits.size() > 8192u) return;
	g_frame->waits.push_back({tick, begin, end});
}
// [diag] "I begin end signal enqueue": an idle gap of the execution thread that ends now, the last label or
// interrupt that reached the guest and the enqueue of the submission that ended it (host clock, 10 ns units).
void DiagTraceIdleGap(uint64_t gap_ns, uint64_t signal_ago_ns, uint64_t enqueue_ago_ns) {
	if (!DiagFrameOn()) return;
	std::lock_guard lock(g_frame_mutex);
	if (g_frame == nullptr || g_frame->trace == nullptr) return;
	const auto now = Sync::ReadHostReferenceClock();
	std::fprintf(g_frame->trace, "I %llu %llu %llu %llu\n", static_cast<unsigned long long>(now - gap_ns / 10u),
	             static_cast<unsigned long long>(now), static_cast<unsigned long long>(now - signal_ago_ns / 10u),
	             static_cast<unsigned long long>(now - enqueue_ago_ns / 10u));
}
void DiagSetWaitKind(const char* kind) {
	t_diag_wait_kind = kind;
}

uint64_t CommandScheduler::Submit(SubmitInfo submit) {
	EXIT_IF(Cmd().IsInvalid());
	if (m_reserve && g_is_gpu_thread) {
		// By the NEWEST tick of the caller's buffer: whatever waits for it must not find an older tick
		// of the other recorder still unsubmitted.
		OlderOtherFirst(CurrentTick());
	}
	const RecorderSubmitting submitting;
	// A batch of compute dispatches ends with its command buffer.
	if (ComputeBatchPending()) {
		Cmd().EndRendering();
		ComputeBatchClose(Cmd().Recorder());
	}

	if (HostRead()) {
		HostRead() = false;
		Cmd().EndRendering();
		const CommandBufferPlainScope plain_scope; // a closing barrier is not other work
		vk::MemoryBarrier barrier {};
		barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eMemoryWrite;
		barrier.dstAccessMask = vk::AccessFlagBits::eHostRead;
		Cmd().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eHost,
		                                   {}, 1, &barrier, 0, nullptr, 0, nullptr);
	}
	DiagFrameEnd(&Cmd(), Cmd().Recorder());
	Cmd().End();
	if (Cmd().m_stream != nullptr) {
		// Recording thread: the tick is given here, in submission order; the thread ends the Vulkan
		// buffer it replayed the stream into and submits it with this record. Waiting for the tick waits
		// for that too: the timeline only reaches it after the submission.
		uint64_t tick = 0;
		if (m_reserve) {
			// A lane per recorder (as below without a recording thread): the tick the buffer reserved.
			const auto recorder = Recorder();
			tick                = g_is_gpu_thread ? std::exchange(m_reserved[recorder], 0u) : 0u;
			if (g_is_gpu_thread) m_first[recorder] = 0u;
			if (tick == 0u) {
				EXIT_IF(m_reserved[0] != 0u);
				tick = m_master.BeginSubmit(static_cast<int>(recorder));
			}
			submit.AddSignal(m_master.Handle(static_cast<int>(recorder)), tick);
			m_last_submitted[recorder] = std::max(m_last_submitted[recorder], tick);
		} else {
			tick = m_master.NextTick();
			submit.AddSignal(m_master.Handle(), tick);
		}
		if (g_is_gpu_thread) {
			DiagFrameNoteTick(tick, m_master);
			m_master.Refresh();
			DiagQueue2Sizing(tick, m_master.KnownGpuTick());
			OverlapSizing(tick, m_master.KnownGpuTick());
			DiagFrameNoteCategory(OverlapLastCategory());
		}
		auto& stream          = *Cmd().m_stream;
		auto* recorded        = stream.RecordSpecial<RecordedSubmit>(CommandStream::RecordKind::Submit);
		recorded->info        = submit;
		recorded->tick        = tick;
		recorded->seq         = m_submit_seq.fetch_add(1, std::memory_order_acq_rel) + 1u;
		recorded->signal_only = false;
		stream.Publish();
		Cmd().m_open = false;
		Common::DebugCounters::Add(Common::DebugCounters::Counter::QueueSubmits);
		return tick;
	}
	const auto buffer   = Cmd().m_buffer;
	auto&      graphics = m_graphics;
	EXIT_IF(graphics.queue == nullptr);

	// Second host queue, stage 1 (OPT-IN: file C:/Dev/kyty_queue2_on). The console runs the guest's
	// graphics and compute queues side by side; here their command buffers shared one host queue
	// (45% of the GPU's busy time is compute-queue work standing in line). With the switch on, a
	// command buffer recorded for a guest compute queue goes to the second queue of the family.
	// The order stays what it was: a buffer that follows one on the other queue waits for that
	// one's tick on the timeline semaphore, so the ticks still complete in sequence and one
	// semaphore still describes them. No overlap yet: this stage only moves the work.
	static int64_t queue2_checked = 0;
	static bool    queue2_on      = false;
	if (const auto now = Common::CoarseNowNs(); now - queue2_checked > 2'000'000'000ll) {
		queue2_checked = now;
		queue2_on      = std::filesystem::exists("C:/Dev/kyty_queue2_on");
	}
	// The queue this scheduler's previous command buffer went to. Per scheduler: each has its own
	// timeline (the presentation scheduler submits too), and a shared flag made one skip its wait.
	bool&           last_on_compute = m_last_on_compute;
	static uint64_t diag_main = 0, diag_compute = 0, diag_cross = 0;
	static auto     diag_last = std::chrono::steady_clock::now();
	bool to_compute = queue2_on && graphics.compute_queue != nullptr && g_is_gpu_thread && DiagCurrentGuestQueue() > 0;
	// Compute lane on the compute-only queue: the open buffer was recorded for that family.
	const bool async_lane = m_open_async && m_async_pool != nullptr;
	if (m_async_pool != nullptr) to_compute = async_lane;
	if (async_lane) g_diag_async_buffers++;
	// Changing queues needs a wait slot; without one the buffer stays on the previous buffer's queue.
	if (to_compute != last_on_compute && submit.num_wait_semaphores >= SubmitInfo::MaxSemaphores) to_compute = last_on_compute;

	vk::Result result;
	uint64_t   tick;
	{
		Common::LockGuard lock(graphics.queue_mutex);
		// Two lanes (file C:/Dev/kyty_queue2_lanes, with kyty_queue2_on): each host queue signals a
		// timeline of its own, and a buffer waits for the other queue's newest unfinished buffer. That
		// is the same order as below; it is the base for buffers that wait for less.
		static int64_t lanes_checked = 0;
		static bool    lanes_on      = false;
		if (const auto now = Common::CoarseNowNs(); now - lanes_checked > 2'000'000'000ll) {
			lanes_checked = now;
			lanes_on      = std::filesystem::exists("C:/Dev/kyty_queue2_lanes");
		}
		if (to_compute && (lanes_on || async_lane) && !m_master.TwoLanes() &&
		    submit.num_wait_semaphores < SubmitInfo::MaxSemaphores) {
			m_master.EnableSecondLane();
		}
		if (async_lane && !m_master.TwoLanes()) m_master.EnableSecondLane();
		if (m_reserve) {
			// A lane per recorder, both on this one queue: it runs the buffers in submission order, which
			// is tick order, so no buffer waits for the other lane's semaphore.
			const auto recorder = Recorder();
			tick                = g_is_gpu_thread ? std::exchange(m_reserved[recorder], 0u) : 0u;
			if (g_is_gpu_thread) m_first[recorder] = 0u;
			if (tick == 0u) {
				// Not a guest queue thread (start, shutdown): a fresh tick on the first lane, which must be
				// newer than anything that lane has open.
				EXIT_IF(m_reserved[0] != 0u);
				tick = m_master.BeginSubmit(static_cast<int>(recorder));
			}
			if (g_is_gpu_thread) DiagFrameNoteTick(tick, m_master);
			submit.AddSignal(m_master.Handle(static_cast<int>(recorder)), tick);
			m_last_submitted[recorder] = std::max(m_last_submitted[recorder], tick);
		} else if (m_master.TwoLanes()) {
			const int lane       = to_compute ? 1 : 0;
			auto      dependency = m_master.LastPendingTick(1 - lane);
			// A compute-queue buffer need only wait for the newest graphics-queue buffer it conflicts with.
			if (g_is_gpu_thread && dependency != 0u) dependency = OverlapDependency(lane, dependency);
			// A guest queue's own work stays in order across the lanes: after its previous buffer when
			// that went to the other lane.
			if (const auto queue = DiagCurrentGuestQueue(); g_is_gpu_thread && queue >= 0 && queue < 8) {
				const auto q = static_cast<size_t>(queue);
				if (m_stream_tick[q] != 0u && m_stream_lane[q] != lane) dependency = std::max(dependency, m_stream_tick[q]);
				m_stream_tick[q] = m_master.CurrentTick();
				m_stream_lane[q] = static_cast<int8_t>(lane);
			}
			if (dependency != 0u && submit.num_wait_semaphores >= SubmitInfo::MaxSemaphores) {
				// No wait slot left for the other lane: wait for it here.
				m_master.Wait(dependency);
			}
			tick = m_master.BeginSubmit(lane);
			if (g_is_gpu_thread) DiagFrameNoteTick(tick, m_master);
			submit.AddSignal(m_master.Handle(lane), tick);
			if (dependency != 0u && submit.num_wait_semaphores < SubmitInfo::MaxSemaphores) {
				submit.AddWait(m_master.Handle(1 - lane), dependency);
				diag_cross++;
			}
		} else {
			tick = m_master.NextTick();
			if (g_is_gpu_thread) DiagFrameNoteTick(tick, m_master);
			submit.AddSignal(m_master.Handle(), tick);
			if (to_compute != last_on_compute && tick > 1u) {
				// After the previous buffer, which ran on the other queue.
				submit.AddWait(m_master.Handle(), tick - 1u);
				diag_cross++;
			}
		}
		if (g_is_gpu_thread) {
			m_master.Refresh();
			DiagQueue2Sizing(tick, m_master.KnownGpuTick());
			OverlapSizing(tick, m_master.KnownGpuTick());
			DiagFrameNoteCategory(OverlapLastCategory());
		}
		g_diag_submits[tick % g_diag_submits.size()] = {tick, to_compute, to_compute != last_on_compute && tick > 1u,
		                                                submit.num_wait_semaphores, submit.num_signal_semaphores};
		last_on_compute = to_compute;
		(to_compute ? diag_compute : diag_main)++;

		vk::TimelineSemaphoreSubmitInfo timeline_info {};
		timeline_info.waitSemaphoreValueCount   = submit.num_wait_semaphores;
		timeline_info.pWaitSemaphoreValues      = submit.wait_ticks.data();
		timeline_info.signalSemaphoreValueCount = submit.num_signal_semaphores;
		timeline_info.pSignalSemaphoreValues    = submit.signal_ticks.data();

		vk::SubmitInfo submit_info {};
		submit_info.pNext                = &timeline_info;
		submit_info.waitSemaphoreCount   = submit.num_wait_semaphores;
		submit_info.pWaitSemaphores      = submit.wait_semaphores.data();
		submit_info.pWaitDstStageMask    = submit.wait_stages.data();
		submit_info.commandBufferCount   = 1;
		submit_info.pCommandBuffers      = &buffer;
		submit_info.signalSemaphoreCount = submit.num_signal_semaphores;
		submit_info.pSignalSemaphores    = submit.signal_semaphores.data();

		result = (async_lane ? graphics.async_queue : to_compute ? graphics.compute_queue : graphics.queue)
		             .submit(1, &submit_info, nullptr);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::QueueSubmits);
	if (const auto now = std::chrono::steady_clock::now(); now - diag_last > std::chrono::seconds(2)) {
		if (diag_compute != 0u || queue2_on)
			std::fprintf(stderr, "[diag] host queues 2s: %llu buffers on the main queue, %llu on the compute queue, %llu waited "
			             "for a buffer of the other queue\n",
			             static_cast<unsigned long long>(diag_main), static_cast<unsigned long long>(diag_compute),
			             static_cast<unsigned long long>(diag_cross));
		diag_main = diag_compute = diag_cross = 0;
		diag_last = now;
	}

	if (result != vk::Result::eSuccess) {
		if (result == vk::Result::eErrorDeviceLost) {
			DiagMeshCountersOnDeviceLost();
			DiagReportDeviceFault(m_graphics);
		}
		EXIT("vkQueueSubmit failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), tick);
	}

	// [diag] KYTY_DIAG_SYNC_SUBMIT=1: the CPU waits for each submission to finish on the GPU, so no
	// memory can be reused while the GPU still reads it.
	static const bool sync_submit = [] {
		const char* value = std::getenv("KYTY_DIAG_SYNC_SUBMIT");
		return value != nullptr && value[0] == '1';
	}();
	if (sync_submit) m_master.Wait(tick);

	if (m_streams) (OnStream1() ? *m_stream_pool : m_command_pool).Stamp(tick);
	Cmd().m_buffer = nullptr;
	return tick;
}

uint64_t CommandScheduler::CurrentTick() {
	if (!m_reserve || !g_is_gpu_thread) return m_master.CurrentTick();
	auto& tick = m_reserved[Recorder()];
	if (tick == 0u) {
		tick                = m_master.BeginSubmit(static_cast<int>(Recorder()));
		m_first[Recorder()] = tick;
	}
	return tick;
}

namespace {
CommandScheduler* g_recorder_scheduler = nullptr; // the scheduler with reserved ticks
uint64_t          g_diag_bumps = 0, g_diag_conflicts = 0, g_diag_side_by_side = 0, g_diag_scopes_alone = 0;
std::map<const char*, uint64_t> g_diag_conflict_why;
} // namespace

bool CommandScheduler::OverlapPolicy() {
	static int64_t checked = 0; // under the turn lock
	static bool    on      = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		on      = std::filesystem::exists("C:/Dev/kyty_threadsplit_overlap");
	}
	return on;
}

// For the access notes (pipeline/shaderResourceBarrier.cpp).
bool RecorderOverlapOn() {
	return g_recorder_scheduler != nullptr && g_is_gpu_thread && t_recorder_submitting == 0 &&
	       g_recorder_scheduler->OverlapPolicy();
}
uint64_t RecorderTick() {
	return g_recorder_scheduler->CurrentTick();
}
uint64_t OtherRecorderOpenFirst() {
	return g_recorder_scheduler->OtherOpenFirst();
}
void RecorderConflict(const char* why) {
	g_recorder_scheduler->Conflict(why);
}
void RecorderSideBySide(bool other_open) {
	(other_open ? g_diag_side_by_side : g_diag_scopes_alone)++;
}

// The caller's open buffer takes a newer tick as well. The older ones stay unfinished on its lane until
// the buffer is submitted with the newest.
void CommandScheduler::Bump() {
	const auto me = Recorder();
	EXIT_IF(m_reserved[me] == 0u);
	m_reserved[me] = m_master.BeginSubmit(static_cast<int>(me));
	g_diag_bumps++;
}

uint32_t CommandScheduler::DiagOpenWork() const noexcept {
	if (!m_reserve || !g_is_gpu_thread) return 0u;
	const auto& mine   = Cmd();
	const auto& theirs = OnStream1() ? m_command : m_command1;
	return (!theirs.IsInvalid() && theirs.Recorded() ? 1u : 0u) | (!mine.IsInvalid() && mine.Recorded() ? 2u : 0u);
}

void CommandScheduler::Conflict(const char* why) {
	if (!m_reserve || !g_is_gpu_thread) return;
	const auto me = Recorder(), other = 1u - me;
	if (m_first[other] == 0u) return;
	g_diag_conflicts++;
	g_diag_conflict_why[why]++;
	const auto theirs = m_reserved[other];
	// Their buffer goes to the GPU now, in front of what the caller records from here on (and of what
	// its buffer holds already, which did not depend on theirs or theirs on it).
	m_no_older_first = true;
	SubmitOtherRecorder();
	m_no_older_first = false;
	if (m_reserved[me] != 0u && m_reserved[me] < theirs) Bump();
}

namespace {
uint64_t g_diag_reserved_signalled = 0, g_diag_older_first = 0, g_diag_other_submitted = 0, g_diag_other_signalled = 0;
uint64_t g_diag_take_signalled = 0;
} // namespace

void CommandScheduler::EnableReservedTicks() {
	EXIT_IF(!m_streams || m_reserve);
	m_master.EnableSecondLane();
	m_reserve            = true;
	g_recorder_scheduler = this;
}

// The caller's recorder holds a reserved tick and recorded nothing: the tick is signalled on its lane by
// a submission without a command buffer, so whatever waits for it (an operation, a resource stamped
// with it, the "done up to" of later ticks) goes on; the buffer stays open and takes a new tick.
void CommandScheduler::SignalReserved(uint32_t recorder) {
	const auto tick = m_reserved[recorder];
	EXIT_IF(tick == 0u);
	if (g_is_gpu_thread) OlderOtherFirst(tick);
	const RecorderSubmitting submitting;
	m_reserved[recorder] = 0u;
	m_first[recorder]    = 0u;
	const auto                      semaphore = m_master.Handle(static_cast<int>(recorder));
	if (m_deferred) {
		// Recording threads: in line with the recorded submissions, through the recorder's stream.
		SubmitInfo submit;
		submit.AddSignal(semaphore, tick);
		auto& stream          = recorder != 0u ? m_stream1 : m_stream;
		auto* recorded        = stream.RecordSpecial<RecordedSubmit>(CommandStream::RecordKind::Submit);
		recorded->info        = submit;
		recorded->tick        = tick;
		recorded->seq         = m_submit_seq.fetch_add(1, std::memory_order_acq_rel) + 1u;
		recorded->signal_only = true;
		stream.Publish();
		{
			std::lock_guard lock(m_operation_mutex);
			m_ops_at[recorder] = false;
		}
		m_last_submitted[recorder] = std::max(m_last_submitted[recorder], tick);
		g_diag_reserved_signalled++;
		return;
	}
	vk::TimelineSemaphoreSubmitInfo timeline_info {};
	timeline_info.signalSemaphoreValueCount = 1;
	timeline_info.pSignalSemaphoreValues    = &tick;
	vk::SubmitInfo submit_info {};
	submit_info.pNext                = &timeline_info;
	submit_info.signalSemaphoreCount = 1;
	submit_info.pSignalSemaphores    = &semaphore;
	vk::Result result;
	{
		Common::LockGuard lock(m_graphics.queue_mutex);
		result = m_graphics.queue.submit(1, &submit_info, nullptr);
	}
	if (result != vk::Result::eSuccess) {
		EXIT("vkQueueSubmit (signal only) failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), tick);
	}
	{
		std::lock_guard lock(m_operation_mutex);
		m_ops_at[recorder] = false;
	}
	m_last_submitted[recorder] = std::max(m_last_submitted[recorder], tick);
	g_diag_reserved_signalled++;
}

// Ticks are submitted in the order they were reserved: before the caller's `mine`, the other recorder's
// older one.
void CommandScheduler::OlderOtherFirst(uint64_t mine) {
	const auto theirs = m_first[1u - Recorder()];
	if (m_no_older_first || theirs == 0u || theirs > mine) return;
	g_diag_older_first++;
	// The buffer that is sent ahead does not send the caller's ahead in turn: after a tick bump the two
	// buffers' ticks interleave, and each would count as the older one for the other.
	m_no_older_first = true;
	SubmitOtherRecorder();
	m_no_older_first = false;
}

void CommandScheduler::SubmitOtherRecorder() {
	// As the other thread: its command buffer, its registers, its owed barrier, its tick.
	struct AsOther {
		AsOther() { g_gpu_thread_role ^= 1u, g_gpu_recorder ^= 1u; }
		~AsOther() { g_gpu_thread_role ^= 1u, g_gpu_recorder ^= 1u; }
	} as_other;
	const auto recorder = Recorder();
	if (m_reserved[recorder] == 0u) {
		// No tick: nothing stamped, and (first policy) nothing recorded that was not submitted.
		EXIT_IF(!Cmd().IsInvalid() && Cmd().Recorded());
		return;
	}
	// Only a buffer that recorded something is submitted. One that merely owes a host-read barrier keeps
	// owing it: the barrier belongs after the shader writes its thread is about to record.
	if (!Cmd().IsInvalid() && Cmd().Bound() && Cmd().Recorded()) {
		g_diag_other_submitted++;
		Flush();
	} else {
		g_diag_other_signalled++;
		SignalReserved(recorder);
	}
}

// A thread takes the renderer. While it works the other thread reserves nothing, so if its own tick
// is newer than the other's now, it stays so: a tick of the other's open buffer that the cache meets is
// then always "before the caller's", as the cache's comparisons assume. An own older tick that nothing
// was recorded with is given up here.
void CommandScheduler::TakeRendererReserved() {
	static auto last = std::chrono::steady_clock::now(); // under the turn lock
	if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
		std::fprintf(stderr,
		             "[diag] reserved ticks 2s: %llu signalled without a command buffer (%llu of them on taking the renderer); "
		             "the other recorder went first %llu times because its tick was older; other recorder submitted %llu, "
		             "signalled %llu\n",
		             static_cast<unsigned long long>(g_diag_reserved_signalled), static_cast<unsigned long long>(g_diag_take_signalled),
		             static_cast<unsigned long long>(g_diag_older_first), static_cast<unsigned long long>(g_diag_other_submitted),
		             static_cast<unsigned long long>(g_diag_other_signalled));
		g_diag_reserved_signalled = g_diag_take_signalled = g_diag_older_first = g_diag_other_submitted = g_diag_other_signalled = 0;
		if (OverlapPolicy()) {
			std::vector<std::pair<uint64_t, const char*>> why;
			for (const auto& [text, count]: g_diag_conflict_why) why.emplace_back(count, text);
			std::sort(why.begin(), why.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			std::string reasons;
			for (size_t i = 0; i < why.size() && i < 12u; ++i) reasons += " [" + std::to_string(why[i].first) + "x " + why[i].second + "]";
			std::fprintf(stderr,
			             "[diag] recorder overlap 2s: %llu draws/dispatches/copies began while the other buffer held work, %llu "
			             "while it held none; %llu conflicts submitted the other buffer; %llu tick bumps; %llu early labels held "
			             "back for their own queue's submitted work; %llu older operations overtook one waiting for an unfinished tick; conflicts by reason:%s\n",
			             static_cast<unsigned long long>(g_diag_side_by_side), static_cast<unsigned long long>(g_diag_scopes_alone),
			             static_cast<unsigned long long>(g_diag_conflicts), static_cast<unsigned long long>(g_diag_bumps),
			             static_cast<unsigned long long>(g_diag_label_too_early.exchange(0)),
			             static_cast<unsigned long long>(g_diag_runner_looked_again.exchange(0)), reasons.c_str());
			g_diag_side_by_side = g_diag_scopes_alone = g_diag_conflicts = g_diag_bumps = 0;
			g_diag_conflict_why.clear();
		}
		last = now;
	}
	const auto me     = Recorder();
	const auto mine   = m_reserved[me];
	const auto theirs = m_reserved[1u - me];
	if (OverlapPolicy()) {
		// Ordered by conflict: the caller's buffer keeps its work. Its tick only has to be the newest
		// again, so that a tick of the other buffer which the cache meets reads as "before mine".
		if (mine != 0u && mine < m_master.CurrentTick() - 1u) Bump();
		return;
	}
	if (mine == 0u || theirs == 0u || mine > theirs) return;
	if (!Cmd().IsInvalid() && Cmd().Recorded()) {
		// The caller's older buffer holds work (then the other's holds none: first policy).
		Flush();
	} else {
		g_diag_take_signalled++;
		SignalReserved(me);
	}
}

// A thread leaves the renderer at the end of a piece of work (a guest submission's slice, commands sent
// to it): a tick it reserved without recording is not left behind, where it would hold up the other
// recorder's later ticks until someone forced it.
void CommandScheduler::SettleRecorder() {
	if (!m_reserve || !g_is_gpu_thread) return;
	const auto me = Recorder();
	if (Cmd().IsInvalid() && m_reserved[me] == 0u) return;
	if (!Cmd().IsInvalid() && Cmd().Bound() && Cmd().Recorded()) {
		// Recorded and not submitted by the work itself (commands sent to the thread): now, so nothing
		// stays behind in a recorder whose thread may go idle.
		Flush();
		return;
	}
	if (m_reserved[me] != 0u) SignalReserved(me);
}

void CommandScheduler::DiagStallState() {
	uint64_t priority_front = 0, pending_front = 0, active = 0;
	size_t   priority_size = 0, pending_size = 0;
	if (std::unique_lock lock(m_operation_mutex, std::try_to_lock); lock.owns_lock()) {
		priority_size  = m_priority_operations.size();
		pending_size   = m_pending_operations.size();
		priority_front = m_priority_operations.empty() ? 0u : m_priority_operations.front().tick;
		pending_front  = m_pending_operations.empty() ? 0u : m_pending_operations.front().tick;
		active         = m_priority_active_tick;
	} else {
		std::fprintf(stderr, "[stall]   the operation mutex is held\n");
	}
	std::fprintf(stderr,
	             "[stall]   recorder 0: open ticks %llu..%llu, buffer %s%s; recorder 1: open ticks %llu..%llu, buffer %s%s; "
	             "next tick %llu, done %llu; priority operations: %zu queued (front tick %llu), running tick %llu; other "
	             "operations: %zu (front tick %llu)\n",
	             static_cast<unsigned long long>(m_first[0]), static_cast<unsigned long long>(m_reserved[0]),
	             m_command.IsInvalid() ? "none" : "open", m_command.Recorded() ? " with work" : "",
	             static_cast<unsigned long long>(m_first[1]), static_cast<unsigned long long>(m_reserved[1]),
	             m_command1.IsInvalid() ? "none" : "open", m_command1.Recorded() ? " with work" : "",
	             static_cast<unsigned long long>(m_master.CurrentTick()), static_cast<unsigned long long>(m_master.KnownGpuTick()),
	             priority_size, static_cast<unsigned long long>(priority_front), static_cast<unsigned long long>(active),
	             pending_size, static_cast<unsigned long long>(pending_front));
}

void CommandScheduler::EnableStreams() {
	EXIT_IF(m_streams || m_async_pool != nullptr); // not together with the compute lane
	m_stream_pool = std::make_unique<CommandPool>(m_graphics, m_master, m_graphics.queue_family);
	m_streams     = true;
	if (m_deferred) {
		// With the recording stage: the second recorder has a stream and a recording thread of its own. (Its buffer
		// is not open yet: nothing begins it before its thread does.)
		EXIT_IF(!m_command1.IsInvalid());
		m_command1.m_stream = &m_stream1;
		m_recording_thread1 = std::jthread([this] { RecordingThread(1); });
	}
}

namespace {
uint64_t g_diag_stream_flushes = 0, g_diag_stream_clean = 0;
} // namespace

void CommandScheduler::FlushOtherStream() {
	if (!m_streams || !g_is_gpu_thread) return;
	if (m_reserve) {
		TakeRendererReserved();
		return;
	}
	static auto last = std::chrono::steady_clock::now(); // under the turn lock
	if (const auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(2)) {
		std::fprintf(stderr, "[diag] recorders 2s: taking the renderer, the other thread's command buffer was submitted %llu "
		             "times and held nothing %llu times\n",
		             static_cast<unsigned long long>(g_diag_stream_flushes), static_cast<unsigned long long>(g_diag_stream_clean));
		g_diag_stream_flushes = g_diag_stream_clean = 0;
		last = now;
	}
	// As the other thread: its command buffer, its registers, its owed barrier.
	struct AsOther {
		AsOther() { g_gpu_thread_role ^= 1u, g_gpu_recorder ^= 1u; }
		~AsOther() { g_gpu_thread_role ^= 1u, g_gpu_recorder ^= 1u; }
	} as_other;
	if (Cmd().IsInvalid() || !Cmd().Bound()) return;
	// A pending batch of compute dispatches is in the buffer that holds work, which is not the caller's.
	if (!Cmd().Recorded() && !HostRead() && !ComputeBatchPending()) {
		g_diag_stream_clean++;
		return;
	}
	g_diag_stream_flushes++;
	Flush();
}

void CommandScheduler::BeginNext() {
	CheckActive();
	BeginCommand();
}

} // namespace Libs::Graphics
