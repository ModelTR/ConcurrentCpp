/**
 * @file benchmark.cpp
 * @brief google/benchmark harness comparing concur::Stack (mutex) with
 *        concur::LockFreeStack (free-list + tagged-index).
 *
 * The harness is linked against benchmark::benchmark (which does not provide
 * main), so this file defines main().
 *
 * Design notes:
 *  - Single-threaded cases use a fixed iteration count (`->Iterations`) and
 *    pause the timer around stack construction/destruction.  The previous
 *    version of this file paused the timer inside an auto-scaling benchmark,
 *    so google/benchmark kept increasing the iteration count while the real
 *    per-iteration cost (a 1 MiB LockFreeStack construction) was invisible.
 *    That made the run appear to hang.
 *  - Multi-threaded cases share one stack instance whose lifetime is managed
 *    by a small epoch/handshake helper (`Shared`).  No `static` unique_ptr is
 *    destroyed while worker threads are still touching it, and a leftover
 *    `ready` flag can no longer make a thread use the previous run's object.
 *  - `concur::Stack::push`/`pop` retry a bounded number of times and then
 *    return `false`/`std::nullopt`; the benchmark loops retry them and count
 *    those benchmark-level retries.  `LockFreeStack` and `ElimiBackoffStack`
 *    retry internally until the operation succeeds, so their retry counters
 *    stay at zero: the retries happen inside the stack, not in the benchmark.
 *    Do not read `fail_rate`/`waits_per_op` as a cross-implementation
 *    contention metric for those two stacks.
 *  - `SetItemsProcessed` is called once per worker with that worker's own item
 *    count; google/benchmark sums the per-thread values and divides by the
 *    wall-clock time to produce a global items/s rate.
 *  - Statistics attached to every benchmark: min/max (also BCET/WCET as
 *    empirical bounds), range, IQR, P50, P95, P99, jitter, and a two-sided
 *    95% confidence interval.  P95 needs >= 20 repetitions and P99 >= 100;
 *    with fewer samples those values are reported as "n/a" instead of a
 *    meaningless maximum.  `--profile=full` runs 100 repetitions, the default
 *    `--profile=quick` runs 9.
 *  - Process peak RSS is printed at exit (`GetProcessMemoryInfo` on Windows,
 *    `VmHWM` on Linux) and each benchmark reports its own RSS growth.
 *  - `BENCH_COUNT_ALLOCS=1` replaces the global allocator and registers a
 *    MemoryManager, adding `allocs_per_iter` / `max_bytes_used` /
 *    `total_allocated_bytes` / `net_heap_growth` to the JSON.  It is off by
 *    default because the counters disturb timing.
 *  - Cache/branch PMU counters are not collected here: google/benchmark only
 *    exposes `--benchmark_perf_counters` on Linux with libpfm.  That flag is
 *    the intended hook; this harness does not add a Windows ETW/PCM dependency.
 */

#include <benchmark/benchmark.h>

#include <algorithm>
#include <atomic>
#include <benchmark/benchmark_api.h>
#include <benchmark/registration.h>
#include <benchmark/reporter.h>
#include <benchmark/state.h>
#include <benchmark/statistics.h>
#include <benchmark/types.h>
#include <benchmark/utils.h>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <ios>
#include <iostream>
#include <libloaderapi.h>
#include <memory>
#include <minwindef.h>
#include <numeric>
#include <optional>
#include <processthreadsapi.h>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>
#include <winnt.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <psapi.h>
#endif

#include "common/alias.hpp"
#include "stacks/elimi_backoff_stack.hpp"
#include "stacks/lockfree_stack.hpp"
#include "stacks/mutex_stack.hpp"


// ── Optional heap accounting ────────────────────────────────────────────────
// Enabled with -DBENCH_COUNT_ALLOCS=1.  It replaces the global allocator, so
// it is off by default; when off, no MemoryManager is registered and normal
// benchmark timing is untouched.  When on, every allocation pays an atomic
// RMW, which is why it must not stay enabled for timing runs.
#ifndef BENCH_COUNT_ALLOCS
#define BENCH_COUNT_ALLOCS 0
#endif

#if BENCH_COUNT_ALLOCS
namespace alloc_stats {
std::atomic<i64> alloc_count{0};
std::atomic<i64> alloc_bytes{0};
std::atomic<i64> free_count{0};
std::atomic<i64> free_bytes{0};
std::atomic<i64> live_bytes{0};
std::atomic<i64> peak_bytes{0};

auto reset() -> void {
	alloc_count.store(0, memorder::relaxed);
	alloc_bytes.store(0, memorder::relaxed);
	free_count.store(0, memorder::relaxed);
	free_bytes.store(0, memorder::relaxed);
	live_bytes.store(0, memorder::relaxed);
	peak_bytes.store(0, memorder::relaxed);
}

auto note_alloc(size_t n) -> void {
	alloc_count.fetch_add(1, memorder::relaxed);
	alloc_bytes.fetch_add(static_cast<i64>(n), memorder::relaxed);
	const auto live =
		live_bytes.fetch_add(static_cast<i64>(n), memorder::relaxed) +
		static_cast<i64>(n);
	auto peak = peak_bytes.load(memorder::relaxed);
	while (live > peak &&
		   !peak_bytes.compare_exchange_weak(peak, live, memorder::relaxed)) {
	}
}

auto note_free(size_t n) -> void {
	free_count.fetch_add(1, memorder::relaxed);
	free_bytes.fetch_add(static_cast<i64>(n), memorder::relaxed);
	live_bytes.fetch_sub(static_cast<i64>(n), memorder::relaxed);
}
} // namespace alloc_stats

// Header in front of every block: `raw` is the malloc pointer (needed for
// aligned allocations, where the user pointer is offset) and `size` lets an
// unsized delete still account for bytes.  alignas(max_align_t) keeps the user
// pointer suitably aligned for non-aligned new.
struct alignas(std::max_align_t) AllocHeader {
	void *raw;
	size_t size;
};

auto operator new(size_t size) -> void * {
	constexpr auto header_size = sizeof(AllocHeader);
	if (size > std::numeric_limits<size_t>::max() - header_size) {
		throw std::bad_alloc{};
	}
	auto *raw = static_cast<std::byte *>(std::malloc(header_size + size));
	if (raw == nullptr) {
		throw std::bad_alloc{};
	}
	::new (raw) AllocHeader{raw, size};
	alloc_stats::note_alloc(size);
	return raw + header_size;
}

auto operator new[](size_t size) -> void * { return ::operator new(size); }

auto operator new(size_t size, const std::nothrow_t &) noexcept -> void * {
	try {
		return ::operator new(size);
	} catch (...) {
		return nullptr;
	}
}

