# 12-26: [diag] KYTY_DIAG_ORDER=1: with two execution lanes in free order, does a queue ever run a shader access AHEAD
# of an OLDER conflicting shader access of the other queue? (The conflict model takes it that the game orders its two
# queues itself; this measures it.) Per 4 KiB page and guest queue: the newest operation sequence that read / wrote it.
import sys
root = 'C:/Dev/KytyPS5/src/'

def load(rel):
    data = open(root + rel, 'rb').read()
    return data.decode('utf-8').replace('\r\n', '\n'), b'\r\n' in data

def sub(text, rel, old, new, count=1):
    if text.count(old) != count:
        print('MISMATCH', rel, text.count(old), repr(old[:90])); sys.exit(1)
    return text.replace(old, new)

rel = 'graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.cpp'
t, crlf = load(rel)

CHECK = r'''// [diag] KYTY_DIAG_ORDER=1 (two execution lanes): shader accesses of one guest queue that execute AFTER a newer
// conflicting shader access of the other queue (the newer operation ran ahead). The conflict model above takes it that
// the game itself orders what its two queues share; in free order the emulator relies on that too. Per 4 KiB page and
// queue: the newest operation sequence that read and that wrote it (direct-mapped, a page of another address evicts).
namespace {
struct OrderEntry {
	uint64_t page = ~uint64_t {0}, read = 0, write = 0;
};
constexpr uint64_t OrderSlots = uint64_t {1} << 20u;
std::array<std::vector<OrderEntry>, 2> g_order_pages;
std::array<uint64_t, 2>                g_order_any_read {}, g_order_any_write {};
struct OrderDiag {
	uint64_t checked = 0, large = 0, write_after_read = 0, write_after_write = 0, read_after_write = 0;
	uint64_t write_after_any_read = 0, any_write_after = 0, any_read_after_write = 0, max_distance = 0;
	std::string examples;
	uint32_t    example_count = 0;
	int64_t     last          = 0;
} g_order_diag;
bool OrderCheckOn() {
	static const bool on = [] {
		const char* value = std::getenv("KYTY_DIAG_ORDER");
		return value != nullptr && value[0] == '1';
	}();
	return on;
}
void OrderReport() {
	auto& d = g_order_diag;
	const auto now = Common::CoarseNowNs();
	if (now - d.last < 2'000'000'000ll) return;
	d.last = now;
	std::fprintf(stderr,
	             "[diag] order check 2s: %llu shader accesses of bound ranges (%llu over 1 MiB, first 256 pages only); ran BEHIND a "
	             "newer access of the other queue: %llu writes behind a read, %llu writes behind a write, %llu reads behind a write "
	             "(newest by up to %llu operations); by address: %llu bound writes behind a newer reader by address, %llu writers by "
	             "address behind any newer access, %llu readers by address behind a newer write%s\n",
	             static_cast<unsigned long long>(d.checked), static_cast<unsigned long long>(d.large),
	             static_cast<unsigned long long>(d.write_after_read), static_cast<unsigned long long>(d.write_after_write),
	             static_cast<unsigned long long>(d.read_after_write), static_cast<unsigned long long>(d.max_distance),
	             static_cast<unsigned long long>(d.write_after_any_read), static_cast<unsigned long long>(d.any_write_after),
	             static_cast<unsigned long long>(d.any_read_after_write), d.examples.c_str());
	const auto last = d.last;
	d               = {};
	d.last          = last;
}
// The queue and the sequence of the operation that is executing (false: none, or not a lane's operation).
bool OrderNow(int& lane, uint64_t& sequence) {
	if (!OrderCheckOn()) return false;
	sequence = GpuOperationSequence();
	if (sequence == 0u) return false;
	const auto queue = DiagCurrentGuestQueue();
	if (queue < 0) return false;
	lane = queue > 0 ? 1 : 0;
	return true;
}
void OrderCheck(uint64_t vaddr, uint64_t size, bool write) {
	int      lane     = 0;
	uint64_t sequence = 0;
	if (size == 0u || !OrderNow(lane, sequence)) return;
	auto& own   = g_order_pages[static_cast<size_t>(lane)];
	auto& other = g_order_pages[static_cast<size_t>(1 - lane)];
	if (own.empty()) own.resize(OrderSlots);
	if (other.empty()) other.resize(OrderSlots);
	auto& d = g_order_diag;
	d.checked++;
	const auto first = vaddr >> 12u;
	auto       last  = (vaddr + size - 1u) >> 12u;
	if (last - first >= 256u) {
		last = first + 255u;
		d.large++;
	}
	uint64_t behind_read = 0, behind_write = 0; // the newest sequence of the other queue this access is behind
	for (uint64_t page = first; page <= last; ++page) {
		const auto& theirs = other[page & (OrderSlots - 1u)];
		if (theirs.page == page) {
			if (theirs.write > sequence) behind_write = std::max(behind_write, theirs.write);
			if (write && theirs.read > sequence) behind_read = std::max(behind_read, theirs.read);
		}
		auto& mine = own[page & (OrderSlots - 1u)];
		if (mine.page != page) mine = {page, 0, 0};
		(write ? mine.write : mine.read) = std::max(write ? mine.write : mine.read, sequence);
	}
	if (behind_write != 0u) (write ? d.write_after_write : d.read_after_write)++;
	if (behind_read != 0u) d.write_after_read++;
	if (write && g_order_any_read[static_cast<size_t>(1 - lane)] > sequence) d.write_after_any_read++;
	if (!write && g_order_any_write[static_cast<size_t>(1 - lane)] > sequence) d.any_read_after_write += 0; // (see OrderCheckAnywhere)
	if (const auto newest = std::max(behind_read, behind_write); newest != 0u) {
		d.max_distance = std::max(d.max_distance, newest - sequence);
		if (d.example_count < 4u) {
			d.example_count++;
			d.examples += fmt::format("; [queue {} op {} {} 0x{:x}+0x{:x} behind the other queue's {} op {}]", lane, sequence,
			                          write ? "writes" : "reads", vaddr, size, behind_write != 0u ? "write" : "read", newest);
		}
	}
	OrderReport();
}
void OrderCheckAnywhere(bool write) {
	int      lane     = 0;
	uint64_t sequence = 0;
	if (!OrderNow(lane, sequence)) return;
	auto& d = g_order_diag;
	const auto o = static_cast<size_t>(1 - lane);
	if (write) {
		if (g_order_any_read[o] > sequence || g_order_any_write[o] > sequence) d.any_write_after++;
		g_order_any_write[static_cast<size_t>(lane)] = std::max(g_order_any_write[static_cast<size_t>(lane)], sequence);
	} else {
		if (g_order_any_write[o] > sequence) d.any_read_after_write++;
		g_order_any_read[static_cast<size_t>(lane)] = std::max(g_order_any_read[static_cast<size_t>(lane)], sequence);
	}
	OrderReport();
}
} // namespace

'''

t = sub(t, rel, '// A range bound to a shader.\nvoid SetOverlapHostLane(int lane) {\n',
        CHECK + '// A range bound to a shader.\nvoid SetOverlapHostLane(int lane) {\n')
t = sub(t, rel,
        'void OverlapNoteBuffer(uint64_t vaddr, uint64_t size, bool write) {\n',
        'void OverlapNoteBuffer(uint64_t vaddr, uint64_t size, bool write) {\n\tOrderCheck(vaddr, size, write); // [diag]\n')
t = sub(t, rel,
        'void OverlapNoteAnywhere(bool write) {\n',
        'void OverlapNoteAnywhere(bool write) {\n\tOrderCheckAnywhere(write); // [diag]\n')
if crlf: t = t.replace('\n', '\r\n')
open(root + rel, 'wb').write(t.encode('utf-8'))
print('ok')
