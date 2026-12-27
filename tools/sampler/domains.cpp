// domains <pid> <seconds> <symbol path> <tid> [tid...]
// 12-25: samples the given threads ~100 times a second (as sampler.cpp) and, for the execution thread(s) of the
// emulator's GPU pipeline, prints where the time is by guest queue (the frame the operation runs under) and by DOMAIN:
// the innermost frame of the stack that belongs to one of the shared parts of the renderer (buffer cache, texture
// cache, pipeline cache, recording), to the SRT walk, to a wait for the GPU, or to waiting for the other lane.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>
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

static bool Has(const std::string& name, const char* part) {
	return name.find(part) != std::string::npos;
}

// The domain of one frame, or null when the frame decides nothing (std::, glue): the next outer frame is asked.
static const char* Domain(const std::string& n) {
	if (Has(n, "TurnLock::Lock") || Has(n, "WaitForLane")) return "waits for the other lane";
	if (Has(n, "SpscQueue") && (Has(n, "WaitPeek") || Has(n, "WaitForElement") || Has(n, "Pop"))) return "idle (no operation)";
	if (Has(n, "MasterSemaphore::Wait") || Has(n, "WaitForSynchronizationObject") || Has(n, "CommandScheduler::Wait") ||
	    Has(n, "WaitPriorityOperations"))
		return "wait for the GPU";
	if (Has(n, "BufferCache::") || Has(n, "RegionManager") || Has(n, "PageManager") || Has(n, "MemoryTracker") ||
	    Has(n, "RangeSet::") || Has(n, "StreamBuffer") || Has(n, "TryReadBufferBacking") || Has(n, "ProtectGuestHostMemory") ||
	    Has(n, "NtProtectVirtualMemory") || Has(n, "GuestAddressSpace") || Has(n, "PrepareBda") || Has(n, "Buffer::"))
		return "buffer cache";
	if (Has(n, "TextureCache::") || Has(n, "ImageHeap::") || Has(n, "Image::") || Has(n, "ImageInfo::") || Has(n, "ImageView") ||
	    Has(n, "SamplerHeap") || Has(n, "TextureGet"))
		return "texture cache + image heap";
	if (Has(n, "ShaderRecompiler::IR::") || n == "<guest or jit>" || Has(n, "SrtWalker") || Has(n, "RefreshShaderSource") ||
	    Has(n, "ShaderCalls"))
		return "SRT walk + materialization";
	if (Has(n, "PipelineCache::")) return "pipeline cache (lookups)";
	if (Has(n, "CommandScheduler::") || Has(n, "CommandRecorder::") || Has(n, "CommandStream::") || Has(n, "CommandBuffer::") ||
	    Has(n, "DescriptorHeap::") || Has(n, "amdvlk64") || Has(n, "ShaderAccessBarrier") || Has(n, "ShaderWriteHazardBarrier") ||
	    Has(n, "OcclusionQueries") || Has(n, "Overlap"))
		return "recording + scheduler + driver";
	if (Has(n, "RenderExecutor::") || Has(n, "RenderContext::")) return "executor (own code)";
	if (Has(n, "CommandProcessor::") || Has(n, "GuestGpu::")) return "operation glue";
	return nullptr;
}

static const char* Lane(const std::string& n) {
	if (Has(n, "ExecuteGraphicsQueueOperation")) return "graphics queue";
	if (Has(n, "ExecuteComputeQueueOperation")) return "compute queue";
	if (Has(n, "RunUrgentCommands")) return "commands of other threads";
	return nullptr;
}

int main(int argc, char** argv) {
	if (argc < 5) return 1;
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
	struct Counts {
		int                                                       samples = 0, exec = 0;
		std::string                                               role;
		std::map<std::string, std::map<std::string, int>>         table;  // lane -> domain -> samples
		std::map<std::string, std::map<std::string, int>>         detail; // domain -> innermost named frame -> samples
	};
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
				for (int depth = 0; depth < 96; ++depth) {
					if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, h, &frame, &context, nullptr, SymFunctionTableAccess64,
					                 SymGetModuleBase64, nullptr) ||
					    frame.AddrPC.Offset == 0)
						break;
					frames.push_back(frame.AddrPC.Offset);
				}
			}
			ResumeThread(h);
			if (frames.empty()) continue;
			auto& c = counts[tid];
			++c.samples;
			const char* lane = nullptr;
			const char* domain = nullptr;
			std::string inner;
			bool        exec = false;
			for (auto f: frames) {
				const auto n = Name(process, f);
				if (Has(n, "GuestGpu::ExecutionLane") || Has(n, "GuestGpu::ExecutionThread")) {
					exec = true;
					if (c.role.empty()) c.role = n;
				}
				if (domain == nullptr) {
					domain = Domain(n);
					if (domain != nullptr) inner = n.substr(0, 90);
				}
				if (lane == nullptr) lane = Lane(n);
			}
			if (!exec) continue;
			++c.exec;
			const std::string d = domain != nullptr ? domain : "other";
			const std::string l = lane != nullptr ? lane : "between operations";
			c.table[l][d]++;
			c.detail[d][inner.empty() ? Name(process, frames[0]).substr(0, 90) : inner]++;
		}
		Sleep(10);
	}
	for (auto& [tid, c]: counts) {
		if (c.exec == 0) continue;
		std::printf("thread %lu (%s): %d samples, %d in the execution loop\n", tid, c.role.c_str(), c.samples, c.exec);
		std::map<std::string, int> by_domain;
		for (auto& [lane, row]: c.table) {
			int total = 0;
			for (auto& [d, k]: row) { total += k; by_domain[d] += k; }
			std::printf("  %-28s %5.1f%%\n", lane.c_str(), 100.0 * total / c.exec);
			std::vector<std::pair<int, std::string>> v;
			for (auto& [d, k]: row) v.emplace_back(k, d);
			std::sort(v.rbegin(), v.rend());
			for (auto& [k, d]: v) std::printf("      %5.1f%%  %s\n", 100.0 * k / c.exec, d.c_str());
		}
		std::printf("  ALL by domain:\n");
		std::vector<std::pair<int, std::string>> v;
		for (auto& [d, k]: by_domain) v.emplace_back(k, d);
		std::sort(v.rbegin(), v.rend());
		for (auto& [k, d]: v) {
			std::printf("      %5.1f%%  %s\n", 100.0 * k / c.exec, d.c_str());
			std::vector<std::pair<int, std::string>> w;
			for (auto& [n, kk]: c.detail[d]) w.emplace_back(kk, n);
			std::sort(w.rbegin(), w.rend());
			for (size_t i = 0; i < w.size() && i < 6; ++i) std::printf("            %5.1f%%  %s\n", 100.0 * w[i].first / c.exec, w[i].second.c_str());
		}
	}
	return 0;
}