auto operator new[](size_t size, const std::nothrow_t &nt) noexcept
	-> void * {
	return ::operator new(size, nt);
}

auto operator new(size_t size, std::align_val_t align) -> void * {
	const auto a = static_cast<size_t>(align);
	if (a == 0 || (a & (a - 1)) != 0) {
		throw std::bad_alloc{};
	}
	constexpr auto header_size = sizeof(AllocHeader);
	constexpr auto max_size = std::numeric_limits<size_t>::max();
	if (a > max_size - header_size) {
		throw std::bad_alloc{};
	}
	const auto overhead = header_size + a - 1;
	if (size > max_size - overhead) {
		throw std::bad_alloc{};
	}
	const auto total = overhead + size;
	auto *raw = static_cast<std::byte *>(std::malloc(total));
	if (raw == nullptr) {
		throw std::bad_alloc{};
	}
	auto *candidate = raw + header_size;
	const auto address = reinterpret_cast<uintptr>(candidate);
	if (address > std::numeric_limits<uintptr>::max() - (a - 1)) {
		std::free(raw);
		throw std::bad_alloc{};
	}
	auto *aligned = reinterpret_cast<std::byte *>(
		(address + a - 1) & ~(static_cast<uintptr>(a) - 1));
	auto *header = reinterpret_cast<AllocHeader *>(aligned - header_size);
	::new (header) AllocHeader{raw, size};
	alloc_stats::note_alloc(size);
	return aligned;
}

auto operator new[](size_t size, std::align_val_t align) -> void * {
	return ::operator new(size, align);
}

auto operator new(size_t size, std::align_val_t align,
				  const std::nothrow_t &) noexcept -> void * {
	try {
		return ::operator new(size, align);
	} catch (...) {
		return nullptr;
	}
}

auto operator new[](size_t size, std::align_val_t align,
					const std::nothrow_t &nt) noexcept -> void * {
	return ::operator new(size, align, nt);
}

auto operator delete(void *p) noexcept -> void {
	if (p == nullptr) {
		return;
	}
	// `p` is not an element of an AllocHeader array, so recover the header
	// with byte arithmetic instead of `static_cast<AllocHeader *>(p) - 1`.
	auto *header = reinterpret_cast<AllocHeader *>(static_cast<std::byte *>(p) -
												   sizeof(AllocHeader));
	alloc_stats::note_free(header->size);
	void *raw = header->raw;
	std::free(raw);
}

auto operator delete[](void *p) noexcept -> void { ::operator delete(p); }

auto operator delete(void *p, size_t) noexcept -> void {
	::operator delete(p);
}

auto operator delete[](void *p, size_t) noexcept -> void {
	::operator delete[](p);
}

auto operator delete(void *p, std::align_val_t) noexcept -> void {
	::operator delete(p);
}

auto operator delete[](void *p, std::align_val_t) noexcept -> void {
	::operator delete[](p);
}

auto operator delete(void *p, size_t, std::align_val_t) noexcept -> void {
	::operator delete(p);
}

auto operator delete[](void *p, size_t, std::align_val_t) noexcept
	-> void {
	::operator delete[](p);
}

auto operator delete(void *p, const std::nothrow_t &) noexcept -> void {
	::operator delete(p);
}

auto operator delete[](void *p, const std::nothrow_t &) noexcept -> void {
	::operator delete[](p);
}
#endif // BENCH_COUNT_ALLOCS

