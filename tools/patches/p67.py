# p67: bound collect - a compute pass at each label copies the written pages of tracked bounds and clears their bits.
# Applies on dcbe0ef6 + patches\tracked_bounds_p65_p66_CLEAN_BUT_SLOWER_2026-12-26.diff.
import io, sys
ROOT = 'C:/Dev/KytyPS5/'

def patch(path, edits):
    raw = open(ROOT + path, 'rb').read()
    crlf = b'\r\n' in raw
    text = raw.decode('utf-8').replace('\r\n', '\n')
    for i, (old, new) in enumerate(edits):
        n = text.count(old)
        if n == 0 and new != '' and text.count(new) >= 1:
            continue  # applied already
        assert n == 1, '%s: edit %d matches %d times: %r' % (path, i, n, old[:70])
        text = text.replace(old, new)
    if crlf:
        text = text.replace('\n', '\r\n')
    open(ROOT + path, 'wb').write(text.encode('utf-8'))
    print('patched', path, len(edits))

# ---------------------------------------------------------------- CMake
patch('CMakeLists.txt', [(
r'''add_gpu_blit_shader(gpu_tracked_collect gpu_tracked_collect.comp)
''',
r'''add_gpu_blit_shader(gpu_tracked_collect gpu_tracked_collect.comp)
add_gpu_blit_shader(gpu_bound_collect gpu_bound_collect.comp)
''')])

# ---------------------------------------------------------------- header
patch('src/graphics/host_gpu/renderer/cache/bufferCache.h', [
(r'''	[[nodiscard]] uint64_t    RecordTrackedCollect();
	void                      PublishTrackedCollect(uint64_t id);
''',
r'''	[[nodiscard]] uint64_t    RecordTrackedCollect();
	void                      PublishTrackedCollect(uint64_t id);
	// By-address bounds bound as tracked bindings (see m_bound_pending). At a label, before the write-tracking
	// scan: records the collection of the pages bounds wrote. BoundCollectSerial tells the collections recorded so
	// far; PublishBoundCollectsUpTo publishes those (waiting for one that has not completed), oldest first.
	void                      RecordBoundCollect();
	[[nodiscard]] uint64_t    BoundCollectSerial() const noexcept { return m_bcollect_serial; }
	void                      PublishBoundCollectsUpTo(uint64_t serial);
'''),
(r'''	// By-address bounds bound as tracked bindings (ObtainBuffer's tracked_bound): the pages they left unprotected,
	// and their exact ranges (begin ^ size << 40) - such a range is a large mark whatever its size.
	RangeSet                     m_bound_lazy;
	std::unordered_set<uint64_t> m_bound_keys;
	// The pages of tracked bounds that a scan found written (their bits stay set until a download clears them), and
	// the bounds bound since the last label readback: those pages are read back at the label like untracked writes,
	// so the guest's reads of what the shaders really wrote do not fault.
	RangeSet m_bound_written;
	RangeSet m_bound_pending;
	[[nodiscard]] bool IsTrackedBound(uint64_t vaddr, uint64_t size) const {
		return !m_bound_keys.empty() && m_bound_keys.contains(vaddr ^ (size << 40u));
	}
''',
r'''	// By-address bounds bound as tracked bindings (ObtainBuffer's tracked_bound).
	// m_bound_lazy: the pages they left unprotected. m_bound_open: the tracked written bindings a lane
	// (g_gpu_thread_role) obtained whose work is not recorded yet. m_bound_pending: bounds whose work is recorded
	// (StampWrites), since the last collection.
	// At a label a compute pass (RecordBoundCollect, gpu_bound_collect.comp) copies the pending pages whose
	// write-tracking bit is set and clears those bits: a set bit then means "written since the last label". Once
	// the pass completed (PublishBoundCollectSlot) the bytes go to guest memory, and a page no writer touched
	// since is clean again. Such a page never was read-protected, so the guest reads it without a fault and no
	// page protection changes. Whatever trusts or clears the bits or settles pages first publishes the collections
	// in flight over its range (PublishBoundCollectsOver, PublishBoundCollectsUpTo): their bits are clear and
	// their bytes are not in guest memory yet.
	RangeSet m_bound_lazy;
	RangeSet m_bound_pending;
	struct OpenBind {
		uint64_t vaddr, size;
		bool     bound;
	};
	std::array<std::vector<OpenBind>, 2> m_bound_open;
	bool                                 m_bound_settle_off = false; // an open list overflowed: pages stay as they are
	struct BoundCollectSlot {
		std::unique_ptr<Buffer>                    staging, flags, entries;
		std::vector<std::pair<uint64_t, uint64_t>> ranges; // the listed pages: [begin, end) guest addresses, ascending
		uint64_t                                   count = 0, begin = 0, end = 0; // pages listed; their hull
		uint64_t                                   tick = 0, seq = 0, serial = 0;
		bool                                       busy = false;
	};
	std::vector<std::unique_ptr<BoundCollectSlot>> m_bcollect_slots;
	uint64_t                                       m_bcollect_serial   = 0;
	uint32_t                                       m_bcollect_busy     = 0;
	vk::PipelineLayout                             m_bcollect_layout   = nullptr;
	vk::Pipeline                                   m_bcollect_pipeline = nullptr;
	void               PublishBoundCollectSlot(BoundCollectSlot& slot);
	void               PublishBoundCollectsOver(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool BoundCollectInFlight(uint64_t vaddr, uint64_t size) const;
'''),
])

# ---------------------------------------------------------------- bufferCache.cpp
C = 'src/graphics/host_gpu/renderer/cache/bufferCache.cpp'
edits = []

