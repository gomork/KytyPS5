// rip <pid> <tid> <samples> <out.bin> : RIP histogram of one thread; dumps 1 KB around the hottest RIP.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>
#include <algorithm>
int main(int argc, char** argv) {
	DWORD pid = std::strtoul(argv[1], nullptr, 10), tid = std::strtoul(argv[2], nullptr, 10);
	int n = std::atoi(argv[3]);
	HANDLE p = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
	HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
	std::map<DWORD64, int> h;
	CONTEXT last {};
	for (int i = 0; i < n; ++i) {
		SuspendThread(t);
		CONTEXT c {};
		c.ContextFlags = CONTEXT_FULL;
		if (GetThreadContext(t, &c)) { h[c.Rip]++; last = c; }
		ResumeThread(t);
		Sleep(2);
	}
	std::vector<std::pair<int, DWORD64>> v;
	for (auto [a, k]: h) v.emplace_back(k, a);
	std::sort(v.rbegin(), v.rend());
	for (int i = 0; i < 25 && i < (int)v.size(); ++i) std::printf("%5.1f%% 0x%llx\n", 100.0 * v[i].first / n, v[i].second);
	std::printf("regs at last sample: rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r8=%llx r9=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
	            last.Rax, last.Rbx, last.Rcx, last.Rdx, last.Rsi, last.Rdi, last.R8, last.R9, last.R12, last.R13, last.R14, last.R15);
	DWORD64 base = argc > 5 ? std::strtoull(argv[5], nullptr, 16) : (v[0].second & ~0xfull) - 0x200;
	std::vector<unsigned char> bytes(0x400);
	SIZE_T got = 0;
	ReadProcessMemory(p, (void*)base, bytes.data(), bytes.size(), &got);
	FILE* f = std::fopen(argv[4], "wb");
	std::fwrite(bytes.data(), 1, got, f);
	std::fclose(f);
	std::printf("dumped 0x%zx bytes from 0x%llx\n", got, base);
}
