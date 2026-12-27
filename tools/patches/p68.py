# p68: bound collect, forced pages - a small untracked writer over pages bounds left open has its pages copied by the
# collection whatever their bits say, instead of protecting them. On top of p67.
ROOT = 'C:/Dev/KytyPS5/'

def patch(path, edits):
    raw = open(ROOT + path, 'rb').read()
    crlf = b'\r\n' in raw
    text = raw.decode('utf-8').replace('\r\n', '\n')
    for i, (old, new) in enumerate(edits):
        n = text.count(old)
        assert n == 1, '%s: edit %d matches %d times: %r' % (path, i, n, old[:80])
        text = text.replace(old, new)
    if crlf:
        text = text.replace('\n', '\r\n')
    open(ROOT + path, 'wb').write(text.encode('utf-8'))
    print('patched', path, len(edits))

patch('src/graphics/host_gpu/shaders/gpu_bound_collect.comp', [
(r'''	uint pad;
};''',
r'''	uint force;                   // not 0: copied whatever its bit says (a writer that records no pages wrote it)
};'''),
(r'''		if ((p.bitmap.word[word] & bit) != 0u) {''',
r'''		if ((p.bitmap.word[word] & bit) != 0u || entry.force != 0u) {'''),
])

patch('src/graphics/host_gpu/renderer/cache/bufferCache.h', [
(r'''	RangeSet m_bound_lazy;
	RangeSet m_bound_pending;
	struct OpenBind {
		uint64_t vaddr, size;
		bool     bound;
	};
''',
r'''	// A small written binding that records no pages (untracked) over pages a bound left open: its pages are
	// m_bound_forced once its work is recorded - the collection copies them whatever their bits say. Where no
	// collection takes such a page before a signal reaches the guest, it is read-protected instead (ProtectForced).
	RangeSet m_bound_lazy;
	RangeSet m_bound_pending;
	RangeSet m_bound_forced;
	void     ProtectForced();
	struct OpenBind {
		uint64_t vaddr, size;
		uint8_t  kind; // 0 tracked, not a bound; 1 bound; 2 untracked, forced; 3 another untracked writer over these pages
	};
'''),
(r'''		std::vector<std::pair<uint64_t, uint64_t>> ranges; // the listed pages: [begin, end) guest addresses, ascending
''',
r'''		std::vector<std::pair<uint64_t, uint64_t>> ranges; // the listed pages: [begin, end) guest addresses, ascending
		RangeSet                                   forced; // of them the pages copied whatever their bits say
'''),
])

C = 'src/graphics/host_gpu/renderer/cache/bufferCache.cpp'
edits = []

# diag counters
edits.append((
r'''	uint64_t skipped_pages = 0, left_untracked = 0;
''',
r'''	uint64_t skipped_pages = 0, left_untracked = 0, forced_binds = 0, forced_listed = 0, forced_protected = 0;
'''))

# StampWrites
edits.append((
r'''		for (const auto& bind: open) {
			if (bind.bound) {
				NoteBoundMark(bind.vaddr, bind.size, tick, seq);
				m_bound_pending.Add(bind.vaddr, bind.size);
			} else {
				NoteWriteSeq(bind.vaddr, bind.size, seq, true);
			}
		}
''',
r'''		for (const auto& bind: open) {
			if (bind.kind == 1u) {
				NoteBoundMark(bind.vaddr, bind.size, tick, seq);
				m_bound_pending.Add(bind.vaddr, bind.size);
			} else if (bind.kind == 2u) {
				const auto first = Common::AlignDown(bind.vaddr, uint64_t {4096});
				m_bound_pending.Add(bind.vaddr, bind.size);
				m_bound_forced.Add(first, Common::AlignUp(bind.vaddr + bind.size, uint64_t {4096}) - first);
			} else {
				// (Its sequence again: the other lane's StampWrites can have stamped it before its work was recorded.)
				NoteWriteSeq(bind.vaddr, bind.size, seq, bind.size > (1u << 20u));
			}
		}
'''))

# LazyScanNow
edits.append((
r'''	if (m_bcollect_busy != 0u) PublishBoundCollectsUpTo(UINT64_MAX);
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return;
	m_scheduler.Wait(m_scheduler.CurrentTick());
''',
r'''	if (m_bcollect_busy != 0u) PublishBoundCollectsUpTo(UINT64_MAX);
	if (!m_bound_forced.Empty()) ProtectForced();
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return;
	m_scheduler.Wait(m_scheduler.CurrentTick());
'''))

