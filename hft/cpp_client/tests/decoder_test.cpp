// decoder_test.cpp — the Phase 5 fast decoder against the nlohmann SAX decoder.
//
// Contract: fastjson::decode_book() returns kOk with exactly FastCodec's
// result, kNotBook only when FastCodec also says "not a book", or kFallback.
// Checked on: hand-written edge cases, 20,000 random venue-style frames (key
// order, whitespace, number formats, depth all varied), and 20,000 random
// byte-level mutations of them. Also reports how often the fast path applies.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "book_decoder.hpp"
#include "fast_codec.hpp"

namespace {

struct Counts {
  long ok = 0, not_book = 0, fallback = 0;
};

bool same_double(double a, double b) { return a == b || (std::isnan(a) && std::isnan(b)); }

// Run both decoders on `json` and check the contract. cap = 256 (BookView).
void check(const std::string& json, Counts& c) {
  arena::BookView sax;
  arena::FastCodec codec;
  const bool sax_ok = codec.decode(json, sax);

  static arena::Level bids[arena::kMaxDepth], asks[arena::kMaxDepth];
  fastjson::BookFields f;
  const auto st = fastjson::decode_book(json, f, bids, asks, arena::kMaxDepth);
  if (st == fastjson::Status::kFallback) {
    ++c.fallback;
    return;
  }
  if (st == fastjson::Status::kNotBook) {
    ++c.not_book;
    if (sax_ok) {
      std::printf("MISMATCH (fast says not a book):\n%s\n", json.c_str());
      std::abort();
    }
    return;
  }
  ++c.ok;
  bool same = sax_ok && f.symbol == sax.symbol && f.bid_count == sax.bid_count &&
              f.ask_count == sax.ask_count && same_double(f.mid, sax.mid) &&
              same_double(f.spread, sax.spread) && same_double(f.ref, sax.ref) &&
              same_double(f.microprice, sax.microprice) && same_double(f.obi, sax.obi) &&
              same_double(f.best_bid, sax.best_bid) && same_double(f.best_ask, sax.best_ask);
  for (int i = 0; same && i < f.bid_count; ++i)
    same = bids[i].price == sax.bids[i].price && bids[i].quantity == sax.bids[i].quantity;
  for (int i = 0; same && i < f.ask_count; ++i)
    same = asks[i].price == sax.asks[i].price && asks[i].quantity == sax.asks[i].quantity;
  if (!same) {
    std::printf("MISMATCH (fast kOk differs from SAX, sax_ok=%d):\n%s\n", sax_ok, json.c_str());
    std::abort();
  }
}

std::string num(std::mt19937& rng, double v) {
  char b[64];
  switch (rng() % 6) {
    case 0: std::snprintf(b, sizeof b, "%.2f", v); break;
    case 1: std::snprintf(b, sizeof b, "%.17g", v); break;
    case 2: std::snprintf(b, sizeof b, "%g", v); break;
    case 3: std::snprintf(b, sizeof b, "%.3e", v); break;  // exponent -> strtod path
    case 4: std::snprintf(b, sizeof b, "%.10f", v); break;
    default: std::snprintf(b, sizeof b, "%.4f", v); break;
  }
  return b;
}

std::string random_frame(std::mt19937& rng) {
  const char* ws[] = {"", " ", "  ", "\n", " \t"};
  auto w = [&] { return std::string(ws[rng() % 5]); };
  const int depth_b = static_cast<int>(rng() % 12), depth_a = static_cast<int>(rng() % 12);
  const int base = 5000 + static_cast<int>(rng() % 20000);
  auto side = [&](int n, int sign) {
    std::string s = "[" + w();
    for (int i = 0; i < n; ++i) {
      if (i) s += "," + w();
      const double px = (base + sign * (1 + i)) / 100.0;
      const int qty = 1 + static_cast<int>(rng() % 500);
      s += "[" + w() + num(rng, px) + "," + w() + (rng() % 7 ? std::to_string(qty) : std::to_string(qty) + ".0") + "]";
    }
    return s + w() + "]";
  };
  std::vector<std::string> fields = {
      "\"type\":" + w() + "\"book_snapshot\"",
      "\"symbol\":" + w() + "\"SYM" + std::to_string(rng() % 50) + "\"",
      "\"bids\":" + w() + side(depth_b, -1),
      "\"asks\":" + w() + side(depth_a, +1),
      "\"mid_price\":" + w() + num(rng, base / 100.0),
  };
  if (rng() % 3) fields.push_back("\"spread\":" + w() + num(rng, 0.02));
  if (rng() % 3) fields.push_back("\"microprice\":" + w() + num(rng, base / 100.0 + 0.003));
  if (rng() % 3) fields.push_back("\"obi\":" + w() + num(rng, (static_cast<int>(rng() % 200) - 100) / 100.0));
  if (rng() % 2) fields.push_back("\"ref_price\":" + w() + num(rng, base / 100.0));
  if (rng() % 2) fields.push_back("\"asset_type\":" + w() + "\"equity\"");
  if (rng() % 4 == 0) fields.push_back("\"meta\":" + w() + "{\"a\":[1,2,{\"b\":\"x]}\"}],\"c\":null}");
  if (rng() % 4 == 0) fields.push_back("\"note\":" + w() + "\"esc \\\" quote\"");
  std::shuffle(fields.begin(), fields.end(), rng);
  std::string s = "{" + w();
  for (std::size_t i = 0; i < fields.size(); ++i) s += (i ? "," + w() : "") + fields[i];
  return s + w() + "}";
}

void edge_cases(Counts& c) {
  const char* cases[] = {
      R"({"type":"book_snapshot","symbol":"A","mid_price":1,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":100.01,"bids":[[100,10]],"asks":[[100.02,30]]})",
      R"({"symbol":"A","mid_price":1,"bids":[],"asks":[],"type":"book_snapshot"})",
      R"({"type":"order_ack","order_id":"x","queue_ahead":3})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":1,"bids":[[100]],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":1,"bids":[[100,1.5]],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":1,"bids":[[-1,1]],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"","mid_price":1,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":null,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"AB","mid_price":1,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":1,"mid_price":2,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":1e2,"bids":[[1.0e2,5]],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":12345678901234567890,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":0.1000000000000000055511151231257827,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":1,"bids":[],"asks":[]} trailing)",
      R"({"type":"book_snapshot","symbol":"A","mid_price":1,"bids":[[1,2147483648]],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","note":"\uD800","mid_price":1,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","note":"bad \q","mid_price":1,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","mid_price":07,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","x":2"y","mid_price":1,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A","x":{"nested":true},"mid_price":1,"bids":[],"asks":[]})",
      R"({"type":"book_snapshot","symbol":"A\tB","mid_price":1,"bids":[],"asks":[]})",
      R"({})",
      R"()",
      R"([1,2])",
  };
  for (const char* s : cases) check(s, c);
}

}  // namespace

int main() {
  Counts c;
  edge_cases(c);
  std::mt19937 rng(2026);
  std::vector<std::string> frames;
  for (int i = 0; i < 20000; ++i) {
    frames.push_back(random_frame(rng));
    check(frames.back(), c);
  }
  const Counts clean = c;
  // Byte-level mutations: flip, delete or insert a character.
  const char alphabet[] = "{}[]\",:.-e0123456789 abcxyz\\";
  for (int i = 0; i < 20000; ++i) {
    std::string s = frames[rng() % frames.size()];
    const std::size_t at = rng() % s.size();
    switch (rng() % 3) {
      case 0: s[at] = alphabet[rng() % (sizeof(alphabet) - 1)]; break;
      case 1: s.erase(at, 1); break;
      default: s.insert(at, 1, alphabet[rng() % (sizeof(alphabet) - 1)]); break;
    }
    check(s, c);
  }
  std::printf("decoder_test: %ld frames, fast path kOk=%ld notBook=%ld fallback=%ld; "
              "random venue-style frames: %ld of %d on the fast path; no mismatches.\n",
              c.ok + c.not_book + c.fallback, c.ok, c.not_book, c.fallback, clean.ok, 20000);
}
