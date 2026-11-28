// simd_ticks.hpp — Phase 5: the strategy's per-snapshot price -> tick pass,
// vectorized (AVX2 on x86-64, NEON on Apple Silicon / AArch64), with the
// scalar loop as the reference and the fallback.
//
// For each level i of one side of a snapshot, LocalBook::update needs
//     x      = price * inv_tick
//     t      = llround(x)                 (the level's tick)
//     valid  = qty > 0 && price > 0 && x < 1e12 && |x - t| < 1e-6
//     low    = min(t), high = max(t)
// and, on the first invalid level, which one it was (for the reject reason).
//
// Vector version: 4 levels per step (AVX2) or 2 (NEON). Prices and
// quantities are de-interleaved from the 16-byte Level structs, rounded with
// round-to-nearest (equal to llround whenever |x - t| < 1e-6, i.e. for every
// valid level), checked lane-wise, and min/max kept in vector registers. The
// first step that contains an invalid lane stops the vector loop; the scalar
// loop then finishes from that step, so the first bad index and every output
// are exactly the scalar ones (tests/simd_test.cpp checks this).
//
// Input: arena::Level arrays ({double price; int quantity;}, 16 bytes). In the shared-memory InMsg they are alignas(64);
// the tick output arrays in LocalBook are alignas(32), so the AVX2 stores are
// aligned. Build with HFT_SIMD=0 to compile the scalar loop only.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

#ifndef HFT_SIMD
#define HFT_SIMD 1
#endif
#if HFT_SIMD && defined(__AVX2__)
#include <immintrin.h>
#define HFT_SIMD_KIND "avx2"
#elif HFT_SIMD && (defined(__aarch64__) || defined(__ARM_NEON))
#include <arm_neon.h>
#define HFT_SIMD_KIND "neon"
#else
#define HFT_SIMD_KIND "scalar"
#endif