# RecordLazyScan
edits.append((
r'''uint64_t BufferCache::RecordLazyScan() {
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return 0;
''',
r'''void BufferCache::ProtectForced() {
	m_bound_forced.ForEach([&](uint64_t begin, uint64_t end) {
		m_memory_tracker.ProtectWritten(begin, end - begin);
		g_diag_bcollect.forced_protected += (end - begin) / 4096u;
	});
	m_bound_forced = {};
}

uint64_t BufferCache::RecordLazyScan() {
	// (A signal without a collection in front of it: the pages writers without bits wrote are protected.)
	if (!m_bound_forced.Empty()) ProtectForced();
	if (m_lazy_pending.Empty() || !LazyProtectEnabled()) return 0;
'''))

# RecordBoundCollect: failure paths
edits.append((
r'''	if (m_write_track == nullptr || !LazyProtectEnabled() || BoundCollectOff()) {
		m_bound_pending = {}; // the write-tracking scan protects what was written
		return;
	}
''',
r'''	if (m_write_track == nullptr || !LazyProtectEnabled() || BoundCollectOff()) {
		m_bound_pending = {}; // the write-tracking scan protects what was written
		ProtectForced();
		return;
	}
'''))
edits.append((
r'''			g_diag_bcollect.no_slot++;
			return; // the bounds stay pending; the scan protects what they wrote
''',
r'''			g_diag_bcollect.no_slot++;
			ProtectForced();
			return; // the bounds stay pending; the scan protects what they wrote
'''))
edits.append((
r'''	entries.push_back({0u, 0u, 0u}); // the header: the staging slots taken
	slot->ranges.clear();
''',
r'''	entries.push_back({0u, 0u, 0u}); // the header: the staging slots taken
	slot->ranges.clear();
	slot->forced = {};
	const bool any_forced = !m_bound_forced.Empty();
'''))
edits.append((
r'''			for (const auto& [first, last]: untracked) {
				const auto page_first = Common::AlignDown(first, Page);
				const auto page_last  = Common::AlignUp(last, Page);
				take.Subtract(page_first, page_last - page_first);
				g_diag_bcollect.left_untracked += (page_last - page_first) / Page;
			}
			take.ForEach([&](uint64_t first, uint64_t last) {
''',
r'''			for (const auto& [first, last]: untracked) {
				const auto page_first = Common::AlignDown(first, Page);
				const auto page_last  = Common::AlignUp(last, Page);
				take.Subtract(page_first, page_last - page_first);
				g_diag_bcollect.left_untracked += (page_last - page_first) / Page;
				// (Forced pages are copied whole: what their bytes are does not matter.)
				if (any_forced) {
					m_bound_forced.ForEachInRange(page_first, page_last - page_first, [&](uint64_t f0, uint64_t f1) {
						take.Add(f0, f1 - f0);
						g_diag_bcollect.left_untracked -= (f1 - f0) / Page;
					});
				}
			}
			take.ForEach([&](uint64_t first, uint64_t last) {
'''))
edits.append((
r'''					entries.push_back({source, static_cast<uint32_t>(address >> 12u), 0u});
''',
r'''					const bool force = any_forced && m_bound_forced.Intersects(address, Page);
					entries.push_back({source, static_cast<uint32_t>(address >> 12u), force ? 1u : 0u});
					if (force) {
						slot->forced.Add(address, Page);
						g_diag_bcollect.forced_listed++;
					}
'''))
edits.append((
r'''	if (full) g_diag_bcollect.full++;
	m_bound_pending = std::move(left);
	const auto count = static_cast<uint32_t>(entries.size() - 1u);
	if (count == 0u) return;
''',
r'''	if (full) g_diag_bcollect.full++;
	m_bound_pending = std::move(left);
	// The forced pages this collection does not copy are protected: the label follows.
	if (any_forced) {
		slot->forced.ForEach([&](uint64_t begin, uint64_t end) { m_bound_forced.Subtract(begin, end - begin); });
		if (!m_bound_forced.Empty()) ProtectForced();
	}
	const auto count = static_cast<uint32_t>(entries.size() - 1u);
	if (count == 0u) return;
'''))

