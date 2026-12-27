import io
root = 'C:/Dev/KytyPS5/src/graphics/'
def crlf(t): return t.replace('\r\n', '\n').replace('\n', '\r\n')
class F:
    def __init__(self, path):
        self.path = root + path
        self.s = io.open(self.path, encoding='utf-8', newline='').read()
        assert '\r\n' in self.s
    def rep(self, old, new, count=1):
        old, new = crlf(old), crlf(new)
        assert self.s.count(old) == count, (self.path, self.s.count(old), old[:90])
        self.s = self.s.replace(old, new)
    def save(self):
        io.open(self.path, 'w', encoding='utf-8', newline='').write(self.s)

# ---------------------------------------------------------------- SrtWalker.h
h = F('shader/recompiler/ir/passes/SrtWalker.h')
assert 'SrtWalkerAccessLog' not in h.s
h.rep(r'''bool WalkedImageActive(const ResourcePlan& plan, uint32_t image);
''', r'''bool WalkedImageActive(const ResourcePlan& plan, uint32_t image);
// While set (per thread; null to end), the four readers above append what they read of the scratch
// (byte offset, bytes). The scratch itself as bytes (the override of this thread, if one is set).
void           SrtWalkerAccessLog(std::vector<std::pair<uint32_t, uint32_t>>* log);
const uint8_t* SrtWalkerScratchBytes(const ResourcePlan& plan);
''')
h.save()

# -------------------------------------------------------------- SrtWalker.cpp
c = F('shader/recompiler/ir/passes/SrtWalker.cpp')
c.rep(r'''bool WalkedValue(const ResourcePlan& plan, Value value, uint32_t& result) {
	value = value.Resolve();''', r'''namespace {
thread_local std::vector<std::pair<uint32_t, uint32_t>>* t_walk_access = nullptr;
} // namespace

void SrtWalkerAccessLog(std::vector<std::pair<uint32_t, uint32_t>>* log) {
	t_walk_access = log;
}

const uint8_t* SrtWalkerScratchBytes(const ResourcePlan& plan) {
	return Scratch(plan);
}

bool WalkedValue(const ResourcePlan& plan, Value value, uint32_t& result) {
	value = value.Resolve();''')
c.rep(r'''	EXIT_IF(inst->WalkOutput() == UINT32_MAX);
	std::memcpy(&bits, Scratch(plan) + OutputOffset(plan) + inst->WalkOutput() * 8u, sizeof(bits));''',
r'''	EXIT_IF(inst->WalkOutput() == UINT32_MAX);
	if (t_walk_access != nullptr) t_walk_access->emplace_back(OutputOffset(plan) + inst->WalkOutput() * 8u, 8u);
	std::memcpy(&bits, Scratch(plan) + OutputOffset(plan) + inst->WalkOutput() * 8u, sizeof(bits));''')
c.rep(r'''	if (source >= plan.descriptor_sources.size()) return false;
	std::array<uint32_t, 9> words {};
	std::memcpy(words.data(), Scratch(plan) + source * DescriptorStride, DescriptorStride);''',
r'''	if (source >= plan.descriptor_sources.size()) return false;
	if (t_walk_access != nullptr) t_walk_access->emplace_back(source * DescriptorStride, DescriptorStride);
	std::array<uint32_t, 9> words {};
	std::memcpy(words.data(), Scratch(plan) + source * DescriptorStride, DescriptorStride);''')
c.rep(r'''bool WalkedActive(const ResourcePlan& plan, uint32_t source) {
	return Scratch(plan)[ActiveOffset(plan) + source] != 0u;''',
r'''bool WalkedActive(const ResourcePlan& plan, uint32_t source) {
	if (t_walk_access != nullptr) t_walk_access->emplace_back(ActiveOffset(plan) + source, 1u);
	return Scratch(plan)[ActiveOffset(plan) + source] != 0u;''')
