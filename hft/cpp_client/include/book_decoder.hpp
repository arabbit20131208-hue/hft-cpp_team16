// book_decoder.hpp — Phase 5 fast path for book_snapshot frames.
//
// A single forward pass over the JSON text that writes levels straight into a
// caller-provided array (in the gateway: the shared-memory slot). Compared to
// the nlohmann SAX decoder (FastCodec::decode) it allocates nothing (keys and
// the symbol are string_views into the frame), parses prices without strtod,
// scans strings 16 bytes at a time (SSE2 / NEON), and prefetches the frame
// ahead of the level loop.
//
// Exactness contract: decode_book() either produces exactly what
// FastCodec::decode would, or returns kFallback and the caller uses
// FastCodec::decode. It falls back on anything unusual: escapes in strings,
// numbers it cannot convert exactly, duplicate keys, non-numeric values for
// numeric fields, nested objects/arrays in fields it does not read, more
// levels than `cap`, trailing data.
// tests/decoder_test.cpp checks the contract on random and mutated frames.
#pragma once
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define HFT_SIMD_SSE2 1
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define HFT_SIMD_NEON 1
#endif

#include "local_book.hpp"  // arena::Level

#ifndef HFT_PREFETCH
#define HFT_PREFETCH 1
#endif
#if HFT_PREFETCH
#define HFT_PREFETCH_READ(p) __builtin_prefetch((p), 0, 3)
#define HFT_PREFETCH_WRITE(p) __builtin_prefetch((p), 1, 3)
#else
#define HFT_PREFETCH_READ(p) ((void)0)
#define HFT_PREFETCH_WRITE(p) ((void)0)
#endif

namespace fastjson {

enum class Status { kOk, kNotBook, kFallback };

// Scalar fields of a book_snapshot; the levels go to caller arrays.
struct BookFields {
  std::string_view symbol;  // points into the frame
  double mid = 0, spread = 0, ref = 0, microprice = 0, obi = 0;
  double best_bid = 0, best_ask = 0;
  int bid_count = 0, ask_count = 0;
};

// First '"' or '\\' in [p, end), or end. 16 bytes per step where possible.
inline const char* find_quote_or_escape(const char* p, const char* end) {
#if defined(HFT_SIMD_SSE2)
  const __m128i quote = _mm_set1_epi8('"'), slash = _mm_set1_epi8('\\');
  while (end - p >= 16) {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    const int m = _mm_movemask_epi8(_mm_or_si128(_mm_cmpeq_epi8(v, quote), _mm_cmpeq_epi8(v, slash)));
    if (m) return p + __builtin_ctz(static_cast<unsigned>(m));
    p += 16;
  }
#elif defined(HFT_SIMD_NEON)
  const uint8x16_t quote = vdupq_n_u8('"'), slash = vdupq_n_u8('\\');
  while (end - p >= 16) {
    const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p));
    const uint8x16_t hit = vorrq_u8(vceqq_u8(v, quote), vceqq_u8(v, slash));
    // Narrow 16 byte flags to a 64-bit mask, 4 bits per byte.
    const std::uint64_t m =
        vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
    if (m) return p + (__builtin_ctzll(m) >> 2);
    p += 16;
  }
#endif
  while (p < end && *p != '"' && *p != '\\') ++p;
  return p;
}