# Publish: forced pages without a copy are protected and stay
edits.append((
r'''	uint64_t    index   = 0;
	for (const auto& [begin, end]: slot.ranges) {
		for (uint64_t address = begin; address < end; address += Page, ++index) {
			const auto flag = flags[index];
			if (flag == 0u) continue;
''',
r'''	uint64_t    index   = 0;
	const bool  any_forced = !slot.forced.Empty();
	RangeSet    unsynced; // forced pages the pass had no staging slot for
	for (const auto& [begin, end]: slot.ranges) {
		for (uint64_t address = begin; address < end; address += Page, ++index) {
			const auto flag = flags[index];
			if (flag == 0u) {
				if (any_forced && slot.forced.Intersects(address, Page)) {
					m_memory_tracker.ProtectWritten(address, Page);
					unsynced.Add(address, Page);
					g_diag_bcollect.forced_protected++;
				}
				continue;
			}
'''))
edits.append((
r'''	if (m_bound_settle_off) return;
	// Settle: a listed page nothing wrote since the pass was recorded holds in guest memory what the GPU holds.
''',
r'''	if (m_bound_settle_off) return;
	// Settle: a listed page nothing wrote since the pass was recorded holds in guest memory what the GPU holds.
	// (A forced page was copied whole, whatever bytes of it are tracked.)
'''))
edits.append((
r'''	m_bound_pending.ForEachInRange(slot.begin, slot.end - slot.begin,
	                               [&](uint64_t begin, uint64_t end) { block(begin, end, g_diag_bcollect.kept_rebound); });
	for (const auto& open: m_bound_open) {
		for (const auto& bind: open) {
			if (bind.vaddr < slot.end && slot.begin < bind.vaddr + bind.size)
				block(bind.vaddr, bind.vaddr + bind.size, bind.bound ? g_diag_bcollect.kept_rebound : g_diag_bcollect.kept_writer);
		}
	}
''',
r'''	unsynced.ForEach([&](uint64_t begin, uint64_t end) { block(begin, end, g_diag_bcollect.overflow); });
	m_bound_pending.ForEachInRange(slot.begin, slot.end - slot.begin,
	                               [&](uint64_t begin, uint64_t end) { block(begin, end, g_diag_bcollect.kept_rebound); });
	for (const auto& open: m_bound_open) {
		for (const auto& bind: open) {
			if (bind.vaddr < slot.end && slot.begin < bind.vaddr + bind.size)
				block(bind.vaddr, bind.vaddr + bind.size,
				      bind.kind == 1u || bind.kind == 2u ? g_diag_bcollect.kept_rebound : g_diag_bcollect.kept_writer);
		}
	}
'''))
edits.append((
r'''	for (const auto& [begin, end]: pieces) {
		if (NewestLargeSeq(begin, end) > slot.seq) {
			g_diag_bcollect.kept_writer += (end - begin) / Page;
			continue;
		}
''',
r'''	for (const auto& [begin, end]: pieces) {
		// (Large marks, and the pages another untracked writer stamped: bounds have their own exact tests above.)
		bool newer = NewestLargeSeq(begin, end) > slot.seq || g_page_seq_floor > slot.seq;
		for (uint64_t page = begin >> 12u; !newer && page < end >> 12u; ++page)
			if (const auto found = g_page_seq.find(page); found != g_page_seq.end()) newer = found->second > slot.seq;
		if (newer) {
			g_diag_bcollect.kept_writer += (end - begin) / Page;
			continue;
		}
'''))
edits.append((
r'''				const auto keep = [&](uint64_t u0, uint64_t u1) {
					const auto page_first = Common::AlignDown(u0, Page);
					const auto page_last  = Common::AlignUp(u1, Page);
					take.Subtract(page_first, page_last - page_first);
					g_diag_bcollect.kept_untracked += (page_last - page_first) / Page;
				};
''',
r'''				const auto keep = [&](uint64_t u0, uint64_t u1) {
					const auto page_first = Common::AlignDown(u0, Page);
					const auto page_last  = Common::AlignUp(u1, Page);
					take.Subtract(page_first, page_last - page_first);
					g_diag_bcollect.kept_untracked += (page_last - page_first) / Page;
					if (any_forced) {
						slot.forced.ForEachInRange(page_first, page_last - page_first, [&](uint64_t f0, uint64_t f1) {
							f0 = std::max(f0, dirty_begin);
							f1 = std::min(f1, dirty_end);
							if (f0 >= f1) return;
							take.Add(f0, f1 - f0);
							g_diag_bcollect.kept_untracked -= (f1 - f0) / Page;
						});
					}
				};
'''))