c.rep(r'''bool WalkedImageActive(const ResourcePlan& plan, uint32_t image) {
	return Scratch(plan)[ActiveOffset(plan) + plan.descriptor_sources.size() + image] != 0u;''',
r'''bool WalkedImageActive(const ResourcePlan& plan, uint32_t image) {
	if (t_walk_access != nullptr)
		t_walk_access->emplace_back(ActiveOffset(plan) + static_cast<uint32_t>(plan.descriptor_sources.size()) + image, 1u);
	return Scratch(plan)[ActiveOffset(plan) + plan.descriptor_sources.size() + image] != 0u;''')
c.save()

# ------------------------------------------------- ResourceMaterialization.h
mh = F('shader/recompiler/ir/passes/ResourceMaterialization.h')
mh.rep(r'''// Applies an already-derived specialization to native IR before layout and emission.''',
r'''// A frame of the guest ended (a flip): what MaterializeResources kept for reuse within the frame is void.
void MaterializeFrameEnd();

// Applies an already-derived specialization to native IR before layout and emission.''')
mh.save()

# ------------------------------------------------ ResourceMaterialization.cpp
m = F('shader/recompiler/ir/passes/ResourceMaterialization.cpp')
assert 'ReuseScope' not in m.s
m.rep(r'''bool MaterializeImpl(const ResourcePlan& program, const SrtRuntime& runtime,
                     ResourceSnapshot& snapshot, ResourceSpecialization& specialization,
                     const SrtPrewalk* prewalk, ResourcePremat* take, ResourcePremat* make) {''',
r'''// Reuse of the image and sampler sections within a frame. Opt-in: the file C:/Dev/kyty_reuse_on (looked
// at every 2 s); with C:/Dev/kyty_reuse_verify the sections are evaluated anyway and compared with what
// would have been reused ("[diag] section reuse 2s").
// A lookup whose sections are evaluated on this thread records what those sections read of the walk's
// scratch (SrtWalkerAccessLog) and what they produced: the image and sampler descriptors, their
// specialization, the mapping words they appended to the flat data and the reads they captured. A later
// lookup of the same plan IN THE SAME FRAME whose scratch holds the same bytes at those places takes the
// results instead. The check is exact for everything the sections take from the walk; what it assumes is
// that the tables they read in guest memory do not change between two lookups of one frame.
std::atomic<uint32_t> g_reuse_frame {1};

uint32_t ReuseMode() { // 0 off, 1 reuse, 2 verify
	static std::atomic<int64_t>  checked {0};
	static std::atomic<uint32_t> mode {0};
	if (const auto now = Common::CoarseNowNs(); now - checked.load(std::memory_order_relaxed) > 2'000'000'000ll) {
		checked.store(now, std::memory_order_relaxed);
		mode.store(std::filesystem::exists("C:/Dev/kyty_reuse_verify") ? 2u : std::filesystem::exists("C:/Dev/kyty_reuse_on") ? 1u : 0u,
		           std::memory_order_relaxed);
	}
	return mode.load(std::memory_order_relaxed);
}

struct ReuseEntry {
	uint32_t                frame = 0;
	uint64_t                shader_hash = 0;
	size_t                  images_count = 0, samplers_count = 0, sources_count = 0, scratch_bytes = 0, flat_before = 0;
	std::array<uint32_t, 3> workgroup_counts {};
	bool                    capture = false;
	const void*             heap    = nullptr;
	std::vector<std::pair<uint32_t, uint32_t>> accesses; // scratch byte offset, bytes
	std::vector<uint8_t>                       bytes;    // what was there
	std::vector<DescriptorValue>                images, samplers;
	std::vector<ResourceSpecialization::Image>   image_specialization;
	std::vector<ResourceSpecialization::Sampler> sampler_specialization;
	std::vector<uint32_t>                        flat_tail;
	std::vector<std::pair<uint64_t, uint64_t>>   reads_tail;
};
struct ReusePlan {
	std::vector<ReuseEntry> entries;
	uint32_t                next = 0;
};
constexpr size_t ReuseEntriesPerPlan = 8;
constexpr size_t ReuseMaxAccesses    = 4096;
thread_local std::unordered_map<const void*, ReusePlan> t_reuse_plans; // by the plan's walker code

struct ReuseDiag {
	uint64_t eligible = 0, reused = 0, recorded = 0, verified = 0, too_long = 0, replaced = 0;
	std::array<uint64_t, 6> mismatch {}; // lookups, images, samplers, specialization, flat, reads
	uint32_t printed = 0;
	std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
thread_local ReuseDiag t_reuse_diag;

struct ReuseScope {
	const ResourcePlan&     program;
	ResourceSnapshot&       snapshot;
	ResourceSpecialization& specialization;
	uint32_t                mode      = 0;
	bool                    recording = false;
	ReusePlan*              plan      = nullptr;
	ReuseEntry*             candidate = nullptr;
	size_t                  flat_before = 0, reads_before = 0, scratch_bytes = 0;
	std::array<uint32_t, 3> workgroup_counts {};
	bool                    capture = false;
	const void*             heap    = nullptr;

	ReuseScope(const ResourcePlan& program_, ResourceSnapshot& snapshot_, ResourceSpecialization& specialization_)
	    : program(program_), snapshot(snapshot_), specialization(specialization_) {}
	~ReuseScope() {
		if (recording) SrtWalkerAccessLog(nullptr);
	}
	static std::vector<std::pair<uint32_t, uint32_t>>& Log() {
		thread_local std::vector<std::pair<uint32_t, uint32_t>> log;
		return log;
	}

	// True: the sections' results are in place.
	bool Begin(bool eligible, const std::array<uint32_t, 3>& counts, bool capture_reads, const void* image_heap) {
		mode = eligible ? ReuseMode() : 0u;
		if (mode == 0u) return false;
		const auto* scratch = SrtWalkerScratchBytes(program);
		if (program.srt_code == nullptr || scratch != reinterpret_cast<const uint8_t*>(program.srt_scratch.data())) {
			mode = 0u;
			return false;
		}
		auto& d = t_reuse_diag;
		if (const auto now = std::chrono::steady_clock::now(); now - d.last > std::chrono::seconds(2)) {
			std::fprintf(stderr, "[diag] section reuse 2s: mode %u, %llu eligible lookups: %llu reused, %llu recorded, %llu verified "
			             "the same, %llu differed (images %llu, samplers %llu, specialization %llu, flat words %llu, reads %llu), "
			             "%llu with too many reads, %llu entries replaced; %zu plans\n",
			             mode, (unsigned long long)d.eligible, (unsigned long long)d.reused, (unsigned long long)d.recorded,
			             (unsigned long long)d.verified, (unsigned long long)d.mismatch[0], (unsigned long long)d.mismatch[1],
			             (unsigned long long)d.mismatch[2], (unsigned long long)d.mismatch[3], (unsigned long long)d.mismatch[4],
			             (unsigned long long)d.mismatch[5], (unsigned long long)d.too_long, (unsigned long long)d.replaced,
			             t_reuse_plans.size());
			const auto printed = d.printed;
			d         = {};
			d.printed = printed;
			d.last    = now;
		}
		d.eligible++;
		const auto frame = g_reuse_frame.load(std::memory_order_relaxed);
		plan             = &t_reuse_plans[program.srt_code.get()];
		flat_before      = snapshot.flattened_srt.size();
		reads_before     = snapshot.specialization_reads.size();
		scratch_bytes    = program.srt_scratch.size() * sizeof(uint64_t);
		workgroup_counts = counts;
		capture          = capture_reads;
		heap             = image_heap;
		for (auto& entry: plan->entries) {
			if (entry.frame != frame || entry.shader_hash != program.shader_hash || entry.images_count != program.info.images.size() ||
			    entry.samplers_count != program.info.samplers.size() || entry.sources_count != program.descriptor_sources.size() ||
			    entry.scratch_bytes != scratch_bytes || entry.flat_before != flat_before || entry.workgroup_counts != counts ||
			    entry.capture != capture_reads || entry.heap != image_heap)
				continue;
			bool   same = true;
			size_t at   = 0;
			for (const auto [offset, bytes]: entry.accesses) {
				if (std::memcmp(scratch + offset, entry.bytes.data() + at, bytes) != 0) {
					same = false;
					break;
				}
				at += bytes;
			}
			if (same) {
				candidate = &entry;
				break;
			}
		}
		if (candidate != nullptr && mode == 1u) {
			snapshot.images             = candidate->images;
			snapshot.samplers           = candidate->samplers;
			specialization.images       = candidate->image_specialization;
			specialization.samplers     = candidate->sampler_specialization;
			snapshot.flattened_srt.insert(snapshot.flattened_srt.end(), candidate->flat_tail.begin(), candidate->flat_tail.end());
			snapshot.specialization_reads.insert(snapshot.specialization_reads.end(), candidate->reads_tail.begin(),
			                                     candidate->reads_tail.end());
			d.reused++;
			return true;
		}
		// Evaluated here: the sections resolve their selector keys themselves, so that every read of the
		// walk they depend on is in the log (the buffers' section may have resolved the same keys before).
		for (auto& keys: program.selector_keys) keys.resolved = false;
		Log().clear();
		SrtWalkerAccessLog(&Log());
		recording = true;
		return false;
	}

	void End(bool built) {
		if (!recording) return;
		SrtWalkerAccessLog(nullptr);
		recording = false;
		if (!built) return;
		auto& d   = t_reuse_diag;
		auto& log = Log();
		std::ranges::sort(log);
		log.erase(std::unique(log.begin(), log.end()), log.end());
		if (log.size() > ReuseMaxAccesses) {
			d.too_long++;
			return;
		}
		for (const auto [offset, bytes]: log)
			if (size_t {offset} + bytes > scratch_bytes) return;
		const auto flat_tail  = std::span(snapshot.flattened_srt).subspan(std::min(flat_before, snapshot.flattened_srt.size()));
		const auto reads_tail = std::span(snapshot.specialization_reads).subspan(std::min(reads_before, snapshot.specialization_reads.size()));
		if (snapshot.flattened_srt.size() < flat_before || snapshot.specialization_reads.size() < reads_before) return;
		if (candidate != nullptr) {
			// Verify: what would have been reused against what the evaluation gave.
			const bool images   = candidate->images == snapshot.images;
			const bool samplers = candidate->samplers == snapshot.samplers;
			const bool special  = candidate->image_specialization == specialization.images &&
			                      candidate->sampler_specialization == specialization.samplers;
			const bool flat     = std::ranges::equal(candidate->flat_tail, flat_tail);
			const bool reads    = std::ranges::equal(candidate->reads_tail, reads_tail);
			if (images && samplers && special && flat && reads) {
				d.verified++;
				return;
			}
			d.mismatch[0]++;
			d.mismatch[1] += images ? 0u : 1u;
			d.mismatch[2] += samplers ? 0u : 1u;
			d.mismatch[3] += special ? 0u : 1u;
			d.mismatch[4] += flat ? 0u : 1u;
			d.mismatch[5] += reads ? 0u : 1u;
			if (d.printed < 24u) {
				++d.printed;
				std::fprintf(stderr, "[diag] section reuse differs: shader 0x%016llx stage %d, %zu images %zu samplers, %zu reads of "
				             "the walk; differs:%s%s%s%s%s; flat tail %zu -> %zu words, reads tail %zu -> %zu\n",
				             (unsigned long long)program.shader_hash, static_cast<int>(program.stage), snapshot.images.size(),
				             snapshot.samplers.size(), log.size(), images ? "" : " images", samplers ? "" : " samplers",
				             special ? "" : " specialization", flat ? "" : " flat", reads ? "" : " reads",
				             candidate->flat_tail.size(), flat_tail.size(), candidate->reads_tail.size(), reads_tail.size());
			}
		}
		ReuseEntry* entry = candidate;
		if (entry == nullptr) {
			if (plan->entries.size() < ReuseEntriesPerPlan) {
				entry = &plan->entries.emplace_back();
			} else {
				// A stale entry first, else round robin.
				const auto frame = g_reuse_frame.load(std::memory_order_relaxed);
				for (auto& old: plan->entries)
					if (old.frame != frame) {
						entry = &old;
						break;
					}
				if (entry == nullptr) {
					entry = &plan->entries[plan->next++ % ReuseEntriesPerPlan];
					d.replaced++;
				}
			}
		}
		entry->frame            = g_reuse_frame.load(std::memory_order_relaxed);
		entry->shader_hash      = program.shader_hash;
		entry->images_count     = program.info.images.size();
		entry->samplers_count   = program.info.samplers.size();
		entry->sources_count    = program.descriptor_sources.size();
		entry->scratch_bytes    = scratch_bytes;
		entry->flat_before      = flat_before;
		entry->workgroup_counts = workgroup_counts;
		entry->capture          = capture;
		entry->heap             = heap;
		entry->accesses.assign(log.begin(), log.end());
		entry->bytes.clear();
		const auto* scratch = SrtWalkerScratchBytes(program);
		for (const auto [offset, bytes]: log) entry->bytes.insert(entry->bytes.end(), scratch + offset, scratch + offset + bytes);
		entry->images                 = snapshot.images;
		entry->samplers               = snapshot.samplers;
		entry->image_specialization   = specialization.images;
		entry->sampler_specialization = specialization.samplers;
		entry->flat_tail.assign(flat_tail.begin(), flat_tail.end());
		entry->reads_tail.assign(reads_tail.begin(), reads_tail.end());
		d.recorded++;
	}
};

bool MaterializeImpl(const ResourcePlan& program, const SrtRuntime& runtime,
                     ResourceSnapshot& snapshot, ResourceSpecialization& specialization,
                     const SrtPrewalk* prewalk, ResourcePremat* take, ResourcePremat* make) {''')

