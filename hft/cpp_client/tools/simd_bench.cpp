// simd_bench.cpp — the strategy's price->tick pass: scalar vs AVX2/NEON.
//
// Takes the book_snapshot lines of a tape, decodes each once into the
// shared-memory layout (InMsg: alignas(64), up to 32 levels per side), then
// times both sides' pass over every snapshot. Batch of 64 snapshots per
// sample, median of 7 runs. Also times the whole LocalBook::update (which
// uses the vector pass) for context.
//
// Usage: simd_bench TAPE.jsonl
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "book_decoder.hpp"
#include "local_book.hpp"
#include "shm_layout.hpp"

namespace {
using Clock = std::chrono::steady_clock;
constexpr int kBatch = 64, kRuns = 7;
volatile long long g_sink = 0;

template <class Op>
double bench(const char* label, std::size_t n, Op op) {
  for (std::size_t i = 0; i < std::min<std::size_t>(n, 5000); ++i) op(i);
  std::vector<double> p50s;
  for (int run = 0; run < kRuns; ++run) {
    std::vector<double> per;
    for (std::size_t i = 0; i + kBatch <= n; i += kBatch) {
      const auto t0 = Clock::now();
      for (int j = 0; j < kBatch; ++j) op(i + j);
      per.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kBatch);
    }
    std::sort(per.begin(), per.end());
    p50s.push_back(per[per.size() / 2]);
  }
  std::sort(p50s.begin(), p50s.end());
  std::printf("%-22s p50_ns=%.1f per snapshot\n", label, p50s[kRuns / 2]);
  return p50s[kRuns / 2];
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: simd_bench TAPE.jsonl\n");
    return 2;
  }
  std::vector<ipc::InMsg> msgs;
  std::ifstream in(argv[1]);
  for (std::string line; std::getline(in, line);) {
    if (line.rfind("{\"msg\":", 0) == 0) line = line.substr(7, line.find_last_of('}') - 7);
    ipc::InMsg m{};
    fastjson::BookFields f;
    if (fastjson::decode_book(line, f, m.bids, m.asks, ipc::kShmDepth) != fastjson::Status::kOk) continue;
    m.bid_count = static_cast<std::uint8_t>(f.bid_count);
    m.ask_count = static_cast<std::uint8_t>(f.ask_count);
    msgs.push_back(m);
  }
  if (msgs.size() < 1000) {
    std::fprintf(stderr, "need at least 1000 book_snapshot lines\n");
    return 2;
  }
  double levels = 0;
  for (auto& m : msgs) levels += m.bid_count + m.ask_count;
  std::printf("simd_bench: %zu snapshots, %.1f levels each, kernel=%s, batch=%d, median of %d runs\n",
              msgs.size(), levels / msgs.size(), HFT_SIMD_KIND, kBatch, kRuns);

  alignas(32) static long long out[64];
  const double inv = 100.0;
  auto pass = [&](bool simd) {
    return [&, simd](std::size_t i) {
      const ipc::InMsg& m = msgs[i];
      long long lo = std::numeric_limits<long long>::max(), hi = std::numeric_limits<long long>::min();
      if (simd) {
        simdticks::vectorized(m.bids, m.bid_count, inv, out, lo, hi);
        simdticks::vectorized(m.asks, m.ask_count, inv, out + 32, lo, hi);
      } else {
        simdticks::scalar(m.bids, m.bid_count, inv, out, lo, hi);
        simdticks::scalar(m.asks, m.ask_count, inv, out + 32, lo, hi);
      }
      g_sink = g_sink + lo + hi + out[0];
    };
  };
  const double s = bench("price->tick scalar", msgs.size(), pass(false));
  const double v = bench("price->tick simd", msgs.size(), pass(true));
  arena::LocalBook book(0.01);
  bench("LocalBook::update", msgs.size(), [&](std::size_t i) {
    const ipc::InMsg& m = msgs[i];
    g_sink = g_sink + book.update(m.bids, m.bid_count, m.asks, m.ask_count);
  });
  std::printf("speedup %.2fx\n", s / v);
}
