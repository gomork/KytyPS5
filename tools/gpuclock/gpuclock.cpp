// gpuclock: read or set the maximum GPU clock of the discrete AMD GPU through ADLX.
//   gpuclock get          prints the current maximum clock and its range
//   gpuclock set <MHz>    sets it if it differs, then reads it back
// Exit code: 0 ok, 1 value differs after setting, 2 ADLX/tuning unavailable.
#include "../adlx_sdk/SDK/ADLXHelper/Windows/Cpp/ADLXHelper.h"
#include "../adlx_sdk/SDK/Include/IGPUManualGFXTuning.h"
#include "../adlx_sdk/SDK/Include/IGPUTuning.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace adlx;

static ADLXHelper g_adlx;

static int Run(int argc, char** argv) {
	const bool set    = argc >= 3 && std::strcmp(argv[1], "set") == 0;
	const int  target = set ? std::atoi(argv[2]) : 0;

	IADLXSystem* system = g_adlx.GetSystemServices();
	IADLXGPUListPtr gpus;
	if (ADLX_FAILED(system->GetGPUs(&gpus)) || gpus->Empty()) {
		std::printf("gpuclock: no GPUs\n");
		return 2;
	}
	// The CPU's integrated Radeon is listed too: take the GPU with the most video memory.
	IADLXGPUPtr gpu;
	adlx_uint   best_vram = 0;
	for (adlx_uint i = gpus->Begin(); i != gpus->End(); ++i) {
		IADLXGPUPtr candidate;
		if (ADLX_FAILED(gpus->At(i, &candidate))) continue;
		adlx_uint vram = 0;
		candidate->TotalVRAM(&vram);
		if (gpu == nullptr || vram > best_vram) {
			gpu       = candidate;
			best_vram = vram;
		}
	}
	const char* name = nullptr;
	gpu->Name(&name);

	IADLXGPUTuningServicesPtr tuning;
	if (ADLX_FAILED(system->GetGPUTuningServices(&tuning))) {
		std::printf("gpuclock: tuning services unavailable\n");
		return 2;
	}
	adlx_bool supported = false;
	tuning->IsSupportedManualGFXTuning(gpu, &supported);
	if (!supported) {
		std::printf("gpuclock: manual GFX tuning not supported on %s\n", name ? name : "?");
		return 2;
	}
	IADLXInterfacePtr interface_ptr;
	if (ADLX_FAILED(tuning->GetManualGFXTuning(gpu, &interface_ptr))) {
		std::printf("gpuclock: GetManualGFXTuning failed\n");
		return 2;
	}
	IADLXManualGraphicsTuning2Ptr gfx(interface_ptr);
	if (gfx == nullptr) {
		std::printf("gpuclock: %s has no max-frequency tuning (pre-RDNA2 interface)\n", name ? name : "?");
		return 2;
	}
	ADLX_IntRange range {};
	gfx->GetGPUMaxFrequencyRange(&range);
	adlx_int current = 0;
	gfx->GetGPUMaxFrequency(&current);
	std::printf("gpuclock: %s max %d MHz (range %d-%d)\n", name ? name : "?", current, range.minValue,
	            range.maxValue);
	if (!set) return 0;

	if (target < range.minValue || target > range.maxValue) {
		std::printf("gpuclock: %d MHz is outside the range\n", target);
		return 2;
	}
	if (current != target) {
		const ADLX_RESULT result = gfx->SetGPUMaxFrequency(target);
		gfx->GetGPUMaxFrequency(&current);
		std::printf("gpuclock: set %d MHz -> result %d, now %d MHz\n", target, static_cast<int>(result), current);
	}
	return current == target ? 0 : 1;
}

int main(int argc, char** argv) {
	if (argc < 2 || (std::strcmp(argv[1], "get") != 0 && std::strcmp(argv[1], "set") != 0)) {
		std::printf("usage: gpuclock get | gpuclock set <MHz>\n");
		return 2;
	}
	if (ADLX_FAILED(g_adlx.Initialize())) {
		std::printf("gpuclock: ADLX initialization failed\n");
		return 2;
	}
	const int code = Run(argc, argv);
	g_adlx.Terminate();
	return code;
}