namespace detail {

constexpr double kPow10[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                             1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

class Parser {
 public:
  Parser(const char* p, const char* end) : p_(p), end_(end) {}

  bool ws() {
    while (p_ < end_ && (*p_ == ' ' || *p_ == '\n' || *p_ == '\r' || *p_ == '\t')) ++p_;
    return p_ < end_;
  }
  bool eat(char c) {
    if (!ws() || *p_ != c) return false;
    ++p_;
    return true;
  }
  bool peek(char c) { return ws() && *p_ == c; }
  bool at_end() { return !ws(); }

  // A plain-ASCII string without escapes. False otherwise (caller falls back).
  bool string(std::string_view& out) {
    if (!eat('"')) return false;
    const char* q = find_quote_or_escape(p_, end_);
    if (q == end_ || *q == '\\' || !plain_ascii(p_, q)) return false;
    out = std::string_view(p_, static_cast<std::size_t>(q - p_));
    p_ = q + 1;
    return true;
  }

  // Printable ASCII only: control characters are invalid JSON, and bytes >= 0x80
  // need UTF-8 validation, which we leave to the SAX parser.
  static bool plain_ascii(const char* p, const char* end) {
    for (; p < end; ++p)
      if (static_cast<unsigned char>(*p) < 0x20 || static_cast<unsigned char>(*p) >= 0x80) return false;
    return true;
  }

  // JSON number -> double, exactly as strtod would round it.
  // m / 10^k with m < 2^53 and k <= 22 is one correctly rounded division of two
  // exact doubles, i.e. the correctly rounded decimal value. Anything else goes
  // through strtod on a bounded copy.
  bool number(double& out) {
    if (!ws()) return false;
    const char* start = p_;
    const bool neg = *p_ == '-';
    if (neg) ++p_;
    std::uint64_t m = 0;
    int digits = 0, frac = 0;
    const char* int_start = p_;
    while (p_ < end_ && static_cast<unsigned>(*p_ - '0') < 10) {
      if (digits < 19) m = m * 10 + static_cast<unsigned>(*p_ - '0');
      ++digits;
      ++p_;
    }
    if (digits == 0) return false;
    if (*int_start == '0' && digits > 1) return false;  // JSON forbids leading zeros
    if (p_ < end_ && *p_ == '.') {
      ++p_;
      const char* f = p_;
      while (p_ < end_ && static_cast<unsigned>(*p_ - '0') < 10) {
        if (digits < 19) {
          m = m * 10 + static_cast<unsigned>(*p_ - '0');
          ++frac;
        }
        ++digits;
        ++p_;
      }
      if (p_ == f) return false;
    }
    const bool exponent = p_ < end_ && (*p_ == 'e' || *p_ == 'E');
    if (!exponent && digits <= 19 && m < (1ULL << 53) && frac <= 22) {
      double v = static_cast<double>(m);
      if (frac) v /= kPow10[frac];
      out = neg ? -v : v;
      return true;
    }
    while (p_ < end_ && (std::strchr("eE+-0123456789", *p_) != nullptr && *p_ != '\0')) ++p_;
    const std::size_t n = static_cast<std::size_t>(p_ - start);
    char buf[64];
    if (n >= sizeof(buf)) return false;
    std::memcpy(buf, start, n);
    buf[n] = '\0';
    char* e = nullptr;
    out = std::strtod(buf, &e);
    return e == buf + n && std::isfinite(out);
  }

  // Skip a scalar value of a field we do not read, validating it exactly
  // (string, number, true, false, null). Objects and arrays return false: the
  // caller falls back, so malformed nesting is judged by the SAX parser.
  bool skip_value() {
    if (!ws()) return false;
    const char c = *p_;
    if (c == '"') return skip_string();
    if (c == '-' || static_cast<unsigned>(c - '0') < 10) {
      double ignored;
      return number(ignored);
    }
    for (const char* lit : {"true", "false", "null"}) {
      const std::size_t n = std::strlen(lit);
      if (static_cast<std::size_t>(end_ - p_) >= n && std::memcmp(p_, lit, n) == 0) {
        p_ += n;
        return true;
      }
    }
    return false;
  }

  const char* pos() const { return p_; }

 private:
  // A string we do not read, with its escapes validated as JSON requires.
  bool skip_string() {
    ++p_;  // opening quote
    for (;;) {
      const char* q = find_quote_or_escape(p_, end_);
      if (q == end_ || !plain_ascii(p_, q)) return false;
      if (*q == '"') {
        p_ = q + 1;
        return true;
      }
      if (end_ - q < 2) return false;
      const char e = q[1];
      if (e == 'u') {
        return false;  // \uXXXX needs surrogate-pair checks: leave it to the SAX parser
      } else if (std::strchr("\"\\/bfnrt", e) != nullptr && e != '\0') {
        p_ = q + 2;
      } else {
        return false;
      }
    }
  }

  const char* p_;
  const char* end_;
};

// [[price, qty], ...] with the same checks as FastCodec's SAX handler.
inline bool levels(Parser& in, arena::Level* out, int cap, int& count) {
  if (!in.eat('[')) return false;
  count = 0;
  if (in.peek(']')) return in.eat(']');
  for (;;) {
    HFT_PREFETCH_READ(in.pos() + 256);  // the frame ahead of the level loop
    double price, qty;
    if (!in.eat('[') || !in.number(price) || !in.eat(',') || !in.number(qty) || !in.eat(']'))
      return false;
    if (!(price > 0) || !(qty > 0) || qty > INT_MAX || std::floor(qty) != qty) return false;
    if (count == cap) return false;
    out[count++] = {price, static_cast<int>(qty)};
    if (in.eat(',')) continue;
    return in.eat(']');
  }
}

}  // namespace detail

// Decode `json` if it is a book_snapshot. Levels go to bids/asks (capacity
// `cap` each); f receives the scalars.
inline Status decode_book(std::string_view json, BookFields& f, arena::Level* bids,
                          arena::Level* asks, int cap) {
  HFT_PREFETCH_READ(json.data() + 64);
  HFT_PREFETCH_READ(json.data() + 128);
  detail::Parser in(json.data(), json.data() + json.size());
  enum : unsigned { kType = 1, kSymbol = 2, kBids = 4, kAsks = 8, kMid = 16, kMicro = 32, kObi = 64,
                    kSpread = 128, kRef = 256 };
  unsigned seen = 0;
  f = BookFields{};
  if (!in.eat('{')) return Status::kFallback;
  if (!in.peek('}')) {
    for (;;) {
      std::string_view key;
      if (!in.string(key) || !in.eat(':')) return Status::kFallback;
      unsigned bit = 0;
      double* num = nullptr;
      switch (key.size()) {  // dispatch on length first, then compare
        case 3: if (key == "obi") { bit = kObi; num = &f.obi; } break;
        case 4: if (key == "type") bit = kType;
                else if (key == "bids") bit = kBids;
                else if (key == "asks") bit = kAsks;
                break;
        case 6: if (key == "symbol") bit = kSymbol;
                else if (key == "spread") { bit = kSpread; num = &f.spread; }
                break;
        case 9: if (key == "mid_price") { bit = kMid; num = &f.mid; }
                else if (key == "ref_price") { bit = kRef; num = &f.ref; }
                break;
        case 10: if (key == "microprice") { bit = kMicro; num = &f.microprice; } break;
        default: break;
      }
      if (bit & seen) return Status::kFallback;  // duplicate key
      seen |= bit;
      bool ok = true;
      if (num) {
        ok = in.number(*num);
      } else if (bit == kType) {
        std::string_view type;
        if (!in.string(type)) return Status::kFallback;
        if (type != "book_snapshot") return Status::kNotBook;
      } else if (bit == kSymbol) {
        ok = in.string(f.symbol) && !f.symbol.empty() && f.symbol.size() <= 128;
      } else if (bit == kBids) {
        ok = detail::levels(in, bids, cap, f.bid_count);
      } else if (bit == kAsks) {
        ok = detail::levels(in, asks, cap, f.ask_count);
      } else {
        ok = in.skip_value();
      }
      if (!ok) return Status::kFallback;
      if (in.eat(',')) continue;
      if (in.eat('}')) break;
      return Status::kFallback;
    }
  } else {
    in.eat('}');
  }
  if (!in.at_end()) return Status::kFallback;
  const unsigned required = kType | kSymbol | kBids | kAsks | kMid;
  if ((seen & required) != required) return Status::kFallback;

  // Same derivations as FastCodec::decode.
  int bid_q = 0, ask_q = 0;
  for (int i = 0; i < f.bid_count; ++i)
    if (bids[i].price > f.best_bid) {
      f.best_bid = bids[i].price;
      bid_q = bids[i].quantity;
    }
  for (int i = 0; i < f.ask_count; ++i)
    if (f.best_ask == 0 || asks[i].price < f.best_ask) {
      f.best_ask = asks[i].price;
      ask_q = asks[i].quantity;
    }
  if ((!(seen & kMicro) || !(seen & kObi)) && bid_q > 0 && ask_q > 0) {
    const double total = bid_q + ask_q;
    if (!(seen & kMicro)) f.microprice = (f.best_bid * ask_q + f.best_ask * bid_q) / total;
    if (!(seen & kObi)) f.obi = (bid_q - ask_q) / total;
  }
  return Status::kOk;
}

}  // namespace fastjson
