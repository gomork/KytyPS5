#ifndef EMULATOR_SRC_COMMON_DIAGSWITCH_H_
#define EMULATOR_SRC_COMMON_DIAGSWITCH_H_

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>

namespace Common {

// [diag] Per-draw and per-dispatch timing diagnostics (GPU timestamp queries around dispatches and
// command buffers, materialization and walker timers). Off with KYTY_DIAG_TIMING=0, or at run time
// while the file C:/Dev/kyty_diag_off exists (polled every 2 s).
inline bool DiagTimingOn() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DIAG_TIMING");
		return value == nullptr || value[0] != '0';
	}();
	if (!enabled) return false;
	static std::atomic<int64_t> checked {0};
	static std::atomic<bool>    off {false};
	const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
	if (auto last = checked.load(std::memory_order_relaxed);
	    now - last > 2'000'000'000ll && checked.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
		std::error_code ec;
		off.store(std::filesystem::exists("C:/Dev/kyty_diag_off", ec), std::memory_order_relaxed);
	}
	return !off.load(std::memory_order_relaxed);
}

} // namespace Common

#endif // EMULATOR_SRC_COMMON_DIAGSWITCH_H_