edits.append((
r'''#include "gpu_blit_shaders/gpu_tracked_collect_spv.h"
''',
r'''#include "gpu_blit_shaders/gpu_bound_collect_spv.h"
#include "gpu_blit_shaders/gpu_tracked_collect_spv.h"
'''))

# bound marks + NewestLargeMark
edits.append((
r'''// Newest tick of a large mark over [begin, end), 0 if none.
uint64_t NewestLargeMark(uint64_t begin, uint64_t end) {
	uint64_t newest = g_large_evicted_tick;
	for (const auto& mark: g_large_marks) {
		if (mark.begin < end && begin < mark.end) newest = std::max(newest, mark.tick);
	}
	return newest;
}
''',
r'''// Tracked bounds (by-address bounds bound as tracked bindings): the newest tick and write sequence per bitmap word
// (128 KB of guest memory). They count as large marks whatever their size - the downloads trust the write bitmap
// over a window only once the newest large mark over it has finished - but thousands of distinct bounds a second
// would push each other out of g_large_marks and raise its floors, which then hold back every label readback.
struct BoundMark {
	uint64_t tick = 0, seq = 0;
};
std::unordered_map<uint64_t, BoundMark> g_bound_marks;
uint64_t                                g_bound_evicted_tick = 0, g_bound_evicted_seq = 0;

void NoteBoundMark(uint64_t vaddr, uint64_t size, uint64_t tick, uint64_t seq) {
	if (g_bound_marks.size() > (size_t {1} << 16u)) {
		for (const auto& [word, mark]: g_bound_marks) {
			g_bound_evicted_tick = std::max(g_bound_evicted_tick, mark.tick);
			g_bound_evicted_seq  = std::max(g_bound_evicted_seq, mark.seq);
		}
		g_bound_marks.clear();
	}
	for (uint64_t word = vaddr >> 17u; word <= (vaddr + size - 1u) >> 17u; ++word) {
		auto& mark = g_bound_marks[word];
		mark.tick  = std::max(mark.tick, tick);
		mark.seq   = std::max(mark.seq, seq);
	}
}

template <typename Func>
void ForEachBoundMark(uint64_t begin, uint64_t end, Func&& func) {
	if (g_bound_marks.empty() || begin >= end) return;
	const auto first = begin >> 17u, last = (end - 1u) >> 17u;
	if (last - first < g_bound_marks.size()) {
		for (uint64_t word = first; word <= last; ++word)
			if (const auto found = g_bound_marks.find(word); found != g_bound_marks.end()) func(found->second);
	} else {
		for (const auto& [word, mark]: g_bound_marks)
			if (word >= first && word <= last) func(mark);
	}
}

// Newest tick of a large mark over [begin, end), 0 if none.
uint64_t NewestLargeMark(uint64_t begin, uint64_t end) {
	uint64_t newest = std::max(g_large_evicted_tick, g_bound_evicted_tick);
	for (const auto& mark: g_large_marks) {
		if (mark.begin < end && begin < mark.end) newest = std::max(newest, mark.tick);
	}
	ForEachBoundMark(begin, end, [&](const BoundMark& mark) { newest = std::max(newest, mark.tick); });
	return newest;
}

// Newest write sequence of a large mark (not a bound's) over [begin, end).
uint64_t NewestLargeSeq(uint64_t begin, uint64_t end) {
	uint64_t newest = g_large_evicted_seq;
	for (const auto& mark: g_large_marks) {
		if (mark.begin < end && begin < mark.end) newest = std::max(newest, mark.seq);
	}
	return newest;
}
'''))

# diag counter
edits.append((
r'''uint64_t g_diag_bound_readback_bytes = 0; // [diag] written pages of tracked bounds offered to the label readback
''',
r'''// [diag] "bound collect 2s".
struct DiagBoundCollect {
	uint64_t collects = 0, listed = 0, copied = 0, written = 0, settled = 0, kept_rebound = 0, kept_writer = 0;
	uint64_t kept_untracked = 0, kept_held = 0, not_dirty = 0, overflow = 0, no_slot = 0, full = 0, early = 0, waits = 0;
	uint64_t skipped_pages = 0, left_untracked = 0;
	double   wait_ms = 0, record_ms = 0, publish_ms = 0;
} g_diag_bcollect;
// Run-time switch (diagnostic): the file C:/Dev/kyty_boundcollect_off = no collections, the write-tracking scan
// protects what bounds wrote and the guest's reads of it fault.
bool BoundCollectOff() {
	static int64_t checked = 0; // read and written with the renderer
	static bool    off     = false;
	if (const auto now = Common::CoarseNowNs(); now - checked > 2'000'000'000ll) {
		checked = now;
		off     = std::filesystem::exists("C:/Dev/kyty_boundcollect_off");
	}
	return off;
}
'''))

# StampWrites
edits.append((
r'''void BufferCache::StampWrites() {
	if (m_unstamped_writes.empty()) return;
	const auto tick    = m_scheduler.CurrentTick();
	const auto seq     = ++m_write_seq;
	auto       pending = std::move(m_unstamped_writes);
	m_unstamped_writes.clear();
	for (const auto& [vaddr, size]: pending) {
		DiagNoteGpuWrite(vaddr, size, tick);
		NoteWriteSeq(vaddr, size, seq, IsTrackedBound(vaddr, size));
	}
''',
r'''void BufferCache::StampWrites() {
	if (auto& open = m_bound_open[g_gpu_thread_role & 1u]; !open.empty()) {
		// The work of this lane's tracked written bindings is recorded now, in its command buffer: a collection
		// recorded from here on comes after it. (Per lane: the other lane can have the renderer between a
		// binding and its dispatch, and its labels must not take that binding for recorded work.)
		const auto tick = m_scheduler.CurrentTick();
		const auto seq  = ++m_write_seq;
		for (const auto& bind: open) {
			if (bind.bound) {
				NoteBoundMark(bind.vaddr, bind.size, tick, seq);
				m_bound_pending.Add(bind.vaddr, bind.size);
			} else {
				NoteWriteSeq(bind.vaddr, bind.size, seq, true);
			}
		}
		open.clear();
	}
	if (m_unstamped_writes.empty()) return;
	const auto tick    = m_scheduler.CurrentTick();
	const auto seq     = ++m_write_seq;
	auto       pending = std::move(m_unstamped_writes);
	m_unstamped_writes.clear();
	for (const auto& [vaddr, size]: pending) {
		DiagNoteGpuWrite(vaddr, size, tick);
		NoteWriteSeq(vaddr, size, seq);
	}
'''))