# ObtainBuffer
edits.append((
r'''				if (open.empty() || open.back().vaddr != vaddr || open.back().size != size || open.back().bound != tracked_bound)
					open.push_back({vaddr, size, tracked_bound});
				if (open.size() > (size_t {1} << 16u)) {
					// A path that never stamps. Its bounds get no collection; nothing is settled any more.
					if (!m_bound_settle_off)
						std::fprintf(stderr, "[diag] bound collect: a lane's open bindings were never stamped; pages are no longer settled\n");
					m_bound_settle_off = true;
					open.clear();
				}
''',
r'''				const uint8_t kind = tracked_bound ? 1u : 0u;
				if (open.empty() || open.back().vaddr != vaddr || open.back().size != size || open.back().kind != kind)
					open.push_back({vaddr, size, kind});
				if (open.size() > (size_t {1} << 16u)) {
					// A path that never stamps. Its bounds get no collection; nothing is settled or forced any more.
					if (!m_bound_settle_off)
						std::fprintf(stderr, "[diag] bound collect: a lane's open bindings were never stamped; pages are no longer settled\n");
					m_bound_settle_off = true;
					for (const auto& bind: open)
						if (bind.kind == 2u) m_memory_tracker.ProtectWritten(bind.vaddr, bind.size);
					open.clear();
				}
'''))
edits.append((
r'''			if (!m_bound_lazy.Empty() && m_bound_lazy.Intersects(vaddr, size)) {
				const auto first = Common::AlignDown(vaddr, uint64_t {4096});
				const auto last  = Common::AlignUp(vaddr + size, uint64_t {4096});
				m_memory_tracker.ProtectWritten(first, last - first);
				m_bound_lazy.Subtract(first, last - first);
				m_lazy_ranges.Subtract(first, last - first);
				g_diag_lazy.bound_protects++;
				auto& other = g_diag_bound_others[g_diag_marking_program]; // [diag] who they are
				other.first++;
				other.second += size;
			}
			if (HonestLabelsEnabled() && size <= (uint64_t {4} << 20u)) m_unstamped_readback.emplace_back(vaddr, size);
''',
r'''			// A small one instead has its pages copied by the next collection whatever their bits say (m_bound_forced):
			// the chain's own shaders write the objects through bounds and through small exact buffers alike.
			constexpr uint64_t ForcedMax = uint64_t {64} << 10u;
			bool               forced    = false;
			if (!m_bound_lazy.Empty() && m_bound_lazy.Intersects(vaddr, size)) {
				auto& open = m_bound_open[g_gpu_thread_role & 1u];
				forced     = size <= ForcedMax && LazyProtectEnabled() && !BoundCollectOff() && !m_bound_settle_off &&
				             open.size() < (size_t {1} << 16u);
				if (forced) {
					if (open.empty() || open.back().vaddr != vaddr || open.back().size != size || open.back().kind != 2u)
						open.push_back({vaddr, size, 2u});
					g_diag_bcollect.forced_binds++;
				} else {
					const auto first = Common::AlignDown(vaddr, uint64_t {4096});
					const auto last  = Common::AlignUp(vaddr + size, uint64_t {4096});
					m_memory_tracker.ProtectWritten(first, last - first);
					m_bound_lazy.Subtract(first, last - first);
					m_lazy_ranges.Subtract(first, last - first);
					g_diag_lazy.bound_protects++;
					auto& other = g_diag_bound_others[g_diag_marking_program]; // [diag] who they are
					other.first++;
					other.second += size;
					if (LazyProtectEnabled() && open.size() < (size_t {1} << 16u)) open.push_back({vaddr, size, 3u});
				}
			}
			// (A forced one needs no label readback: the collection copies its pages.)
			if (!forced && HonestLabelsEnabled() && size <= (uint64_t {4} << 20u)) m_unstamped_readback.emplace_back(vaddr, size);
'''))

# diag line
edits.append((
r'''				             "free slot; %llu pages not listed (%llu with untracked bytes); %llu published early for a download; "
				             "%llu waits (%.1f ms)\n",
''',
r'''				             "free slot; %llu pages not listed (%llu with untracked bytes); %llu published early for a download; "
				             "%llu waits (%.1f ms); writers without bits: %llu bindings forced, %llu pages listed so, %llu protected instead\n",
'''))
edits.append((
r'''				             (unsigned long long)d.early, (unsigned long long)d.waits, d.wait_ms);
''',
r'''				             (unsigned long long)d.early, (unsigned long long)d.waits, d.wait_ms,
				             (unsigned long long)d.forced_binds, (unsigned long long)d.forced_listed,
				             (unsigned long long)d.forced_protected);
'''))
patch(C, edits)
print('done')
