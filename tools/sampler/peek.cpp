#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
int main(int argc, char** argv) {
	HANDLE p = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, std::strtoul(argv[1], nullptr, 10));
	unsigned long long a = std::strtoull(argv[2], nullptr, 16), n = std::strtoull(argv[3], nullptr, 16);
	std::vector<unsigned char> b(n);
	SIZE_T got = 0;
	ReadProcessMemory(p, (void*)a, b.data(), n, &got);
	if (argc > 4) { FILE* f = std::fopen(argv[4], "wb"); std::fwrite(b.data(), 1, got, f); std::fclose(f); return 0; }
	for (SIZE_T i = 0; i < got; i += 8) std::printf("%s0x%llx: %016llx%s", i % 32 ? "" : "", a + i, *(unsigned long long*)&b[i], (i / 8) % 2 ? "\n" : "   ");
	std::printf("\n(read 0x%zx)\n", got);
}