# NewestWriteSeq
edits.append((
r'''	uint64_t newest = std::max(g_page_seq_floor, g_large_evicted_seq);
	for (uint64_t page = begin >> 12u; page <= (end - 1u) >> 12u; ++page)
		if (const auto found = g_page_seq.find(page); found != g_page_seq.end()) newest = std::max(newest, found->second);
	for (const auto& mark: g_large_marks)
		if (mark.begin < end && begin < mark.end) newest = std::max(newest, mark.seq);
	return newest;
''',
r'''	uint64_t newest = std::max({g_page_seq_floor, g_large_evicted_seq, g_bound_evicted_seq});
	for (uint64_t page = begin >> 12u; page <= (end - 1u) >> 12u; ++page)
		if (const auto found = g_page_seq.find(page); found != g_page_seq.end()) newest = std::max(newest, found->second);
	for (const auto& mark: g_large_marks)
		if (mark.begin < end && begin < mark.end) newest = std::max(newest, mark.seq);
	ForEachBoundMark(begin, end, [&](const BoundMark& mark) { newest = std::max(newest, mark.seq); });
	return newest;
'''))

# RecordReadback: p66 out
edits.append((
r'''	if (m_readback_pending.empty() && m_bound_pending.Empty()) return 0;
''',
r'''	if (m_readback_pending.empty()) return 0;
'''))
edits.append((
r'''	// Tracked bounds bound since the last label: the pages scans found written, where they are GPU-written and
	// tracked now. (A page that was not written this time holds what guest memory holds: publishing it changes
	// nothing. A guest write since would have taken the bytes out of m_gpu_modified_ranges.)
	if (!m_bound_pending.Empty()) {
		const auto before = ranges.size();
		m_bound_pending.ForEach([&](uint64_t bound_begin, uint64_t bound_end) {
			m_bound_written.ForEachInRange(bound_begin, bound_end - bound_begin, [&](uint64_t w0, uint64_t w1) {
				w0 = std::max(w0, bound_begin), w1 = std::min(w1, bound_end);
				if (w0 >= w1) return;
				m_gpu_modified_ranges.ForEachInRange(w0, w1 - w0, [&](uint64_t g0, uint64_t g1) {
					g0 = std::max(g0, w0), g1 = std::min(g1, w1);
					if (g0 >= g1) return;
					m_tracked_ranges.ForEachInRange(g0, g1 - g0, [&](uint64_t t0, uint64_t t1) {
						t0 = std::max(t0, g0), t1 = std::min(t1, g1);
						if (t0 < t1) ranges.emplace_back(t0, t1);
					});
				});
			});
		});
		m_bound_pending = {};
		for (size_t i = before; i < ranges.size(); ++i) g_diag_bound_readback_bytes += ranges[i].second - ranges[i].first;
	}
''',
r''''''))

# ProtectWrittenFromBits
edits.append((
r'''			g_diag_lazy.written_pages += run;
			if (!m_bound_lazy.Empty() && m_bound_lazy.Intersects(first << 12u, uint64_t {run} << 12u))
				m_bound_written.Add(first << 12u, uint64_t {run} << 12u);
''',
r'''			g_diag_lazy.written_pages += run;
'''))

# LazyScanNow
edits.append((
r'''void BufferCache::LazyScanNow() {
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return;
	m_scheduler.Wait(m_scheduler.CurrentTick());
''',
r'''void BufferCache::LazyScanNow() {
	// (A signal reaches the guest at once: what the collections in flight copied is in guest memory first.)
	if (m_bcollect_busy != 0u) PublishBoundCollectsUpTo(UINT64_MAX);
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return;
	m_scheduler.Wait(m_scheduler.CurrentTick());
'''))

# TryFastReadFault
edits.append((
r'''	for (size_t thread = 0; thread < 2u; ++thread) {
		if (m_download_guard_begin[thread] < end && start < m_download_guard_end[thread]) {
			diag_no[2]++;
			return false;
		}
	}
	// Nor the window of a fault's download inside which operations are being executed.
''',
r'''	for (size_t thread = 0; thread < 2u; ++thread) {
		if (m_download_guard_begin[thread] < end && start < m_download_guard_end[thread]) {
			diag_no[2]++;
			return false;
		}
	}
	// Nor pages a bound collection in flight lists: their bits are clear and their bytes not published.
	if (m_bcollect_busy != 0u && BoundCollectInFlight(start, end - start)) {
		diag_no[2]++;
		return false;
	}
	// Nor the window of a fault's download inside which operations are being executed.
'''))

