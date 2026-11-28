// decode_bench.cpp — book_snapshot decode cost, Phase 4 path vs Phase 5 path.
//
//   sax+copy   Phase 4 gateway: nlohmann SAX into a BookView, then copy the
//              levels and scalars into an InMsg (what used to fill the slot)
//   fast       Phase 5 gateway: fastjson::decode_book straight into the InMsg
//
// Frames are the book_snapshot lines of a tape (one JSON message per line,
// {"msg": ...} wrappers accepted). Each sample times a batch of 64 frames and
// divides by 64 (single frames are near the clock's resolution on Apple
// Silicon); p50/p99 are over batches, median of 7 runs. The same source is
// built three ways by CMake (native+LTO, portable, no prefetch) so the
// optimization log can attribute the gain.
//
// Usage: decode_bench TAPE.jsonl
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "book_decoder.hpp"
#include "fast_codec.hpp"
#include "shm_layout.hpp"

namespace {

using Clock = std::chrono::steady_clock;
constexpr int kBatch = 64, kRuns = 7;
volatile double g_sink = 0;

std::string unwrap(const std::string& line) {
  static const std::string prefix = "{\"msg\":";
  if (line.compare(0, prefix.size(), prefix) != 0) return line;
  return line.substr(prefix.size(), line.find_last_of('}') - prefix.size());
}

template <class Op>
void bench(const char* label, const std::vector<std::string>& frames, Op op) {
  for (std::size_t i = 0; i < std::min<std::size_t>(frames.size(), 5000); ++i) op(frames[i]);  // warm-up
  std::vector<double> p50s, p99s, rates;
  for (int run = 0; run < kRuns; ++run) {
    std::vector<double> per;
    per.reserve(frames.size() / kBatch);
    const auto t_run = Clock::now();
    for (std::size_t i = 0; i + kBatch <= frames.size(); i += kBatch) {
      const auto t0 = Clock::now();
      for (int j = 0; j < kBatch; ++j) op(frames[i + j]);
      per.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kBatch);
    }
    const double secs = std::chrono::duration<double>(Clock::now() - t_run).count();
    std::sort(per.begin(), per.end());
    p50s.push_back(per[per.size() / 2]);
    p99s.push_back(per[per.size() * 99 / 100]);
    rates.push_back(static_cast<double>(per.size() * kBatch) / secs);
  }
  std::sort(p50s.begin(), p50s.end());
  std::sort(p99s.begin(), p99s.end());
  std::sort(rates.begin(), rates.end());
  std::printf("%-9s p50_ns=%.1f p99_ns=%.1f frames_per_s=%.0f\n", label, p50s[kRuns / 2],
              p99s[kRuns / 2], rates[kRuns / 2]);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: decode_bench TAPE.jsonl\n");
    return 2;
  }
  std::vector<std::string> frames;
  std::ifstream in(argv[1]);
  for (std::string line; std::getline(in, line);) {
    std::string f = unwrap(line);
    if (f.find("\"book_snapshot\"") != std::string::npos) frames.push_back(std::move(f));
  }
  if (frames.size() < 1000) {
    std::fprintf(stderr, "need at least 1000 book_snapshot lines\n");
    return 2;
  }

  arena::FastCodec codec;
  arena::BookView view;
  view.symbol.reserve(128);
  static ipc::InMsg slot;
  long fallbacks = 0;

  std::printf("decode_bench: %zu frames, avg %zu bytes, batch=%d, median of %d runs, build=%s%s\n",
              frames.size(), [&] { std::size_t t = 0; for (auto& f : frames) t += f.size(); return t / frames.size(); }(),
              kBatch, kRuns, HFT_BUILD_LABEL, HFT_PREFETCH ? "" : " (no prefetch)");
  bench("sax+copy", frames, [&](const std::string& f) {
    codec.decode(f, view);
    ipc::put(slot.symbol, view.symbol);
    slot.best_bid = view.best_bid;
    slot.best_ask = view.best_ask;
    slot.mid = view.mid;
    slot.spread = view.spread;
    slot.microprice = view.microprice;
    slot.obi = view.obi;
    const int nb = std::min(view.bid_count, ipc::kShmDepth), na = std::min(view.ask_count, ipc::kShmDepth);
    std::copy(view.bids.begin(), view.bids.begin() + nb, slot.bids);
    std::copy(view.asks.begin(), view.asks.begin() + na, slot.asks);
    g_sink = g_sink + slot.mid;
  });
  bench("fast", frames, [&](const std::string& f) {
    fastjson::BookFields fields;
    if (fastjson::decode_book(f, fields, slot.bids, slot.asks, ipc::kShmDepth) != fastjson::Status::kOk) ++fallbacks;
    ipc::put(slot.symbol, fields.symbol);
    slot.mid = fields.mid;
    g_sink = g_sink + slot.mid;
  });
  std::printf("fast-path fallbacks during the runs: %ld\n", fallbacks);
}
