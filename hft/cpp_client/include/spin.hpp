// spin.hpp — small helpers shared by the gateway and strategy processes:
// a monotonic ns clock, spin-then-yield backoff, core pinning, and a fixed
// latency histogram (no allocation after construction).
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#endif

namespace hft {

// steady_clock is system-wide monotonic (CLOCK_MONOTONIC on Linux,
// mach_absolute_time on macOS), so timestamps compare across processes.
inline std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline void cpu_relax() {
#if defined(__x86_64__) || defined(_M_X64)
  _mm_pause();
#elif defined(__aarch64__)
  asm volatile("yield" ::: "memory");
#endif
}

// Idle wait of the hot threads (gateway tx, strategy): spin for IDLE_SPINS
// empty polls, then sched_yield once. Only used when there is no work.
//
// Phase 6 default depends on the core budget:
//  * enough cores (>= 8 logical: rx/tx/strategy + the feed + the OS each get
//    one) -> never yield. A yield is a syscall; a message that arrives during
//    it, or after the OS took the core away, waits for the thread to come back
//    - that is the 17-23 µs p99.9 ring hop we measured on the Mac while the
//    p50 hop was 83 ns.
//  * few cores (this laptop VM has 2) -> 4096 spins then yield (Phase 5), since
//    a thread that never yields there steals the core its peer needs.
// IDLE_SPINS=N overrides (IDLE_SPINS=4096 is the Phase 5 behaviour).
inline unsigned idle_spin_limit() {
  static const unsigned limit = [] {
    const char* v = std::getenv("IDLE_SPINS");
    if (v && *v) return static_cast<unsigned>(std::strtoul(v, nullptr, 10));
    return std::thread::hardware_concurrency() >= 8 ? ~0u : 4096u;
  }();
  return limit;
}

struct Backoff {
  unsigned spins = 0;
  void idle() {
    if (spins < ~0u) ++spins;  // saturate: "never yield" must not wrap round to a yield
    if (spins < idle_spin_limit()) {
      cpu_relax();
    } else {
      spins = 0;
      std::this_thread::yield();
    }
  }
  void reset() { spins = 0; }
};

// Linux: hard-pin to `core` (pthread_setaffinity_np); with isolcpus/nohz_full
// on that core nothing else is scheduled there.
// macOS: there is no affinity API on Apple Silicon. We raise the thread to the
// USER_INTERACTIVE QoS class, which keeps it on performance cores instead of
// efficiency cores; `core` is ignored. PIN=0 disables both. Returns true if
// anything was applied.
inline bool pin_current_thread(int core) {
  static const bool disabled = [] {  // PIN=0: leave scheduling to the OS (for A/B runs)
    const char* v = std::getenv("PIN");
    return v && v[0] == '0';
  }();
  if (disabled) return false;
#if defined(__linux__)
  if (core < 0) return false;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(core, &set);
  return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0;
#elif defined(__APPLE__)
  (void)core;
  return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
#else
  (void)core;
  return false;
#endif
}

inline int env_int(const char* key, int def) {
  const char* v = std::getenv(key);
  return v && *v ? std::atoi(v) : def;
}

// Latency histogram: 32 ns buckets up to ~131 µs, then a coarse tail of
// 64 µs buckets up to ~2 s. Percentiles are bucket upper bounds.
class LatencyHist {
 public:
  void add(std::int64_t ns) {
    if (ns < 0) ns = 0;
    ++count_;
    if (ns < kFine * kFineWidth) {
      ++fine_[static_cast<std::size_t>(ns / kFineWidth)];
    } else {
      const std::int64_t i = (ns - kFine * kFineWidth) / kCoarseWidth;
      ++coarse_[static_cast<std::size_t>(i < kCoarse ? i : kCoarse - 1)];
    }
  }
  std::int64_t count() const { return count_; }
  // q in [0, 100].
  std::int64_t percentile_ns(double q) const {
    if (count_ == 0) return 0;
    const auto rank = static_cast<std::int64_t>(q / 100.0 * static_cast<double>(count_ - 1));
    std::int64_t seen = 0;
    for (std::size_t i = 0; i < fine_.size(); ++i)
      if ((seen += fine_[i]) > rank) return static_cast<std::int64_t>(i + 1) * kFineWidth;
    for (std::size_t i = 0; i < coarse_.size(); ++i)
      if ((seen += coarse_[i]) > rank)
        return kFine * kFineWidth + static_cast<std::int64_t>(i + 1) * kCoarseWidth;
    return kFine * kFineWidth + kCoarse * kCoarseWidth;
  }
  void print(const char* label) const {
    std::fprintf(stderr, "%s n=%lld p50=%lld p90=%lld p99=%lld p99.9=%lld ns\n", label,
                 static_cast<long long>(count_), static_cast<long long>(percentile_ns(50)),
                 static_cast<long long>(percentile_ns(90)), static_cast<long long>(percentile_ns(99)),
                 static_cast<long long>(percentile_ns(99.9)));
  }

 private:
  static constexpr std::int64_t kFine = 4096, kFineWidth = 32;
  static constexpr std::int64_t kCoarse = 32768, kCoarseWidth = 65536;
  std::array<std::int64_t, kFine> fine_{};
  std::array<std::int64_t, kCoarse> coarse_{};
  std::int64_t count_ = 0;
};

}  // namespace hft