# DownloadBufferMemory hook
edits.append((
r'''	WaitOtherDownload(vaddr, size);
	SettleOtherDownload(vaddr, size);
	const CommandBufferPlainScope overlap_scope; // a copy of a known range, then a wait
''',
r'''	WaitOtherDownload(vaddr, size);
	SettleOtherDownload(vaddr, size);
	// (Bound collections in flight over the range hold bytes older than this download's and have cleared bits.)
	if (m_bcollect_busy != 0u) PublishBoundCollectsOver(vaddr, size);
	const CommandBufferPlainScope overlap_scope; // a copy of a known range, then a wait
'''))

# DiagNoteGpuWrite
edits.append((
r'''	// (A tracked bound is a large mark whatever its size: the downloads trust the write bitmap over a window only
	// once the newest LARGE mark over it has finished.)
	if (size > (1u << 20u) || IsTrackedBound(vaddr, size)) {
''',
r'''	if (size > (1u << 20u)) {
'''))

# ObtainBuffer top
edits.append((
r'''	if (tracked_bound && is_written && tracked) {
		// (known before the write is noted below: DiagNoteGpuWrite, StampWrites)
		if (m_bound_keys.size() > (size_t {1} << 16u)) m_bound_keys.clear();
		m_bound_keys.insert(vaddr ^ (size << 40u));
		g_diag_lazy.bound_binds++;
		g_diag_lazy.bound_bytes += size;
	}
''',
r'''	tracked_bound = tracked_bound && is_written && tracked;
	if (tracked_bound) {
		g_diag_lazy.bound_binds++;
		g_diag_lazy.bound_bytes += size;
	}
'''))
edits.append((
r'''			if (tracked_bound) {
				m_bound_lazy.Add(vaddr, size);
				m_bound_pending.Add(vaddr, size);
			}
		} else {
			m_tracked_ranges.Subtract(vaddr, size);
			// Pages a tracked bound left unprotected: this writer sets no bits, so no scan would protect what it
			// writes - the guest would read stale bytes there. They are protected now.
			if (!m_bound_lazy.Empty() && m_bound_lazy.Intersects(vaddr, size)) {
				m_memory_tracker.ProtectWritten(vaddr, size);
				g_diag_lazy.bound_protects++;
			}
''',
r'''			if (tracked_bound) m_bound_lazy.Add(vaddr, size);
			// Until this lane's StampWrites the binding's work is not recorded: no collection settles its pages.
			if (LazyProtectEnabled()) {
				auto& open = m_bound_open[g_gpu_thread_role & 1u];
				if (open.empty() || open.back().vaddr != vaddr || open.back().size != size || open.back().bound != tracked_bound)
					open.push_back({vaddr, size, tracked_bound});
				if (open.size() > (size_t {1} << 16u)) {
					// A path that never stamps. Its bounds get no collection; nothing is settled any more.
					if (!m_bound_settle_off)
						std::fprintf(stderr, "[diag] bound collect: a lane's open bindings were never stamped; pages are no longer settled\n");
					m_bound_settle_off = true;
					open.clear();
				}
			}
		} else {
			m_tracked_ranges.Subtract(vaddr, size);
			// Pages a tracked bound left unprotected: this writer sets no bits, so neither a scan nor a collection
			// would see what it writes - the guest would read stale bytes there. They are protected now and leave
			// the bounds' lazy protection until a bound is bound over them again.
			if (!m_bound_lazy.Empty() && m_bound_lazy.Intersects(vaddr, size)) {
				const auto first = Common::AlignDown(vaddr, uint64_t {4096});
				const auto last  = Common::AlignUp(vaddr + size, uint64_t {4096});
				m_memory_tracker.ProtectWritten(first, last - first);
				m_bound_lazy.Subtract(first, last - first);
				m_lazy_ranges.Subtract(first, last - first);
				g_diag_lazy.bound_protects++;
			}
'''))
edits.append((
r'''		ForgetColorMetadataChecks(vaddr, size);
		DiagNoteGpuWrite(vaddr, size, m_scheduler.CurrentTick());
		DiagEventNote('W', vaddr, vaddr + size, m_scheduler.CurrentTick(), tracked ? 1u : 0u);
''',
r'''		ForgetColorMetadataChecks(vaddr, size);
		if (tracked_bound) {
			NoteBoundMark(vaddr, size, m_scheduler.CurrentTick(), 0u); // (stamped with its sequence in StampWrites)
		} else {
			DiagNoteGpuWrite(vaddr, size, m_scheduler.CurrentTick());
		}
		DiagEventNote('W', vaddr, vaddr + size, m_scheduler.CurrentTick(), tracked ? 1u : 0u);
'''))