namespace simdticks {

// Reference: exactly LocalBook's Phase 2-4 loop. Returns -1 if every level is
// valid, else the index of the first invalid one (outputs before it are set).
template <class Level>
inline int scalar(const Level* lv, int n, double inv_tick, long long* out,
                  long long& low, long long& high, int from = 0) {
  for (int i = from; i < n; ++i) {
    if (lv[i].quantity <= 0) return i;
    const double price = lv[i].price;
    if (!std::isfinite(price) || price <= 0) return i;
    const double x = price * inv_tick;
    if (!(x < 1e12)) return i;
    const long long t = std::llround(x);
    if (!(std::abs(x - static_cast<double>(t)) < 1e-6)) return i;
    out[i] = t;
    if (t < low) low = t;
    if (t > high) high = t;
  }
  return -1;
}

// Vector pass + scalar tail. Same contract and results as scalar().
template <class Level>
inline int vectorized(const Level* lv, int n, double inv_tick, long long* out,
                      long long& low, long long& high) {
  static_assert(sizeof(Level) == 16 && offsetof(Level, price) == 0 && offsetof(Level, quantity) == 8,
                "the vector loads assume {double price; int quantity;} in 16 bytes");
  int i = 0;
#if HFT_SIMD && defined(__AVX2__)
  if (n >= 4) {
    const __m256d inv = _mm256_set1_pd(inv_tick), zero = _mm256_setzero_pd();
    const __m256d lim = _mm256_set1_pd(1e12), eps = _mm256_set1_pd(1e-6);
    const __m256d sign = _mm256_set1_pd(-0.0);
    const __m256d magic = _mm256_set1_pd(4503599627370496.0);  // 2^52: double -> int64 for 0 <= v < 2^52
    __m256d vlo = _mm256_set1_pd(static_cast<double>(low));
    __m256d vhi = _mm256_set1_pd(static_cast<double>(high));
    for (; i + 4 <= n; i += 4) {
      const double* p = &lv[i].price;
      const __m256d a = _mm256_loadu_pd(p);      // p0 q0 p1 q1
      const __m256d b = _mm256_loadu_pd(p + 4);  // p2 q2 p3 q3
      const __m256d px = _mm256_permute4x64_pd(_mm256_unpacklo_pd(a, b), 0xD8);  // p0 p1 p2 p3
      const __m256i qw = _mm256_permute4x64_epi64(_mm256_castpd_si256(_mm256_unpackhi_pd(a, b)), 0xD8);
      // int32 quantity sits in the low half of each 64-bit word; << 32 keeps its sign.
      const __m256i qok = _mm256_cmpgt_epi64(_mm256_slli_epi64(qw, 32), _mm256_setzero_si256());
      const __m256d x = _mm256_mul_pd(px, inv);
      const __m256d r = _mm256_round_pd(x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
      const __m256d err = _mm256_andnot_pd(sign, _mm256_sub_pd(x, r));
      __m256d ok = _mm256_and_pd(_mm256_cmp_pd(px, zero, _CMP_GT_OQ), _mm256_cmp_pd(x, lim, _CMP_LT_OQ));
      ok = _mm256_and_pd(ok, _mm256_cmp_pd(err, eps, _CMP_LT_OQ));
      ok = _mm256_and_pd(ok, _mm256_castsi256_pd(qok));
      if (_mm256_movemask_pd(ok) != 0xF) break;  // scalar finishes from here
      // r is an integer in (0, 1e12): add 2^52 and the low mantissa bits are r.
      const __m256i t = _mm256_sub_epi64(_mm256_castpd_si256(_mm256_add_pd(r, magic)),
                                         _mm256_castpd_si256(magic));
      _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), t);
      vlo = _mm256_min_pd(vlo, r);
      vhi = _mm256_max_pd(vhi, r);
    }
    alignas(32) double l4[4], h4[4];
    _mm256_store_pd(l4, vlo);
    _mm256_store_pd(h4, vhi);
    for (int k = 0; i > 0 && k < 4; ++k) {  // i > 0: at least one step stored ticks  // ticks < 2^52, so the double <-> int64 trip is exact
      if (static_cast<long long>(l4[k]) < low) low = static_cast<long long>(l4[k]);
      if (static_cast<long long>(h4[k]) > high) high = static_cast<long long>(h4[k]);
    }
  }
#elif HFT_SIMD && (defined(__aarch64__) || defined(__ARM_NEON))
  if (n >= 2) {
    const float64x2_t inv = vdupq_n_f64(inv_tick), zero = vdupq_n_f64(0.0);
    const float64x2_t lim = vdupq_n_f64(1e12), eps = vdupq_n_f64(1e-6);
    int64x2_t vlo = vdupq_n_s64(low), vhi = vdupq_n_s64(high);
    for (; i + 2 <= n; i += 2) {
      const float64x2x2_t pq = vld2q_f64(&lv[i].price);  // val[0] = p0 p1, val[1] = q0 q1 (as bits)
      const float64x2_t px = pq.val[0];
      const int64x2_t qw = vshlq_n_s64(vreinterpretq_s64_f64(pq.val[1]), 32);
      const uint64x2_t qok = vcgtq_s64(qw, vdupq_n_s64(0));
      const float64x2_t x = vmulq_f64(px, inv);
      const float64x2_t r = vrndnq_f64(x);
      uint64x2_t ok = vandq_u64(vcgtq_f64(px, zero), vcltq_f64(x, lim));
      ok = vandq_u64(ok, vcltq_f64(vabdq_f64(x, r), eps));
      ok = vandq_u64(ok, qok);
      if ((vgetq_lane_u64(ok, 0) & vgetq_lane_u64(ok, 1)) != ~0ULL) break;
      const int64x2_t t = vcvtq_s64_f64(r);
      vst1q_s64(reinterpret_cast<std::int64_t*>(out + i), t);  // long long vs long on Linux
      vlo = vbslq_s64(vcltq_s64(t, vlo), t, vlo);
      vhi = vbslq_s64(vcgtq_s64(t, vhi), t, vhi);
    }
    const long long l0 = vgetq_lane_s64(vlo, 0), l1 = vgetq_lane_s64(vlo, 1);
    const long long h0 = vgetq_lane_s64(vhi, 0), h1 = vgetq_lane_s64(vhi, 1);
    low = l0 < l1 ? l0 : l1;
    high = h0 > h1 ? h0 : h1;
  }
#endif
  return scalar(lv, n, inv_tick, out, low, high, i);
}

}  // namespace simdticks