namespace {

namespace rngs = std::ranges;

constexpr size_t CAPACITY = 16384;	// 1 << 14
constexpr size_t OPS_SINGLE = 4096; // 1 << 12
constexpr size_t OPS_MULTI = 2048;	// 1 << 11

using MutexStack = concur::Stack<int, CAPACITY>;
using LFStack = concur::LockFreeStack<int, CAPACITY>;
using EmiStack = concur::ElimiBackoffStack<int, CAPACITY, 64>;

// Small-capacity variants: they force full/empty contention, which is the
// regime where elimination can actually help.
using EmiSmall = concur::ElimiBackoffStack<int, 64, 64>;
using EmiSlot16 = concur::ElimiBackoffStack<int, 64, 16>;
using EmiSlot32 = concur::ElimiBackoffStack<int, 64, 32>;
using EmiSlot64 = concur::ElimiBackoffStack<int, 64, 64>;
using EmiSlot128 = concur::ElimiBackoffStack<int, 64, 128>;
using EmiCapacity256 = concur::ElimiBackoffStack<int, 256, 64>;
using EmiCapacity1024 = concur::ElimiBackoffStack<int, 1024, 64>;

// Samples below each threshold are not meaningful: a nearest-rank P95 needs at
// least 20 repetitions and a P99 at least 100.  `NOT_ENOUGH_SAMPLES` is
// returned instead of a value; the compact reporter prints "n/a" for it.
constexpr std::size_t P50_MIN_SAMPLES = 2;
constexpr std::size_t P95_MIN_SAMPLES = 20;
constexpr std::size_t P99_MIN_SAMPLES = 100;
constexpr double NOT_ENOUGH_SAMPLES = -1.0;

auto stat_min(const vec<double> &v) -> double {
	return v.empty() ? 0.0 : *rngs::min_element(v);
}

auto stat_max(const vec<double> &v) -> double {
	return v.empty() ? 0.0 : *rngs::max_element(v);
}

auto stat_range(const vec<double> &v) -> double {
	if (v.empty()) {
		return 0.0;
	}
	const auto [lo, hi] = rngs::minmax_element(v);
	return *hi - *lo;
}

auto sample_mean(const vec<double> &v) -> double {
	if (v.empty()) {
		return 0.0;
	}
	return std::accumulate(v.begin(), v.end(), 0.0) /
		   static_cast<double>(v.size());
}

auto sample_stddev(const vec<double> &v) -> double {
	if (v.size() < 2) {
		return 0.0;
	}
	const double mean = sample_mean(v);
	double acc = 0.0;
	for (const double x : v) {
		const double d = x - mean;
		acc += d * d;
	}
	return std::sqrt(acc / static_cast<double>(v.size() - 1));
}

auto stat_percentile(const vec<double> &v, double p, std::size_t min_samples)
	-> double {
	if (v.size() < min_samples) {
		return NOT_ENOUGH_SAMPLES;
	}
	auto sorted = v;
	rngs::sort(sorted);
	const auto n = static_cast<double>(sorted.size());
	const auto rank = static_cast<std::size_t>(std::ceil(p * n) - 1);
	return sorted[std::min(rank, sorted.size() - 1)];
}

auto stat_p50(const vec<double> &v) -> double {
	return stat_percentile(v, 0.50, P50_MIN_SAMPLES);
}

auto stat_p95(const vec<double> &v) -> double {
	return stat_percentile(v, 0.95, P95_MIN_SAMPLES);
}

auto stat_p99(const vec<double> &v) -> double {
	return stat_percentile(v, 0.99, P99_MIN_SAMPLES);
}

auto stat_iqr(const vec<double> &v) -> double {
	const double q3 = stat_percentile(v, 0.75, 4);
	const double q1 = stat_percentile(v, 0.25, 4);
	return (q1 < 0.0 || q3 < 0.0) ? NOT_ENOUGH_SAMPLES : q3 - q1;
}

// Empirical BCET/WCET: the fastest/slowest repetition, not a static bound.
auto stat_bcet(const vec<double> &v) -> double { return stat_min(v); }
auto stat_wcet(const vec<double> &v) -> double { return stat_max(v); }

// Relative jitter as a fraction (0.10 == 10%); registered as kPercentage.
auto stat_jitter(const vec<double> &v) -> double {
	if (v.size() < 2) {
		return 0.0;
	}
	const auto [lo, hi] = rngs::minmax_element(v);
	const double mean = sample_mean(v);
	return mean != 0.0 ? (*hi - *lo) / mean : 0.0;
}

/// Two-sided 95% t critical value for `df` degrees of freedom.
auto t_critical_95(std::size_t df) -> double {
	static constexpr double table[] = {
		12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
		2.201,	2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101, 2.093, 2.086,
		2.080,	2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042,
	};
	if (df == 0) {
		return 0.0;
	}
	if (df <= 30) {
		return table[df - 1];
	}
	// Conservative values: use the critical value at the smallest df of each
	// bucket so the interval is never narrower than 95%.
	if (df <= 40) {
		return 2.040; // t(31)  = 2.0395
	}
	if (df <= 60) {
		return 2.020; // t(41)  = 2.0195
	}
	if (df <= 80) {
		return 2.000; // t(61)  = 1.9996
	}
	if (df <= 100) {
		return 1.990; // t(81)  = 1.9897
	}
	if (df <= 120) {
		return 1.984; // t(101) = 1.9835
	}
	if (df <= 200) {
		return 1.980; // t(121) = 1.9799
	}
	if (df <= 500) {
		return 1.972; // t(201) = 1.9719
	}
	return 1.965; // t(501) = 1.9647
}

auto ci95_margin(const vec<double> &v) -> double {
	if (v.size() < 2) {
		return NOT_ENOUGH_SAMPLES;
	}
	return t_critical_95(v.size() - 1) * sample_stddev(v) /
		   std::sqrt(static_cast<double>(v.size()));
}

auto stat_ci95_low(const vec<double> &v) -> double {
	const double margin = ci95_margin(v);
	return margin < 0.0 ? NOT_ENOUGH_SAMPLES : sample_mean(v) - margin;
}

auto stat_ci95_high(const vec<double> &v) -> double {
	const double margin = ci95_margin(v);
	return margin < 0.0 ? NOT_ENOUGH_SAMPLES : sample_mean(v) + margin;
}

// ── Process RSS (peak RSS is process-wide, not per-benchmark) ──────────────
#ifdef _WIN32
using GetProcessMemoryInfoFn = BOOL(WINAPI *)(HANDLE, PPROCESS_MEMORY_COUNTERS,
											  DWORD);

auto get_process_memory_info(PROCESS_MEMORY_COUNTERS &pmc) -> bool {
	static const auto fn = []() -> GetProcessMemoryInfoFn {
		auto load = [](HMODULE module,
					   const char *name) -> GetProcessMemoryInfoFn {
			union {
				FARPROC raw;
				GetProcessMemoryInfoFn typed;
			} cast{};
			cast.raw =
				module != nullptr ? GetProcAddress(module, name) : nullptr;
			return cast.typed;
		};
		if (auto *kernel = GetModuleHandleA("kernel32.dll")) {
			if (auto typed = load(kernel, "K32GetProcessMemoryInfo")) {
				return typed;
			}
		}
		if (auto *psapi = LoadLibraryA("psapi.dll")) {
			if (auto typed = load(psapi, "GetProcessMemoryInfo")) {
				return typed;
			}
		}
		return nullptr;
	}();
	return fn != nullptr && fn(GetCurrentProcess(), &pmc, sizeof(pmc)) != 0;
}
#endif

auto process_rss_kb() -> i64 {
#ifdef _WIN32
	PROCESS_MEMORY_COUNTERS pmc{};
	return get_process_memory_info(pmc)
			   ? static_cast<long>(pmc.WorkingSetSize / 1024)
			   : -1;
#elif defined(__linux__)
	std::ifstream status("/proc/self/status");
	std::string line;
	while (std::getline(status, line)) {
		if (line.starts_with("VmRSS:")) {
			std::istringstream iss(line);
			std::string key;
			std::string unit;
			long kb = 0;
			iss >> key >> kb >> unit;
			return kb;
		}
	}
	return -1;
#else
	return -1;
#endif
}

auto process_peak_rss_kb() -> i64 {
#ifdef _WIN32
	PROCESS_MEMORY_COUNTERS pmc{};
	return get_process_memory_info(pmc)
			   ? static_cast<long>(pmc.PeakWorkingSetSize / 1024)
			   : -1;
#elif defined(__linux__)
	std::ifstream status("/proc/self/status");
	std::string line;
	while (std::getline(status, line)) {
		if (line.starts_with("VmHWM:")) {
			std::istringstream iss(line);
			std::string key;
			std::string unit;
			long kb = 0;
			iss >> key >> kb >> unit;
			return kb;
		}
	}
	return -1;
#else
	return -1;
#endif
}

auto add_extra_stats(::benchmark::Benchmark *b) -> void {
	b->ComputeStatistics("min", &stat_min);
	b->ComputeStatistics("max", &stat_max);
	b->ComputeStatistics("range", &stat_range);
	b->ComputeStatistics("iqr", &stat_iqr);
	b->ComputeStatistics("p50", &stat_p50);
	b->ComputeStatistics("p95", &stat_p95);
	b->ComputeStatistics("p99", &stat_p99);
	b->ComputeStatistics("bcet", &stat_bcet);
	b->ComputeStatistics("wcet", &stat_wcet);
	b->ComputeStatistics("jitter", &stat_jitter, benchmark::kPercentage);
	b->ComputeStatistics("ci95_low", &stat_ci95_low);
	b->ComputeStatistics("ci95_high", &stat_ci95_high);
}

/// @brief Shared stack + lifetime handshake for the multi-threaded benchmarks.
///
/// `benchmark::State` gives every worker thread a copy of the state object but
/// no user data slot, so the shared stack has to live in a function-local
/// static.  Thread 0 rebuilds the stack and publishes a non-null pointer;
/// every other thread spins until the pointer appears.  `release()` makes
/// thread 0 wait until all other workers have left the measured loop before it
/// clears the pointer and destroys the stack, so no worker can touch a
/// destroyed object.
///
/// An earlier version used an `epoch` counter and a `ready` flag; a worker
/// could read the *new* epoch after thread 0 had already bumped it and then
/// wait for another bump that never came.  The pointer itself is the handshake
/// now, which cannot get out of sync.
template <typename Stack> struct Shared {
	std::atomic<Stack *> ptr{nullptr};
	std::unique_ptr<Stack> owned; // written by thread 0 only
	atomic::i32 done{0};
	// Benchmark-level retry counts.  Retries performed *inside* a stack
	// implementation are not visible here.
	atomic::i64 push_retries{0};
	atomic::i64 pop_retries{0};
	int nthreads = 0;
	i64 rss_kb{-1};

	auto acquire(int tid, int threads, size_t prefill) -> Stack * {
		if (tid == 0) {
			ptr.store(nullptr, memorder::release);
			done.store(0, memorder::relaxed);
			push_retries.store(0, memorder::relaxed);
			pop_retries.store(0, memorder::relaxed);
			owned = std::make_unique<Stack>(std::initializer_list<int>{});
			const auto clamped = std::min(prefill, owned->capacity());
			for (std::size_t i = 0; i < clamped; ++i) {
				(void)owned->push(static_cast<int>(i));
			}
			nthreads = threads;
			ptr.store(owned.get(), memorder::release);
			return owned.get();
		}

		Stack *p = nullptr;
		while ((p = ptr.load(memorder::acquire)) == nullptr) {
			std::this_thread::yield();
		}
		return p;
	}

	auto release(int tid, benchmark::State &state) -> void {
		if (tid == 0) {
			while (done.load(memorder::acquire) < nthreads - 1) {
				std::this_thread::yield();
			}
			rss_kb = process_rss_kb();
			if (rss_kb >= 0) {
				state.counters["rss_kb"] = static_cast<double>(rss_kb);
			}
			// Static footprint of the stack object.  LockFreeStack reserves one
			// cache-line-padded slot per capacity entry (~1 MiB at 16384), which
			// explains the large difference from MutexStack's committed pages.
			state.counters["stack_bytes"] =
				static_cast<double>(sizeof(Stack));
			ptr.store(nullptr, memorder::release);
			owned.reset();
		} else {
			done.fetch_add(1, memorder::release);
		}
	}
};

template <typename Stack> auto push_single(benchmark::State &state) -> void {
	const auto ops = static_cast<size_t>(state.range(0));
	i64 failed = 0;
	for (auto _ : state) {
		auto sp = std::make_unique<Stack>(std::initializer_list<int>{});

		const auto t0 = std::chrono::steady_clock::now();
		for (size_t i = 0; i < ops; ++i) {
			const bool ok = sp->push(static_cast<int>(i));
			if (!ok) {
				++failed;
			}
			benchmark::DoNotOptimize(static_cast<int>(ok));
		}
		const auto t1 = std::chrono::steady_clock::now();
		state.SetIterationTime(std::chrono::duration<double>(t1 - t0).count());
	}
	const auto total_ops =
		static_cast<double>(state.iterations()) * static_cast<double>(ops);
	// Single-threaded push()/pop() retry internally a bounded number of times,
	// so `failed` counts failed *operations*, not outer retry attempts.  The
	// multi-threaded scenarios count outer retries instead.
	state.counters["push_retries"] = static_cast<double>(failed);
	state.counters["fail_rate"] =
		total_ops > 0.0 ? static_cast<double>(failed) / total_ops : 0.0;
	const i64 rss_kb = process_rss_kb();
	if (rss_kb >= 0) {
		state.counters["rss_kb"] = static_cast<double>(rss_kb);
	}
	state.counters["stack_bytes"] = static_cast<double>(sizeof(Stack));
	state.SetItemsProcessed(state.iterations() * static_cast<i64>(ops));
}

template <typename Stack> auto pop_single(benchmark::State &state) -> void {
	const auto ops = static_cast<size_t>(state.range(0));
	i64 empty = 0;
	for (auto _ : state) {
		auto sp = std::make_unique<Stack>(std::initializer_list<int>{});
		for (size_t i = 0; i < ops; ++i) {
			(void)sp->push(static_cast<int>(i));
		}

		const auto t0 = std::chrono::steady_clock::now();
		for (size_t i = 0; i < ops; ++i) {
			auto v = sp->pop();
			if (!v) {
				++empty;
			} else {
				benchmark::DoNotOptimize(*v);
			}
		}
		const auto t1 = std::chrono::steady_clock::now();
		state.SetIterationTime(std::chrono::duration<double>(t1 - t0).count());
	}
	const auto total_ops =
		static_cast<double>(state.iterations()) * static_cast<double>(ops);
	// Single-threaded push()/pop() retry internally a bounded number of times,
	// so `empty` counts failed *operations*, not outer retry attempts.
	state.counters["pop_retries"] = static_cast<double>(empty);
	state.counters["fail_rate"] =
		total_ops > 0.0 ? static_cast<double>(empty) / total_ops : 0.0;
	const i64 rss_kb = process_rss_kb();
	if (rss_kb >= 0) {
		state.counters["rss_kb"] = static_cast<double>(rss_kb);
	}
	state.counters["stack_bytes"] = static_cast<double>(sizeof(Stack));
	state.SetItemsProcessed(state.iterations() * static_cast<i64>(ops));
}

template <typename Stack> auto mixed_multi(benchmark::State &state) -> void {
	static Shared<Stack> shared;

	const int tid = state.thread_index();
	const int threads = state.threads();
	const auto ops = static_cast<size_t>(state.range(0));
	const auto half = ops / 2;
	// Keep the stack away from both the empty and the full boundary: one
	// iteration pops `threads * half` items in total, so half the capacity
	// leaves enough headroom for the mixed workload to stay balanced.
	Stack *sp = shared.acquire(tid, threads, CAPACITY / 2);

	for (auto _ : state) {
		i64 pop_retries = 0;
		i64 push_retries = 0;
		for (size_t i = 0; i < half; ++i) {
			std::optional<int> v;
			while (!(v = sp->pop())) {
				++pop_retries;
				std::this_thread::yield();
			}
			benchmark::DoNotOptimize(*v);
		}
		for (size_t i = 0; i < half; ++i) {
			const int value = static_cast<int>(i + (tid * half));
			while (!sp->push(value)) {
				++push_retries;
				std::this_thread::yield();
			}
		}
		shared.pop_retries.fetch_add(pop_retries, memorder::relaxed);
		shared.push_retries.fetch_add(push_retries, memorder::relaxed);
	}

	shared.release(tid, state);
	if (tid == 0) {
		const auto push_retries_v =
			static_cast<double>(shared.push_retries.load());
		const auto pop_retries_v =
			static_cast<double>(shared.pop_retries.load());
		// Each thread performs `half` pushes and `half` pops per iteration.
		const auto per_side_ops = static_cast<double>(state.iterations()) *
								  static_cast<double>(half) *
								  static_cast<double>(threads);

		state.counters["push_retries"] = push_retries_v;
		state.counters["pop_retries"] = pop_retries_v;
		state.counters["fail_rate"] =
			per_side_ops > 0.0 ? push_retries_v / per_side_ops : 0.0;
		state.counters["waits_per_op"] =
			per_side_ops > 0.0 ? pop_retries_v / per_side_ops : 0.0;
	}
	// Every worker reports only its own work; google/benchmark sums them.
	state.SetItemsProcessed(state.iterations() * static_cast<i64>(ops));
}

template <typename Stack>
auto producer_consumer(benchmark::State &state) -> void {
	static Shared<Stack> shared;

	const int tid = state.thread_index();
	const int threads = state.threads();
	const bool is_producer = (tid % 2 == 0);
	const auto ops = static_cast<size_t>(state.range(0));

	const size_t prefill = (static_cast<size_t>(threads) / 2) * ops / 2;
	Stack *sp = shared.acquire(tid, threads, prefill);

	for (auto _ : state) {
		if (is_producer) {
			i64 retries = 0;
			for (size_t i = 0; i < ops; ++i) {
				const int v = static_cast<int>(i + (tid * ops));
				while (!sp->push(v)) {
					++retries;
					std::this_thread::yield();
				}
			}
			shared.push_retries.fetch_add(retries, memorder::relaxed);
		} else {
			i64 retries = 0;
			for (std::size_t i = 0; i < ops; ++i) {
				std::optional<int> v;
				while (!(v = sp->pop())) {
					++retries;
					std::this_thread::yield();
				}
				benchmark::DoNotOptimize(*v);
			}
			shared.pop_retries.fetch_add(retries, memorder::relaxed);
		}
	}

	shared.release(tid, state);
	if (tid == 0) {
		const auto push_retries_v =
			static_cast<double>(shared.push_retries.load());
		const auto pop_retries_v =
			static_cast<double>(shared.pop_retries.load());
		// Producers and consumers each perform `ops * threads / 2` logical
		// operations, so the same denominator serves both rates.
		const auto per_side_ops = static_cast<double>(state.iterations()) *
								  static_cast<double>(ops) *
								  static_cast<double>(threads / 2);

		state.counters["push_retries"] = push_retries_v;
		state.counters["pop_retries"] = pop_retries_v;
		state.counters["fail_rate"] =
			per_side_ops > 0.0 ? push_retries_v / per_side_ops : 0.0;
		// `pop_retries` counts benchmark-visible spins per successful pop.
		state.counters["waits_per_op"] =
			per_side_ops > 0.0 ? pop_retries_v / per_side_ops : 0.0;
	}
	// Each worker performs `ops` logical operations; report only our own.
	state.SetItemsProcessed(state.iterations() * static_cast<i64>(ops));
}

/// Producer/consumer with an explicit prefill.  Prefill == capacity starts
/// from a full stack (push elimination); Prefill == 0 starts empty (pop
/// elimination).  Producers and consumers do the same number of operations.
template <typename Stack, std::size_t Prefill>
auto producer_consumer_prefilled(benchmark::State &state) -> void {
	static Shared<Stack> shared;

	const int tid = state.thread_index();
	const int threads = state.threads();
	const bool is_producer = (tid % 2 == 0);
	const auto ops = static_cast<std::size_t>(state.range(0));

	Stack *sp = shared.acquire(tid, threads, Prefill);

	for (auto _ : state) {
		if (is_producer) {
			i64 retries = 0;
			for (std::size_t i = 0; i < ops; ++i) {
				const int v = static_cast<int>(i + (tid * ops));
				while (!sp->push(v)) {
					++retries;
					std::this_thread::yield();
				}
			}
			shared.push_retries.fetch_add(retries, memorder::relaxed);
		} else {
			i64 retries = 0;
			for (std::size_t i = 0; i < ops; ++i) {
				std::optional<int> v;
				while (!(v = sp->pop())) {
					++retries;
					std::this_thread::yield();
				}
				benchmark::DoNotOptimize(*v);
			}
			shared.pop_retries.fetch_add(retries, memorder::relaxed);
		}
	}

	shared.release(tid, state);
	if (tid == 0) {
		const auto push_retries_v =
			static_cast<double>(shared.push_retries.load());
		const auto pop_retries_v =
			static_cast<double>(shared.pop_retries.load());
		// Producers and consumers each perform `ops * threads / 2` logical
		// operations, so the same denominator serves both rates.
		const auto per_side_ops = static_cast<double>(state.iterations()) *
								  static_cast<double>(ops) *
								  static_cast<double>(threads / 2);
		state.counters["push_retries"] = push_retries_v;
		state.counters["pop_retries"] = pop_retries_v;
		state.counters["fail_rate"] =
			per_side_ops > 0.0 ? push_retries_v / per_side_ops : 0.0;
		state.counters["waits_per_op"] =
			per_side_ops > 0.0 ? pop_retries_v / per_side_ops : 0.0;
	}
	// Each worker performs `ops` logical operations; report only our own.
	state.SetItemsProcessed(state.iterations() * static_cast<i64>(ops));
}

/// Imbalanced producer/consumer split: Producers threads push and threads -
/// Producers threads pop, but both sides perform the same *total* number of
/// operations.  This forces sustained full/empty pressure without deadlock.
///
/// `items/s` counts stack operations (pushes + pops), consistent with the
/// other scenarios; it is not a producer-consumer transfer rate.
template <typename Stack, int Producers>
auto imbalanced(benchmark::State &state) -> void {
	static_assert(Producers > 0);

	static Shared<Stack> shared;

	const int tid = state.thread_index();
	const int threads = state.threads();
	const int consumers = threads - Producers;
	if (consumers <= 0) {
		state.SkipWithError("imbalanced: need at least one consumer");
		return;
	}

	const auto total = static_cast<std::size_t>(state.range(0));
	const auto producer_ops = total / static_cast<std::size_t>(Producers);
	const auto consumer_ops = total / static_cast<std::size_t>(consumers);
	const bool is_producer = (tid < Producers);

	Stack *sp = shared.acquire(tid, threads, 0);
	const auto my_ops = is_producer ? producer_ops : consumer_ops;

	for (auto _ : state) {
		if (is_producer) {
			i64 retries = 0;
			for (std::size_t i = 0; i < producer_ops; ++i) {
				const int v = static_cast<int>(i + (tid * producer_ops));
				while (!sp->push(v)) {
					++retries;
					std::this_thread::yield();
				}
			}
			shared.push_retries.fetch_add(retries, memorder::relaxed);
		} else {
			i64 retries = 0;
			for (std::size_t i = 0; i < consumer_ops; ++i) {
				std::optional<int> v;
				while (!(v = sp->pop())) {
					++retries;
					std::this_thread::yield();
				}
				benchmark::DoNotOptimize(*v);
			}
			shared.pop_retries.fetch_add(retries, memorder::relaxed);
		}
	}

	shared.release(tid, state);
	if (tid == 0) {
		const auto push_retries_v =
			static_cast<double>(shared.push_retries.load());
		const auto pop_retries_v =
			static_cast<double>(shared.pop_retries.load());
		// Producer and consumer populations can differ; use each side's own
		// logical operation count as the denominator.
		const auto producer_total = static_cast<double>(state.iterations()) *
									static_cast<double>(producer_ops) *
									static_cast<double>(Producers);
		const auto consumer_total = static_cast<double>(state.iterations()) *
									static_cast<double>(consumer_ops) *
									static_cast<double>(consumers);
		state.counters["push_retries"] = push_retries_v;
		state.counters["pop_retries"] = pop_retries_v;
		state.counters["fail_rate"] =
			producer_total > 0.0 ? push_retries_v / producer_total : 0.0;
		state.counters["waits_per_op"] =
			consumer_total > 0.0 ? pop_retries_v / consumer_total : 0.0;
	}
	// Report this thread's own logical operation count, not the global total.
	state.SetItemsProcessed(state.iterations() * static_cast<i64>(my_ops));
}

// NOLINTBEGIN(bugprone-throwing-static-initialization)

BENCHMARK_TEMPLATE(push_single, MutexStack)
	->Name("Mutex/Push_Single")
	->Arg(static_cast<i64>(OPS_SINGLE))
	->Iterations(2000)
	->UseManualTime()
	->Unit(benchmark::kNanosecond)
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(push_single, LFStack)
	->Name("LockFree/Push_Single")
	->Arg(static_cast<i64>(OPS_SINGLE))
	->Iterations(2000)
	->UseManualTime()
	->Unit(benchmark::kNanosecond)
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(pop_single, MutexStack)
	->Name("Mutex/Pop_Single")
	->Arg(static_cast<i64>(OPS_SINGLE))
	->Iterations(2000)
	->UseManualTime()
	->Unit(benchmark::kNanosecond)
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(pop_single, LFStack)
	->Name("LockFree/Pop_Single")
	->Arg(static_cast<i64>(OPS_SINGLE))
	->Iterations(2000)
	->UseManualTime()
	->Unit(benchmark::kNanosecond)
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(mixed_multi, MutexStack)
	->Name("Mutex/Mixed_Multi")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(1)
	->Threads(2)
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(mixed_multi, LFStack)
	->Name("LockFree/Mixed_Multi")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(1)
	->Threads(2)
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer, MutexStack)
	->Name("Mutex/Producer_Consumer")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(2)
	->Threads(4)
	->Threads(8)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer, LFStack)
	->Name("LockFree/Producer_Consumer")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(2)
	->Threads(4)
	->Threads(8)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(push_single, EmiStack)
	->Name("ElimiBackoff/Push_Single")
	->Arg(static_cast<i64>(OPS_SINGLE))
	->Iterations(2000)
	->UseManualTime()
	->Unit(benchmark::kNanosecond)
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(pop_single, EmiStack)
	->Name("ElimiBackoff/Pop_Single")
	->Arg(static_cast<i64>(OPS_SINGLE))
	->Iterations(2000)
	->UseManualTime()
	->Unit(benchmark::kNanosecond)
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(mixed_multi, EmiStack)
	->Name("ElimiBackoff/Mixed_Multi")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(1)
	->Threads(2)
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer, EmiStack)
	->Name("ElimiBackoff/Producer_Consumer")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(2)
	->Threads(4)
	->Threads(8)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