# diag line
edits.append((
r'''				std::fprintf(stderr, "[diag] tracked bounds 2s: %llu bounds bound as tracked bindings (%llu bytes on average); "
				             "%llu other writers protected pages a bound had left open; %llu pages given back to lazy "
				             "protection after a label readback; %.1f MB of written bound pages offered to the label readback\n",
				             (unsigned long long)g_diag_lazy.bound_binds,
				             (unsigned long long)(g_diag_lazy.bound_bytes / std::max<uint64_t>(g_diag_lazy.bound_binds, 1u)),
				             (unsigned long long)g_diag_lazy.bound_protects, (unsigned long long)g_diag_lazy.bound_restores,
				             static_cast<double>(g_diag_bound_readback_bytes) / 1048576.0);
			g_diag_bound_readback_bytes = 0;
''',
r'''				std::fprintf(stderr, "[diag] tracked bounds 2s: %llu bounds bound as tracked bindings (%llu bytes on average); "
				             "%llu other writers protected pages a bound had left open; %llu pages given back to lazy "
				             "protection after a label readback\n",
				             (unsigned long long)g_diag_lazy.bound_binds,
				             (unsigned long long)(g_diag_lazy.bound_bytes / std::max<uint64_t>(g_diag_lazy.bound_binds, 1u)),
				             (unsigned long long)g_diag_lazy.bound_protects, (unsigned long long)g_diag_lazy.bound_restores);
			if (const auto& d = g_diag_bcollect; d.collects != 0u || d.no_slot != 0u || d.early != 0u)
				std::fprintf(stderr, "[diag] bound collect 2s: %llu collections (%.1f ms recording, %.1f ms publishing), %llu pages "
				             "listed, %llu copied and written to guest memory (%llu copied in all), %llu settled clean; kept: %llu "
				             "bound again, %llu other writer since, %llu untracked bytes, %llu held by a download, %llu no longer "
				             "GPU-written; %llu pages without a staging slot, %llu collections full, %llu labels without a "
				             "free slot; %llu pages not listed (%llu with untracked bytes); %llu published early for a download; "
				             "%llu waits (%.1f ms)\n",
				             (unsigned long long)d.collects, d.record_ms, d.publish_ms, (unsigned long long)d.listed,
				             (unsigned long long)d.written, (unsigned long long)d.copied, (unsigned long long)d.settled,
				             (unsigned long long)d.kept_rebound, (unsigned long long)d.kept_writer,
				             (unsigned long long)d.kept_untracked, (unsigned long long)d.kept_held, (unsigned long long)d.not_dirty,
				             (unsigned long long)d.overflow, (unsigned long long)d.full, (unsigned long long)d.no_slot,
				             (unsigned long long)d.skipped_pages, (unsigned long long)d.left_untracked,
				             (unsigned long long)d.early, (unsigned long long)d.waits, d.wait_ms);
			g_diag_bcollect = {};
'''))

