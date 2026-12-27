// sym <exe> <symdir> <offset hex>... : names for offsets from the executable's base, via its PDB.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <cstdio>
#include <cstdlib>
#pragma comment(lib, "dbghelp.lib")

int main(int argc, char** argv) {
	if (argc < 4) return 1;
	HANDLE process = GetCurrentProcess();
	SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES);
	if (!SymInitialize(process, argv[2], FALSE)) return 2;
	const DWORD64 base = 0x10000000ull;
	if (!SymLoadModuleEx(process, nullptr, argv[1], nullptr, base, 0, nullptr, 0)) return 3;
	for (int i = 3; i < argc; ++i) {
		const DWORD64 address = base + std::strtoull(argv[i], nullptr, 16);
		char          buffer[sizeof(SYMBOL_INFO) + 512] {};
		auto*         symbol  = reinterpret_cast<SYMBOL_INFO*>(buffer);
		symbol->SizeOfStruct  = sizeof(SYMBOL_INFO);
		symbol->MaxNameLen    = 511;
		DWORD64 displacement  = 0;
		IMAGEHLP_LINE64 line {};
		line.SizeOfStruct     = sizeof(line);
		DWORD line_disp       = 0;
		const bool named      = SymFromAddr(process, address, &displacement, symbol);
		const bool lined      = SymGetLineFromAddr64(process, address, &line_disp, &line);
		std::printf("%s  %.140s", argv[i], named ? symbol->Name : "?");
		if (lined) std::printf("  (%s:%lu)", line.FileName, line.LineNumber);
		std::printf("\n");
	}
	return 0;
}