m.rep(r'''	if (making) make->buffers = eval_buffers;
	diag_scope.Section(1);
	if (diag_scope.on) diag_scope.g_diag_mat.images += program.info.images.size();''',
r'''	if (making) make->buffers = eval_buffers;
	diag_scope.Section(1);
	// The image and sampler sections, when both are evaluated here: reused within a frame (see ReuseScope).
	ReuseScope reuse(program, snapshot, specialization);
	if (reuse.Begin(!making && (take == nullptr || (!take->images && !take->samplers)), observed.workgroup_counts, capture_reads,
	                runtime.image_heap)) {
		diag_scope.Section(2);
		diag_scope.Section(3);
		snapshot.user_data.assign(runtime.user_data.begin(), runtime.user_data.end());
		diag_scope.Section(4);
		return true;
	}
	if (diag_scope.on) diag_scope.g_diag_mat.images += program.info.images.size();''')

m.rep(r'''	const bool built = (take_images && take_samplers && take->built) || BuildResourceSpecialization(program, snapshot, specialization);
	diag_scope.Section(4);
	return built;
}
} // namespace''',
r'''	const bool built = (take_images && take_samplers && take->built) || BuildResourceSpecialization(program, snapshot, specialization);
	reuse.End(built);
	diag_scope.Section(4);
	return built;
}
} // namespace

void MaterializeFrameEnd() {
	g_reuse_frame.fetch_add(1, std::memory_order_relaxed);
}''')
m.save()

# ------------------------------------------------------------ pipelineCache.cpp
p = F('host_gpu/renderer/pipeline/pipelineCache.cpp')
p.rep(r'''	DiagReuseFrame();
	if (!DiagRepeatOn()) return;''',
r'''	DiagReuseFrame();
	ShaderRecompiler::IR::MaterializeFrameEnd();
	if (!DiagRepeatOn()) return;''')
p.save()
print('patched')