# the new functions, before RecordLazyScan
edits.append((
r'''uint64_t BufferCache::RecordLazyScan() {
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return 0;
''',
r'''namespace {
struct DiagMsTimer {
	double&                               ms;
	std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
	~DiagMsTimer() { ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
};
bool PageRangesIntersect(const std::vector<std::pair<uint64_t, uint64_t>>& ranges, uint64_t begin, uint64_t end) {
	// (ascending and disjoint: the first range ending after begin)
	const auto it = std::ranges::upper_bound(ranges, begin, {}, &std::pair<uint64_t, uint64_t>::second);
	return it != ranges.end() && it->first < end;
}
} // namespace

void BufferCache::RecordBoundCollect() {
	if (m_bound_pending.Empty()) return;
	if (m_write_track == nullptr || !LazyProtectEnabled() || BoundCollectOff()) {
		m_bound_pending = {}; // the write-tracking scan protects what was written
		return;
	}
	constexpr uint32_t MaxPages     = 8192; // listed per collection
	constexpr uint32_t StagingPages = 512;  // copied per collection
	constexpr size_t   MaxSlots     = 48;
	constexpr uint64_t Page         = 4096;
	const DiagMsTimer  timer {g_diag_bcollect.record_ms};
	BoundCollectSlot*  slot = nullptr;
	for (auto& candidate: m_bcollect_slots) {
		if (!candidate->busy) {
			slot = candidate.get();
			break;
		}
	}
	struct Entry {
		uint64_t source;
		uint32_t page, pad;
	};
	if (slot == nullptr) {
		if (m_bcollect_slots.size() >= MaxSlots) {
			g_diag_bcollect.no_slot++;
			return; // the bounds stay pending; the scan protects what they wrote
		}
		m_bcollect_slots.push_back(std::make_unique<BoundCollectSlot>());
		slot             = m_bcollect_slots.back().get();
		const auto flags = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress |
		                   vk::BufferUsageFlagBits::eTransferDst;
		slot->staging = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0, flags,
		                                         uint64_t {StagingPages} * Page);
		slot->flags   = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Download, 0, flags, uint64_t {MaxPages} * 4u);
		slot->entries = std::make_unique<Buffer>(m_graphics, m_scheduler, MemoryUsage::Stream, 0, flags,
		                                         uint64_t {MaxPages + 1u} * sizeof(Entry));
	}
	// The pending bounds as page ranges.
	std::vector<std::pair<uint64_t, uint64_t>> pending;
	m_bound_pending.ForEach([&](uint64_t begin, uint64_t end) {
		begin = Common::AlignDown(begin, Page);
		end   = Common::AlignUp(end, Page);
		if (!pending.empty() && pending.back().second >= begin) {
			pending.back().second = std::max(pending.back().second, end);
		} else {
			pending.emplace_back(begin, end);
		}
	});
	std::vector<Entry> entries;
	entries.push_back({0u, 0u, 0u}); // the header: the staging slots taken
	slot->ranges.clear();
	RangeSet      left; // for the next label: what did not fit
	bool          full   = false;
	const Buffer* buffer = nullptr;
	std::vector<std::pair<uint64_t, uint64_t>> dirty, untracked;
	for (const auto& [range_begin, range_end]: pending) {
		if (full) {
			left.Add(range_begin, range_end - range_begin);
			continue;
		}
		if (range_end > ShaderRecompiler::WriteTrackCoverage) continue;
		// Its GPU-dirty pages (the iteration holds the region lock).
		dirty.clear();
		m_memory_tracker.ForEachDownloadRange<false>(range_begin, range_end - range_begin, [&](uint64_t address, uint64_t bytes) noexcept {
			dirty.emplace_back(std::max(address, range_begin), std::min(address + bytes, range_end));
		});
		for (const auto& [dirty_begin, dirty_end]: dirty) {
			if (dirty_begin >= dirty_end) continue;
			// Of them the pages that hold GPU-written bytes, all of them tracked: every write to such a page set its
			// bit. (A page without bytes in the books is being downloaded; one with untracked bytes keeps the
			// scan, the label readback and the fault path.)
			RangeSet take;
			untracked.clear();
			m_gpu_modified_ranges.ForEachInRange(dirty_begin, dirty_end - dirty_begin, [&](uint64_t first, uint64_t last) {
				const auto page_first = Common::AlignDown(first, Page);
				take.Add(page_first, Common::AlignUp(last, Page) - page_first);
				uint64_t at = first;
				m_tracked_ranges.ForEachInRange(first, last - first, [&](uint64_t t0, uint64_t t1) {
					if (at < t0) untracked.emplace_back(at, t0);
					at = std::max(at, t1);
				});
				if (at < last) untracked.emplace_back(at, last);
			});
			for (const auto& [first, last]: untracked) {
				const auto page_first = Common::AlignDown(first, Page);
				const auto page_last  = Common::AlignUp(last, Page);
				take.Subtract(page_first, page_last - page_first);
				g_diag_bcollect.left_untracked += (page_last - page_first) / Page;
			}
			take.ForEach([&](uint64_t first, uint64_t last) {
				first = std::max(first, dirty_begin);
				last  = std::min(last, dirty_end);
				for (uint64_t address = first; address < last; address += Page) {
					if (full) return;
					if (entries.size() > MaxPages) {
						full = true;
						return;
					}
					if (buffer == nullptr || address < buffer->CpuAddress() || address + Page > buffer->CpuAddress() + buffer->Size()) {
						const auto* owner = m_page_table.Find(address >> PageTable::kPageBits);
						buffer            = owner != nullptr && *owner ? &m_slot_buffers[*owner] : nullptr;
						if (buffer != nullptr && (address < buffer->CpuAddress() || address + Page > buffer->CpuAddress() + buffer->Size() ||
						                          buffer->shared || buffer->sparse))
							buffer = nullptr;
					}
					const auto source = buffer != nullptr ? buffer->BufferDeviceAddress() + (address - buffer->CpuAddress()) : 0u;
					if (buffer == nullptr || (source & 3u) != 0u) {
						g_diag_bcollect.skipped_pages++;
						continue;
					}
					entries.push_back({source, static_cast<uint32_t>(address >> 12u), 0u});
					if (!slot->ranges.empty() && slot->ranges.back().second == address) {
						slot->ranges.back().second = address + Page;
					} else {
						slot->ranges.emplace_back(address, address + Page);
					}
				}
			});
			if (full) break;
		}
		if (full) left.Add(range_begin, range_end - range_begin); // (listing a page twice is harmless)
	}
	if (full) g_diag_bcollect.full++;
	m_bound_pending = std::move(left);
	const auto count = static_cast<uint32_t>(entries.size() - 1u);
	if (count == 0u) return;
	if (m_bcollect_pipeline == nullptr) {
		const vk::PushConstantRange  push {vk::ShaderStageFlagBits::eCompute, 0, 48u};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(m_graphics.device.createPipelineLayout(&layout_info, nullptr, &m_bcollect_layout),
		                     "create bound-collect pipeline layout");
		m_bcollect_pipeline = CreateComputePipeline(m_graphics.device, GPU_BOUND_COLLECT_SPV, m_bcollect_layout,
		                                            "create bound-collect pipeline");
	}
	std::memcpy(slot->entries->Mapped().data(), entries.data(), entries.size() * sizeof(Entry));
	slot->entries->Flush(0, entries.size() * sizeof(Entry));
	// It reads the bits and the pages of what was written: whatever wrote them comes first.
	const CommandBufferPlainScope overlap_scope;
	const DiagGpuScope            gpu_scope(m_scheduler, "bound collect");
	OverlapNoteReadsEverything();
	auto& command = m_scheduler.Current();
	command.EndRendering();
	const auto        native = command.Handle();
	vk::MemoryBarrier before {};
	before.srcAccessMask = vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eTransferWrite;
	before.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eComputeShader, {}, 1,
	                       &before, 0, nullptr, 0, nullptr);
	native.bindPipeline(vk::PipelineBindPoint::eCompute, m_bcollect_pipeline);
	struct {
		uint64_t bitmap, entries, staging, flags;
		uint32_t count, capacity, pad0, pad1;
	} parameters {m_write_track->BufferDeviceAddress(), slot->entries->BufferDeviceAddress(),
	              slot->staging->BufferDeviceAddress(), slot->flags->BufferDeviceAddress(), count, StagingPages, 0u, 0u};
	native.pushConstants(m_bcollect_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(parameters), &parameters);
	native.dispatch(count, 1, 1);
	vk::MemoryBarrier after {};
	after.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
	after.dstAccessMask = vk::AccessFlagBits::eHostRead | vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite |
	                      vk::AccessFlagBits::eTransferRead;
	native.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
	                       vk::PipelineStageFlagBits::eHost | vk::PipelineStageFlagBits::eAllCommands, {}, 1, &after, 0,
	                       nullptr, 0, nullptr);
	m_scheduler.RequestHostReadBarrier();
	slot->count  = count;
	slot->begin  = slot->ranges.front().first;
	slot->end    = slot->ranges.back().second;
	slot->tick   = m_scheduler.CurrentTick();
	slot->seq    = m_write_seq;
	slot->serial = ++m_bcollect_serial;
	slot->busy   = true;
	m_bcollect_busy++;
	g_diag_bcollect.collects++;
	g_diag_bcollect.listed += count;
}

bool BufferCache::BoundCollectInFlight(uint64_t vaddr, uint64_t size) const {
	for (const auto& slot: m_bcollect_slots) {
		if (slot->busy && slot->begin < vaddr + size && vaddr < slot->end && PageRangesIntersect(slot->ranges, vaddr, vaddr + size))
			return true;
	}
	return false;
}

void BufferCache::PublishBoundCollectsOver(uint64_t vaddr, uint64_t size) {
	uint64_t serial = 0;
	for (const auto& slot: m_bcollect_slots) {
		if (slot->busy && slot->begin < vaddr + size && vaddr < slot->end && PageRangesIntersect(slot->ranges, vaddr, vaddr + size))
			serial = std::max(serial, slot->serial);
	}
	if (serial == 0u) return;
	g_diag_bcollect.early++;
	PublishBoundCollectsUpTo(serial);
}

void BufferCache::PublishBoundCollectsUpTo(uint64_t serial) {
	while (m_bcollect_busy != 0u) {
		BoundCollectSlot* next = nullptr;
		for (auto& slot: m_bcollect_slots) {
			if (slot->busy && slot->serial <= serial && (next == nullptr || slot->serial < next->serial)) next = slot.get();
		}
		if (next == nullptr) return;
		const auto its_serial = next->serial;
		if (!m_scheduler.IsFree(next->tick)) {
			const DiagMsTimer timer {g_diag_bcollect.wait_ms};
			g_diag_bcollect.waits++;
			m_scheduler.Wait(next->tick);
		}
		// (Something run inside the wait can have published it.)
		if (next->busy && next->serial == its_serial) PublishBoundCollectSlot(*next);
	}
}

void BufferCache::PublishBoundCollectSlot(BoundCollectSlot& slot) {
	constexpr uint64_t Page = 4096;
	const DiagMsTimer  timer {g_diag_bcollect.publish_ms};
	slot.busy = false;
	m_bcollect_busy--;
	// A waiting download of the other lane over these pages has the older bytes: they go first.
	for (const auto& [begin, end]: slot.ranges) {
		WaitOtherDownload(begin, end - begin);
		SettleOtherDownload(begin, end - begin);
	}
	slot.flags->Invalidate(0, slot.count * 4u);
	const auto* flags = reinterpret_cast<const uint32_t*>(slot.flags->Mapped().data());
	// The copied pages into guest memory: the newest bytes of a page that still is GPU-written.
	uint32_t most = 0;
	for (uint64_t i = 0; i < slot.count; ++i) most = std::max(most, flags[i]);
	if (most != 0u) slot.staging->Invalidate(0, uint64_t {most} * Page);
	const auto* staging = slot.staging->Mapped().data();
	uint64_t    index   = 0;
	for (const auto& [begin, end]: slot.ranges) {
		for (uint64_t address = begin; address < end; address += Page, ++index) {
			const auto flag = flags[index];
			if (flag == 0u) continue;
			g_diag_bcollect.copied++;
			if (!m_memory_tracker.IsRegionGpuModified(address, Page)) {
				g_diag_bcollect.not_dirty++;
				continue;
			}
			if (Libs::LibKernel::Memory::TryWriteBacking(address, staging + uint64_t {flag - 1u} * Page, Page)) g_diag_bcollect.written++;
		}
	}
	// (A set bit the pass found no staging slot for stayed set: the scan protects that page.)
	{
		// The slot counter in the header counts every written page, with or without a slot.
		slot.entries->Invalidate(0, 16u);
		const auto taken = *reinterpret_cast<const uint32_t*>(slot.entries->Mapped().data());
		if (taken > most) g_diag_bcollect.overflow += taken - most;
	}
	if (m_bound_settle_off) return;
	// Settle: a listed page nothing wrote since the pass was recorded holds in guest memory what the GPU holds.
	// Written since = bound again (stamped, obtained and not stamped, or listed by a later collection, which settles
	// it), another tracked writer stamped or obtained since, or untracked bytes (their writer cleared "tracked").
	RangeSet clean;
	for (const auto& [begin, end]: slot.ranges) clean.Add(begin, end - begin);
	const auto block = [&](uint64_t begin, uint64_t end, uint64_t& counter) {
		begin = Common::AlignDown(std::max(begin, slot.begin), Page);
		end   = Common::AlignUp(std::min(end, slot.end), Page);
		if (begin >= end || !clean.Intersects(begin, end - begin)) return;
		clean.ForEachInRange(begin, end - begin, [&](uint64_t first, uint64_t last) { counter += (last - first) / Page; });
		clean.Subtract(begin, end - begin);
	};
	m_bound_pending.ForEachInRange(slot.begin, slot.end - slot.begin,
	                               [&](uint64_t begin, uint64_t end) { block(begin, end, g_diag_bcollect.kept_rebound); });
	for (const auto& open: m_bound_open) {
		for (const auto& bind: open) {
			if (bind.vaddr < slot.end && slot.begin < bind.vaddr + bind.size)
				block(bind.vaddr, bind.vaddr + bind.size, bind.bound ? g_diag_bcollect.kept_rebound : g_diag_bcollect.kept_writer);
		}
	}
	for (const auto& other: m_bcollect_slots) {
		if (!other->busy || other->begin >= slot.end || slot.begin >= other->end) continue;
		for (const auto& [begin, end]: other->ranges) {
			if (begin < slot.end && slot.begin < end) block(begin, end, g_diag_bcollect.kept_rebound);
		}
	}
	std::vector<std::pair<uint64_t, uint64_t>> pieces, dirty, settle;
	clean.ForEach([&](uint64_t begin, uint64_t end) { pieces.emplace_back(begin, end); });
	for (const auto& [begin, end]: pieces) {
		if (NewestLargeSeq(begin, end) > slot.seq) {
			g_diag_bcollect.kept_writer += (end - begin) / Page;
			continue;
		}
		if (WalkerBatchHolds(begin, end - begin) || OtherDownloadCovers(begin, end - begin)) {
			g_diag_bcollect.kept_held += (end - begin) / Page;
			continue;
		}
		dirty.clear();
		m_memory_tracker.ForEachDownloadRange<false>(begin, end - begin, [&](uint64_t address, uint64_t bytes) noexcept {
			dirty.emplace_back(std::max(address, begin), std::min(address + bytes, end));
		});
		for (const auto& [dirty_begin, dirty_end]: dirty) {
			if (dirty_begin >= dirty_end) continue;
			RangeSet take;
			take.Add(dirty_begin, dirty_end - dirty_begin);
			m_gpu_modified_ranges.ForEachInRange(dirty_begin, dirty_end - dirty_begin, [&](uint64_t first, uint64_t last) {
				uint64_t   at   = first;
				const auto keep = [&](uint64_t u0, uint64_t u1) {
					const auto page_first = Common::AlignDown(u0, Page);
					const auto page_last  = Common::AlignUp(u1, Page);
					take.Subtract(page_first, page_last - page_first);
					g_diag_bcollect.kept_untracked += (page_last - page_first) / Page;
				};
				m_tracked_ranges.ForEachInRange(first, last - first, [&](uint64_t t0, uint64_t t1) {
					if (at < t0) keep(at, t0);
					at = std::max(at, t1);
				});
				if (at < last) keep(at, last);
			});
			take.ForEach([&](uint64_t first, uint64_t last) {
				first = std::max(first, dirty_begin);
				last  = std::min(last, dirty_end);
				if (first < last) settle.emplace_back(first, last);
			});
		}
	}
	for (const auto& [begin, end]: settle) {
		DiagEventNote('S', begin, end, m_scheduler.CurrentTick(), 8u);
		m_gpu_modified_ranges.Subtract(begin, end - begin);
		ForgetKnownDwords(begin, end - begin);
		m_tracked_ranges.Subtract(begin, end - begin);
		ForgetColorMetadataChecks(begin, end - begin);
		DiagNoteUnmark(begin, end - begin, 8u, m_scheduler.CurrentTick());
		m_memory_tracker.UnmarkRegionAsGpuModified(begin, end - begin);
		RestoreLazy(begin, end);
		g_diag_bcollect.settled += (end - begin) / Page;
	}
}

uint64_t BufferCache::RecordLazyScan() {
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return 0;
'''))

