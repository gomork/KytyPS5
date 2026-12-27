import io
path = 'C:/Dev/KytyPS5/src/graphics/shader/recompiler/ir/passes/ResourceMaterialization.cpp'
s = io.open(path, encoding='utf-8', newline='').read()
def crlf(t): return t.replace('\r\n', '\n').replace('\n', '\r\n')
def rep(old, new):
    global s
    old, new = crlf(old), crlf(new)
    assert s.count(old) == 1, (s.count(old), old[:90])
    s = s.replace(old, new)

rep(r'''struct ReusePlan {
	std::vector<ReuseEntry> entries;
	uint32_t                next = 0;
};''', r'''struct ReusePlan {
	std::vector<ReuseEntry> entries;
	uint32_t                next   = 0;
	uint8_t                 tables = 0; // 1: no image or sampler of the plan comes from a table, 2: one does
};''')

rep(r'''	uint64_t eligible = 0, reused = 0, recorded = 0, verified = 0, too_long = 0, replaced = 0;''',
    r'''	uint64_t eligible = 0, reused = 0, recorded = 0, verified = 0, too_long = 0, replaced = 0, direct = 0;''')
rep(r'''	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
thread_local ReuseDiag t_reuse_diag;''', r'''	int64_t  last = Common::CoarseNowNs();
};
thread_local ReuseDiag t_reuse_diag;''')

rep(r'''		if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] section reuse 2s: mode %u, %llu eligible lookups: %llu reused, %llu recorded, %llu verified "
			             "the same, %llu differed (images %llu, samplers %llu, specialization %llu, flat words %llu, reads %llu), "
			             "%llu with too many reads, %llu entries replaced; %zu plans\n",
			             mode, (unsigned long long)d.eligible, (unsigned long long)d.reused, (unsigned long long)d.recorded,''',
    r'''		if (const auto now = Common::CoarseNowNs(); now - d.last > 2'000'000'000ll) {
			std::fprintf(stderr, "[diag] section reuse 2s: mode %u, %llu lookups without tables left alone, %llu eligible lookups: "
			             "%llu reused, %llu recorded, %llu verified "
			             "the same, %llu differed (images %llu, samplers %llu, specialization %llu, flat words %llu, reads %llu), "
			             "%llu with too many reads, %llu entries replaced; %zu plans\n",
			             mode, (unsigned long long)d.direct, (unsigned long long)d.eligible, (unsigned long long)d.reused,
			             (unsigned long long)d.recorded,''')

rep(r'''		d.eligible++;
		const auto frame = g_reuse_frame.load(std::memory_order_relaxed);
		plan             = &t_reuse_plans[program.srt_code.get()];''',
    r'''		plan = &t_reuse_plans[program.srt_code.get()];
		if (plan->tables == 0u) {
			// Only sections that read tables cost more than looking them up here.
			const auto table = [&](uint32_t source) {
				return source < program.descriptor_sources.size() && program.descriptor_sources[source].indirect_descriptor.has_value();
			};
			const bool any = std::ranges::any_of(program.info.images, [&](const auto& image) { return table(image.source); }) ||
			                 std::ranges::any_of(program.info.samplers, [&](const auto& sampler) { return table(sampler.source); });
			plan->tables = any ? 2u : 1u;
		}
		if (plan->tables == 1u) {
			d.direct++;
			mode = 0u;
			return false;
		}
		d.eligible++;
		const auto frame = g_reuse_frame.load(std::memory_order_relaxed);''')

rep(r'''			if (same) {
				candidate = &entry;
				break;
			}
		}''', r'''			if (same) {
				// The entry that hit goes first: most lookups of a plan repeat its last input.
				if (&entry != &plan->entries.front()) std::swap(entry, plan->entries.front());
				candidate = &plan->entries.front();
				break;
			}
		}''')

rep(r'''		for (const auto [offset, bytes]: log)
			if (size_t {offset} + bytes > scratch_bytes) return;''',
    r'''		for (const auto [offset, bytes]: log)
			if (size_t {offset} + bytes > scratch_bytes) return;
		// Ranges that touch or overlap become one (fewer compares at a lookup).
		{
			size_t kept = 0;
			for (size_t i = 0; i < log.size(); ++i) {
				if (kept != 0u && log[i].first <= log[kept - 1u].first + log[kept - 1u].second) {
					const auto end       = std::max(log[kept - 1u].first + log[kept - 1u].second, log[i].first + log[i].second);
					log[kept - 1u].second = end - log[kept - 1u].first;
				} else {
					log[kept++] = log[i];
				}
			}
			log.resize(kept);
		}''')
io.open(path, 'w', encoding='utf-8', newline='').write(s)
print('patched')
