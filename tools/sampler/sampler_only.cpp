// sampler <pid> <seconds> <symbol path> <tid> [tid...]
// Suspends each thread ~100 times a second, walks its stack and prints the hottest
// functions (self and inclusive) per thread.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <algorithm>
#pragma comment(lib, "dbghelp.lib")

static std::string Name(HANDLE process, DWORD64 address) {
	static std::map<DWORD64, std::string> cache;
	if (auto it = cache.find(address); it != cache.end()) return it->second;
	char buffer[sizeof(SYMBOL_INFO) + 512] {};
	auto* symbol         = reinterpret_cast<SYMBOL_INFO*>(buffer);
	symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
	symbol->MaxNameLen   = 511;
	DWORD64     displacement = 0;
	std::string name;
	if (SymFromAddr(process, address, &displacement, symbol)) {
		name = symbol->Name;
	} else {
		IMAGEHLP_MODULE64 module {};
		module.SizeOfStruct = sizeof(module);
		if (SymGetModuleInfo64(process, address, &module))
			name = std::string(module.ModuleName) + "!?";
		else
			name = "<guest or jit>";
	}
	return cache[address] = name;
}

static const char* g_focus = nullptr; // [focus] callers of this function, 3 frames up
static const char* g_only  = nullptr; // SAMPLER_ONLY: count only samples with this function on the stack

struct Counts {
	std::map<std::string, int> self, inclusive, callers, children;
	int                        samples = 0;
};

int main(int argc, char** argv) {
	if (argc < 5) return 1;
	if (const char* focus = std::getenv("SAMPLER_FOCUS")) g_focus = focus;
	if (const char* only = std::getenv("SAMPLER_ONLY")) g_only = only;
	int total_samples = 0;
	const DWORD pid     = std::strtoul(argv[1], nullptr, 10);
	const int   seconds = std::atoi(argv[2]);
	HANDLE      process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
	if (!process) return 2;
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
	if (!SymInitialize(process, argv[3], TRUE)) return 3;
	std::vector<std::pair<DWORD, HANDLE>> threads;
	for (int i = 4; i < argc; ++i) {
		DWORD  tid = std::strtoul(argv[i], nullptr, 10);
		HANDLE h   = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
		if (h) threads.emplace_back(tid, h);
	}
	std::map<DWORD, Counts> counts;
	const auto end = GetTickCount64() + seconds * 1000ull;
	while (GetTickCount64() < end) {
		for (auto [tid, h]: threads) {
			if (SuspendThread(h) == static_cast<DWORD>(-1)) continue;
			CONTEXT context {};
			context.ContextFlags = CONTEXT_FULL;
			std::vector<DWORD64> frames;
			if (GetThreadContext(h, &context)) {
				STACKFRAME64 frame {};
				frame.AddrPC    = {context.Rip, 0, AddrModeFlat};
				frame.AddrFrame = {context.Rbp, 0, AddrModeFlat};
				frame.AddrStack = {context.Rsp, 0, AddrModeFlat};
				for (int depth = 0; depth < 160; ++depth) {
					if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, h, &frame, &context, nullptr,
					                 SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
					    frame.AddrPC.Offset == 0)
						break;
					frames.push_back(frame.AddrPC.Offset);
				}
			}
			ResumeThread(h);
			if (frames.empty()) continue;
			++total_samples;
			if (g_only) {
				bool found = false;
				for (auto f: frames)
					if (Name(process, f).find(g_only) != std::string::npos) { found = true; break; }
				if (!found) continue;
			}
			auto& c = counts[tid];
			++c.samples;
			c.self[Name(process, frames[0])]++;
			if (g_focus) {
				for (size_t i = 0; i < frames.size(); ++i) {
					if (Name(process, frames[i]).find(g_focus) == std::string::npos) continue;
					std::string path;
					for (size_t j = i + 1; j < frames.size() && j <= i + 9; ++j) { auto n = Name(process, frames[j]); auto k = n.rfind("::", n.find("<") == std::string::npos ? std::string::npos : n.find("<")); path += " <- " + (k == std::string::npos ? n.substr(0, 40) : n.substr(k + 2, 40)); }
					c.callers[path]++;
					std::string kids;
					for (size_t j = i; j-- > 0 && i - j <= 3;) kids += (kids.empty() ? "" : " -> ") + Name(process, frames[j]).substr(0, 70);
					c.children[kids.empty() ? "<self>" : kids]++;
					break;
				}
			}
			std::set<std::string> seen;
			for (auto f: frames) {
				auto n = Name(process, f);
				if (seen.insert(n).second) c.inclusive[n]++;
			}
		}
		Sleep(10);
	}
	for (auto& [tid, c]: counts) {
		auto print = [&](const char* title, const std::map<std::string, int>& m, int top) {
			std::vector<std::pair<int, std::string>> v;
			for (auto& [n, k]: m) v.emplace_back(k, n);
			std::sort(v.rbegin(), v.rend());
			std::printf("  %s:\n", title);
			for (int i = 0; i < top && i < static_cast<int>(v.size()); ++i)
				std::printf("    %5.1f%%  %.150s\n", 100.0 * v[i].first / c.samples, v[i].second.c_str());
		};
		std::printf("thread %lu: %d samples%s%s (all threads, all samples: %d)\n", tid, c.samples, g_only ? " with " : "",
		            g_only ? g_only : "", total_samples);
		print("self", c.self, 30);
		print("inclusive", c.inclusive, 70);
		if (g_focus) print("callers of focus", c.callers, 12);
		if (g_focus) print("callees of focus (3 deep)", c.children, 40);
	}
	return 0;
}
