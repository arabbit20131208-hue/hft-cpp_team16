// simd_test.cpp — the AVX2 / NEON price->tick pass gives exactly the scalar result.
//
// For random sides of a book (0..64 levels, several tick sizes) with valid
// levels and planted bad ones (size <= 0, off-grid, half-tick, negative, NaN,
// inf, huge), checks that simdticks::vectorized() and simdticks::scalar()
// return the same first-bad index, the same ticks before it and the same
// low/high. Also runs LocalBook end to end on the shared-memory layout.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>

#include "local_book.hpp"
#include "shm_layout.hpp"

int main() {
  std::mt19937_64 rng(13);
  const double ticks[] = {0.01, 0.05, 0.25, 1.0, 0.001};
  alignas(64) arena::Level lv[64];
  alignas(32) long long a[64], b[64];
  long cases = 0, bad_cases = 0;
  for (int it = 0; it < 300000; ++it) {
    const double tick = ticks[rng() % 5];
    const double inv = std::round(1.0 / tick);
    const int n = static_cast<int>(rng() % 65);
    const long long base = 100 + static_cast<long long>(rng() % 2000000);
    for (int i = 0; i < n; ++i) {
      lv[i].price = static_cast<double>(base + static_cast<long long>(rng() % 400) - 200) / inv;
      lv[i].quantity = 1 + static_cast<int>(rng() % 1000);
    }
    if (n && rng() % 3 == 0) {  // plant one or two bad levels
      for (int k = 0; k < 1 + static_cast<int>(rng() % 2); ++k) {
        arena::Level& l = lv[rng() % n];
        switch (rng() % 8) {
          case 0: l.quantity = 0; break;
          case 1: l.quantity = -static_cast<int>(rng() % 5); break;
          case 2: l.price += tick * 0.37; break;
          case 3: l.price += tick * 0.5; break;
          case 4: l.price = -l.price; break;
          case 5: l.price = std::numeric_limits<double>::quiet_NaN(); break;
          case 6: l.price = std::numeric_limits<double>::infinity(); break;
          default: l.price = 1e13; break;
        }
      }
    }
    long long lo1 = std::numeric_limits<long long>::max(), hi1 = std::numeric_limits<long long>::min();
    long long lo2 = lo1, hi2 = hi1;
    const int r1 = simdticks::scalar(lv, n, inv, a, lo1, hi1);
    const int r2 = simdticks::vectorized(lv, n, inv, b, lo2, hi2);
    bool same = r1 == r2;
    const int upto = r1 < 0 ? n : r1;
    for (int i = 0; same && i < upto; ++i) same = a[i] == b[i];
    if (same && r1 < 0) same = lo1 == lo2 && hi1 == hi2;
    if (!same) {
      std::printf("MISMATCH it=%d n=%d tick=%g scalar=%d simd=%d lo %lld/%lld hi %lld/%lld\n", it, n, tick,
                  r1, r2, lo1, lo2, hi1, hi2);
      return 1;
    }
    ++cases;
    bad_cases += r1 >= 0;
  }

  // End to end through LocalBook, from an InMsg (aligned shm layout).
  static ipc::InMsg m{};
  for (int i = 0; i < ipc::kShmDepth; ++i) {
    m.bids[i] = {100.00 - 0.01 * i, 10 + i};
    m.asks[i] = {100.02 + 0.01 * i, 20 + i};
  }
  arena::LocalBook book(0.01);
  if (!book.update(m.bids, ipc::kShmDepth, m.asks, ipc::kShmDepth) || book.bid() != 100.00 ||
      book.ask() != 100.02 || book.bid_qty() != 10 || book.quantity(true, 99.69) != 41) {
    std::printf("LocalBook end-to-end check failed\n");
    return 1;
  }
  m.bids[5].price += 0.003;  // off grid -> rejected with that price
  if (book.update(m.bids, ipc::kShmDepth, m.asks, ipc::kShmDepth) ||
      book.last_reject() != arena::LocalBook::Reject::kOffGrid || book.bad_price() != m.bids[5].price) {
    std::printf("LocalBook reject check failed\n");
    return 1;
  }
  std::printf("simd_test (%s): %ld random sides (%ld with a bad level) identical to scalar; LocalBook ok\n",
              HFT_SIMD_KIND, cases, bad_cases);
}
