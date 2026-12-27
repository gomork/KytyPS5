// dump <pid> <symdir>: one stack snapshot of every thread (name, cpu seconds, top frames).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <dbghelp.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#pragma comment(lib, "dbghelp.lib")

static std::string Describe(HANDLE process, DWORD64 a) {
	char buffer[sizeof(SYMBOL_INFO) + 512] {};
	auto* s = reinterpret_cast<SYMBOL_INFO*>(buffer);
	s->SizeOfStruct = sizeof(SYMBOL_INFO);
	s->MaxNameLen   = 511;
	DWORD64 d = 0;
	if (SymFromAddr(process, a, &d, s)) return std::string(s->Name) + "+0x" + std::to_string(d);
	MEMORY_BASIC_INFORMATION m {};
	char text[128];
	if (VirtualQueryEx(process, reinterpret_cast<void*>(a), &m, sizeof(m)))
		std::snprintf(text, sizeof(text), "guest 0x%llx (region 0x%llx +0x%llx)", a,
		              (unsigned long long)(uintptr_t)m.AllocationBase,
		              (unsigned long long)(a - (uintptr_t)m.AllocationBase));
	else
		std::snprintf(text, sizeof(text), "0x%llx", a);
	return text;
}

int main(int argc, char** argv) {
	const DWORD pid = std::strtoul(argv[1], nullptr, 10);
	HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
	SymInitialize(process, argv[2], TRUE);
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	THREADENTRY32 te {sizeof(te)};
	for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
		if (te.th32OwnerProcessID != pid) continue;
		HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
		if (!h) continue;
		PWSTR wname = nullptr;
		std::string name;
		if (SUCCEEDED(GetThreadDescription(h, &wname)) && wname) {
			for (auto* c = wname; *c; ++c) name += static_cast<char>(*c < 128 ? *c : '?');
			LocalFree(wname);
		}
		FILETIME c, e, k, u;
		GetThreadTimes(h, &c, &e, &k, &u);
		const double cpu = (((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) +
		                    ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) / 1e7;
		SuspendThread(h);
		CONTEXT ctx {};
		ctx.ContextFlags = CONTEXT_FULL;
		std::vector<DWORD64> frames;
		if (GetThreadContext(h, &ctx)) {
			STACKFRAME64 f {};
			f.AddrPC = {ctx.Rip, 0, AddrModeFlat};
			f.AddrFrame = {ctx.Rbp, 0, AddrModeFlat};
			f.AddrStack = {ctx.Rsp, 0, AddrModeFlat};
			for (int i = 0; i < 24 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, h, &f, &ctx, nullptr,
			                                     SymFunctionTableAccess64, SymGetModuleBase64, nullptr) &&
			                f.AddrPC.Offset;
			     ++i)
				frames.push_back(f.AddrPC.Offset);
		}
		ResumeThread(h);
		std::printf("== thread %lu \"%s\" cpu %.1f s\n", te.th32ThreadID, name.c_str(), cpu);
		for (auto a: frames) std::printf("     %s\n", Describe(process, a).substr(0, 170).c_str());
		CloseHandle(h);
	}
	return 0;
}