patch(C, edits)

# ---------------------------------------------------------------- labels
patch('src/graphics/guest_gpu/graphicsRun.cpp', [
(r'''			const auto     batch  = buffers.RecordReadback();
			const auto     collect = buffers.RecordTrackedCollect(); // 0 unless phase 3b is on
			const auto     lazy   = buffers.RecordLazyScan();        // 0 unless lazy protection is on
''',
r'''			const auto     batch  = buffers.RecordReadback();
			const auto     collect = buffers.RecordTrackedCollect(); // 0 unless phase 3b is on
			buffers.RecordBoundCollect();                            // nothing unless bounds are bound tracked
			const auto     bounds = buffers.BoundCollectSerial();
			const auto     lazy   = buffers.RecordLazyScan();        // 0 unless lazy protection is on
'''),
(r'''			    [&renderer = m_renderer, batch, collect, lazy, vaddr, size, value, data_sel, serial, interrupt,
			     event_id = m_interrupt_event_id, interrupt_context_id] {
''',
r'''			    [&renderer = m_renderer, batch, collect, bounds, lazy, vaddr, size, value, data_sel, serial, interrupt,
			     event_id = m_interrupt_event_id, interrupt_context_id] {
'''),
(r'''				    gpu.SendCommand([&renderer, batch, collect, lazy, vaddr, size, value, data_sel, serial, interrupt,
				                     event_id, interrupt_context_id] {
					    renderer.GetBufferCache().PublishReadback(batch);
''',
r'''				    gpu.SendCommand([&renderer, batch, collect, bounds, lazy, vaddr, size, value, data_sel, serial, interrupt,
				                     event_id, interrupt_context_id] {
					    renderer.GetBufferCache().PublishBoundCollectsUpTo(bounds); // (older bytes than a later readback's)
					    renderer.GetBufferCache().PublishReadback(batch);
'''),
(r'''		if (const auto lazy = data_sel == 0 ? m_renderer.GetBufferCache().RecordLazyScan() : 0; lazy != 0) {
			// Lazy protection: the pages the work wrote are protected before the interrupt.
			GetScheduler().DeferLabelOperation(
			    [&renderer = m_renderer, lazy, event_id = m_interrupt_event_id, interrupt_context_id] {
				    auto& gpu = renderer.GetGpu();
				    if (gpu.IsStopping()) return;
				    gpu.SendCommand([&renderer, lazy, event_id, interrupt_context_id] {
					    renderer.GetBufferCache().PublishLazyScan(lazy);
''',
r'''		if (const auto lazy = data_sel == 0 ? m_renderer.GetBufferCache().RecordLazyScan() : 0; lazy != 0) {
			// Lazy protection: the pages the work wrote are protected before the interrupt.
			GetScheduler().DeferLabelOperation(
			    [&renderer = m_renderer, lazy, bounds = m_renderer.GetBufferCache().BoundCollectSerial(),
			     event_id = m_interrupt_event_id, interrupt_context_id] {
				    auto& gpu = renderer.GetGpu();
				    if (gpu.IsStopping()) return;
				    gpu.SendCommand([&renderer, lazy, bounds, event_id, interrupt_context_id] {
					    renderer.GetBufferCache().PublishBoundCollectsUpTo(bounds);
					    renderer.GetBufferCache().PublishLazyScan(lazy);
'''),
])
print('done')