// ── Scenarios that specifically exercise elimination ───────────────────────

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiSlot16, 64)
	->Name("ElimiBackoff/Slots16/FullContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiSlot32, 64)
	->Name("ElimiBackoff/Slots32/FullContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiSlot64, 64)
	->Name("ElimiBackoff/Slots64/FullContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiSlot128, 64)
	->Name("ElimiBackoff/Slots128/FullContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiCapacity256, 0)
	->Name("ElimiBackoff/Capacity256/EmptyContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiCapacity1024, 0)
	->Name("ElimiBackoff/Capacity1024/EmptyContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(4)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiSmall, 64)
	->Name("ElimiBackoff/FullContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(2)
	->Threads(4)
	->Threads(8)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(producer_consumer_prefilled, EmiSmall, 0)
	->Name("ElimiBackoff/EmptyContention")
	->Arg(static_cast<i64>(OPS_MULTI))
	->Threads(2)
	->Threads(4)
	->Threads(8)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(imbalanced, EmiSmall, 1)
	->Name("ElimiBackoff/Imbalanced_1P4C")
	->Arg(8192)
	->Threads(5)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

BENCHMARK_TEMPLATE(imbalanced, EmiSmall, 4)
	->Name("ElimiBackoff/Imbalanced_4P1C")
	->Arg(8192)
	->Threads(5)
	->Iterations(2000)
	->UseRealTime()
	->Apply(add_extra_stats);

/// Compact terminal reporter: two lines per benchmark.  The first line has
/// the aggregate mean plus CPU/throughput/latency/RSS/counters; the second has
/// the distribution statistics.  The JSONReporter keeps the full detail.
class CompactReporter : public benchmark::BenchmarkReporter {
public:
	auto ReportContext(const Context &) -> bool override {
		auto &out = GetOutputStream();
		out << "Benchmark | mean | CV | items/s | ns/op | CPU ns | CPU util | "
			   "RSS KB | stack KB | push_retries | pop_retries | fail | waits/op\n";
		out << "-----------------------------------------------------------\n";
		return true;
	}

	auto ReportRuns(const vec<Run> &reports) -> void override {
		if (reports.empty()) {
			return;
		}
		// BenchmarkReporter::ReportRuns is called once with the individual
		// repetitions and once with the aggregates.  With repetitions > 1,
		// wait for the aggregate call so that only one compact line is printed.
		if (reports.front().run_type != Run::RT_Aggregate &&
			reports.front().repetitions > 1) {
			return;
		}

		const Run *mean = nullptr;
		const Run *cv = nullptr;
		for (const auto &run : reports) {
			if (run.run_type != Run::RT_Aggregate) {
				continue;
			}
			if (run.aggregate_name == "mean") {
				mean = &run;
			} else if (run.aggregate_name == "cv") {
				cv = &run;
			}
		}

		const Run *base = mean != nullptr ? mean : &reports.front();

		auto counter = [&base](const char *name) -> double {
			const auto it = base->counters.find(name);
			return it == base->counters.end() ? 0.0 : it->second.value;
		};

		// kTime statistics are rescaled by google/benchmark;
		// GetAdjustedRealTime turns them back into "per iteration" values.  The
		// NOT_ENOUGH_SAMPLES sentinel comes out negative, so the reporter can
		// print "n/a".
		auto stat_time = [&reports](const char *name) -> double {
			for (const auto &run : reports) {
				if (run.run_type == Run::RT_Aggregate &&
					run.aggregate_name == name) {
					return run.GetAdjustedRealTime();
				}
			}
			return -1.0;
		};

		// kPercentage statistics (jitter) are stored as a fraction and must not
		// be divided by the iteration count.
		auto stat_ratio = [&reports](const char *name) -> double {
			for (const auto &run : reports) {
				if (run.run_type == Run::RT_Aggregate &&
					run.aggregate_name == name) {
					return run.real_accumulated_time;
				}
			}
			return 0.0;
		};

		auto &out = GetOutputStream();
		out << std::fixed << std::setprecision(2);

		const double items_per_second = counter("items_per_second");
		// Equivalent per-operation latency: each worker runs its own operations
		// serially, so the thread count converts a global rate into ns/op.
		// imbalanced() gives producers and consumers different workloads, so a
		// single derived ns/op is not meaningful there.
		const bool imbalanced =
			base->run_name.str().find("Imbalanced") != std::string::npos;
		// With UseManualTime the real-time side covers only the timed region
		// while CPU time covers the whole iteration, so their ratio is not a
		// utilisation figure.
		const bool manual_time =
			base->run_name.str().find("manual_time") != std::string::npos;
		const double ns_per_op =
			!imbalanced && items_per_second > 0.0
				? static_cast<double>(base->threads) * 1e9 / items_per_second
				: 0.0;
		// cpu_accumulated_time and real_accumulated_time are both summed over
		// worker threads, so their ratio is the average per-thread CPU
		// utilisation (0..1), not a core count.  Multiply by base->threads if
		// the number of busy cores is wanted.
		const double cpu_util =
			base->real_accumulated_time > 0.0
				? base->cpu_accumulated_time / base->real_accumulated_time
				: 0.0;

		out << base->run_name.str() << " | " << base->GetAdjustedRealTime()
			<< " ns | CV "
			// `cv` stores the coefficient of variation as a fraction
			// (0.05 == 5%), so scale it before printing a percentage.
			<< (cv != nullptr ? cv->real_accumulated_time * 100.0 : 0.0)
			<< "% | " << items_per_second / 1e6 << " M/s | ";
		if (imbalanced) {
			out << "n/a";
		} else {
			out << ns_per_op;
		}
		out << " | " << base->GetAdjustedCPUTime() << " | ";
		if (manual_time) {
			out << "n/a";
		} else {
			out << cpu_util * 100.0 << "%";
		}
		out << " | " << counter("rss_kb") << " | "
			<< counter("stack_bytes") / 1024.0 << " | "
			<< counter("push_retries") << " | " << counter("pop_retries")
			<< " | " << counter("fail_rate") * 100.0 << "% | "
			<< counter("waits_per_op") << '\n';

		auto print_ns = [&out](double ns) {
			if (ns < 0.0) {
				out << "n/a";
			} else {
				out << ns;
			}
		};

		out << "  stats: p50=";
		print_ns(stat_time("p50"));
		out << " p95=";
		print_ns(stat_time("p95"));
		out << " p99=";
		print_ns(stat_time("p99"));
		out << " ci95=[";
		print_ns(stat_time("ci95_low"));
		out << ", ";
		print_ns(stat_time("ci95_high"));
		out << "] jitter=" << stat_ratio("jitter") * 100.0 << "% bcet=";
		print_ns(stat_time("bcet"));
		out << " wcet=";
		print_ns(stat_time("wcet"));
		out << '\n';
	}
};

#if BENCH_COUNT_ALLOCS
/// Feeds the process-wide allocator counters to google/benchmark's memory
/// measurement pass (16 extra iterations per repetition, outside the timed
/// loop).  Registered only when BENCH_COUNT_ALLOCS is on.
class CountingMemoryManager : public benchmark::MemoryManager {
public:
	auto Start() -> void override { alloc_stats::reset(); }
	auto Stop(Result &result) -> void override {
		result.num_allocs = alloc_stats::alloc_count.load(memorder::relaxed);
		result.total_allocated_bytes =
			alloc_stats::alloc_bytes.load(memorder::relaxed);
		result.max_bytes_used = alloc_stats::peak_bytes.load(memorder::relaxed);
		result.net_heap_growth =
			alloc_stats::live_bytes.load(memorder::relaxed);
	}
};
#endif

// ── Markdown report generation ──────────────────────────────────────────────
#if defined(BENCH_REPORT_SCRIPT)
constexpr str_vw REPORT_SCRIPT = BENCH_REPORT_SCRIPT;
#else
constexpr str_vw REPORT_SCRIPT = "scripts/benchmark_report.py";
#endif

#if defined(BENCH_PYTHON)
constexpr str_vw REPORT_PYTHON = BENCH_PYTHON;
#else
constexpr str_vw REPORT_PYTHON = "python";
#endif

#if defined(BENCH_PRESET_NAME)
constexpr str_vw DEFAULT_PRESET = BENCH_PRESET_NAME;
#else
constexpr str_vw DEFAULT_PRESET = "local";
#endif

/// Filesystem-safe, lower-case form of a preset name.
auto slugify(str_vw text) -> str {
	str out;
	out.reserve(text.size());
	for (const char raw : text) {
		const auto c = static_cast<unsigned char>(raw);
		if (std::isalnum(c) != 0) {
			out.push_back(static_cast<char>(std::tolower(c)));
		} else if (!out.empty() && out.back() != '-') {
			out.push_back('-');
		}
	}
	while (!out.empty() && out.back() == '-') {
		out.pop_back();
	}
	return out.empty() ? str{"local"} : out;
}

/// Local calendar date as YYYY-MM-DD.
auto local_date() -> str {
	const std::time_t now = std::time(nullptr);
	std::tm local{};
#if defined(_WIN32)
	localtime_s(&local, &now);
#else
	localtime_r(&now, &local);
#endif
	char buffer[16]{};
	(void)std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local);
	return buffer;
}

/// Run the post-processing script and write
/// `benchmark/bench_logs/<date>-<preset>-<profile>-BENCH.md`.
auto run_report(str_vw json_path, str_vw preset, str_vw profile,
				str_vw exe_path, i64 peak_rss_kb) -> void {
	const str directory = "benchmark/bench_logs";
	const str markdown = directory + "/" + local_date() + "-" + slugify(preset) +
						 "-" + str(profile) + "-BENCH.md";
	std::error_code ec;
	std::filesystem::create_directories(directory, ec);
	if (ec) {
		std::cerr << "warning: cannot create " << directory << ": "
				  << ec.message() << '\n';
		return;
	}
	const str inner = "\"" + str(REPORT_PYTHON) + "\" \"" +
					  str(REPORT_SCRIPT) + "\" --json \"" + str(json_path) +
					  "\" --markdown \"" + markdown + "\" --preset \"" +
					  str(preset) + "\" --profile \"" + str(profile) +
					  "\" --exe \"" + str(exe_path) + "\" --peak-rss " +
					  std::to_string(peak_rss_kb) + " --quiet";
	// `cmd /c` strips the outer quotes when the command starts with one, so add
	// an extra pair around the whole command on Windows.
#if defined(_WIN32)
	const str command = "cmd /c \"" + inner + "\"";
#else
	const str command = inner;
#endif
	const int result = std::system(command.c_str());
	if (result != 0) {
		std::cerr << "warning: report generation failed (exit " << result
				  << ")\n";
		return;
	}
	std::cout << "Report written to " << markdown << '\n';
}

} // namespace
// NOLINTEND(bugprone-throwing-static-initialization)

auto main(int argc, char **argv) -> int {

	bool has_repetitions = false;
	bool has_interleaving = false;
	bool list_only = false;
	str out_path = "benchmark_results.json";
	str profile = "quick";
	str preset = str(DEFAULT_PRESET);

	// `--profile=quick|full` is ours, not google/benchmark's: drop it from the
	// argv that Initialize() sees.  full=100 repetitions makes P99 meaningful;
	// quick=9 keeps the run short and reports P95/P99 as "n/a".
	//
	// Arguments are copied into `args` and the char* array points into those
	// strings; Initialize() may reorder the array but never edits the text, so
	// this avoids casting away const from a `const char*[]`.
	vec<str> args;
	args.reserve(static_cast<std::size_t>(argc) + 4);
	args.emplace_back(argv[0]);
	for (int i = 1; i < argc; ++i) {
		str_vw arg = argv[i];
		constexpr str_vw profile_prefix = "--profile=";
		if (arg.starts_with(profile_prefix)) {
			profile = str(arg.substr(profile_prefix.size()));
			if (profile != "quick" && profile != "full") {
				std::cerr << "unknown --profile value: " << profile
						  << " (expected quick or full)\n";
				return 1;
			}
			continue;
		}
		constexpr str_vw preset_prefix = "--bench-preset=";
		if (arg.starts_with(preset_prefix)) {
			preset = str(arg.substr(preset_prefix.size()));
			continue;
		}
		if (arg.starts_with("--benchmark_list_tests"))
			list_only = true;
		if (arg.starts_with("--benchmark_repetitions"))
			has_repetitions = true;
		if (arg.starts_with("--benchmark_enable_random_interleaving"))
			has_interleaving = true;
		constexpr str_vw out_prefix = "--benchmark_out=";
		if (arg.starts_with(out_prefix)) {
			out_path = str(arg.substr(out_prefix.size()));
			// Drop the original; a single normalized flag is appended below.
			continue;
		}
		args.emplace_back(arg);
	}

	if (!has_repetitions) {
		args.emplace_back(profile == "full" ? "--benchmark_repetitions=100"
											: "--benchmark_repetitions=9");
	}
	if (!has_interleaving) {
		args.emplace_back("--benchmark_enable_random_interleaving=true");
	}

	// RunSpecifiedBenchmarks(display, file) requires the library's
	// --benchmark_out flag to be present even though we supply our own
	// JSONReporter writing to the same path.
	args.push_back("--benchmark_out=" + out_path);

	// `args` is not modified after this point, so the string buffers stay put.
	vec<char *> new_argv;
	new_argv.reserve(args.size());
	for (auto &arg : args) {
		new_argv.push_back(arg.data());
	}

	int new_argc = static_cast<int>(new_argv.size());
	char **new_argv_ptr = new_argv.data();

	benchmark::Initialize(&new_argc, new_argv_ptr);

	// Use the argc/argv that Initialize() has already filtered; the original
	// argc/argv contain every user flag and would always be reported as
	// unrecognized.
	if (benchmark::ReportUnrecognizedArguments(new_argc, new_argv_ptr)) {
		return 1;
	}

	std::ofstream json_out(out_path);
	if (!json_out) {
		std::cerr << "failed to open benchmark JSON output: " << out_path
				  << '\n';
		return 1;
	}

#if BENCH_COUNT_ALLOCS
	CountingMemoryManager memory_manager;
	benchmark::RegisterMemoryManager(&memory_manager);
#endif

	CompactReporter compact;
	benchmark::JSONReporter json;
	json.SetOutputStream(&json_out);

	benchmark::SetDefaultTimeUnit(benchmark::kNanosecond);
	benchmark::RunSpecifiedBenchmarks(&compact, &json);
	json_out.flush();

	std::cout << "JSON written to " << out_path << '\n';
	benchmark::Shutdown();

	const i64 peak_rss_kb = process_peak_rss_kb();
	if (peak_rss_kb >= 0) {
		std::cout << "# process peak RSS: " << peak_rss_kb << " KiB\n";
	}

	// Turn the JSON into a Markdown log automatically.  `--benchmark_list_tests`
	// never runs anything, so it must not overwrite a real report.
	if (!list_only) {
		std::error_code ec;
		const auto json_size = std::filesystem::file_size(out_path, ec);
		if (!ec && json_size > 0) {
			str exe_path = argv[0];
			std::error_code exe_ec;
			const auto absolute = std::filesystem::absolute(argv[0], exe_ec);
			if (!exe_ec) {
				exe_path = absolute.string();
			}
			run_report(out_path, preset, profile, exe_path, peak_rss_kb);
		}
	}
	return 0;
}
