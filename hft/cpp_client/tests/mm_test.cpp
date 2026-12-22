// mm_test.cpp — Phase 7 strategy logic, no venue needed.
//
// Checks: Phase 6 mode is untouched by the new parameters; MM mode quotes both
// sides; inventory skew pulls the bid and keeps the offer when long; the
// short-locate cap stops selling; a run of bad markouts makes a symbol toxic;
// the cross-venue cache blocks a passive bid that the other venue's offer
// already crosses and takes the stale quote when the cross beats both fees.
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

#include "queue_strategy.hpp"

namespace {

struct Sent {
  bool cancel;
  bool buy;
  int qty;
  double price;
};

struct Sink : arena::OrderSink {
  std::vector<Sent> sent;
  void place_limit(std::string_view, bool buy, int q, double px) override { sent.push_back({false, buy, q, px}); }
  void cancel(std::string_view, std::string_view) override { sent.push_back({true, false, 0, 0}); }
  bool quota_allows(bool) override { return true; }
  void request_stop() override {}
  int places(bool buy) const {
    int n = 0;
    for (auto& s : sent) n += !s.cancel && s.buy == buy;
    return n;
  }
};

int failures = 0;
void check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  failures += !ok;
}

// A balanced 1-tick book at bid/ask (obi 0, microprice = mid: signal 0).
struct Book {
  arena::Level bids[1], asks[1];
  arena::BookRef ref(const char* sym, double bid, double ask, double obi = 0) {
    bids[0] = {bid, 100};
    asks[0] = {ask, 100};
    const double mid = 0.5 * (bid + ask);
    return {sym, bids, 1, asks, 1, mid, ask - bid, mid + obi * 0.5 * (ask - bid), obi};
  }
};

}  // namespace

int main() {
  Book bk;
  {  // Phase 6 mode: a neutral book posts nothing (needs |signal| > 0.15)
    Sink s;
    auto q_p = std::make_unique<arena::QueueStrategy>(0.01, s);
    auto& q = *q_p;
    q.on_book(bk.ref("A", 10.00, 10.01), true);
    check(s.sent.empty(), "signal mode: neutral book -> no orders (Phase 6 behaviour)");
  }
  arena::MmParams mm;
  mm.mm = true;
  mm.position_limit = 10;
  mm.short_limit = 10;
  {  // MM mode: both sides on a neutral book
    Sink s;
    auto q_p = std::make_unique<arena::QueueStrategy>(0.01, s, arena::PolicyParams{}, mm);
    auto& q = *q_p;
    q.on_book(bk.ref("A", 10.00, 10.01), true);
    check(s.places(true) == 1 && s.places(false) == 1, "mm mode: neutral book -> bid and offer");
  }
  {  // long inventory: skew removes the bid, keeps the offer
    Sink s;
    auto q_p = std::make_unique<arena::QueueStrategy>(0.01, s, arena::PolicyParams{}, mm);
    auto& q = *q_p;
    q.set_position("A", 8);
    q.on_book(bk.ref("A", 10.00, 10.01), true);
    check(s.places(true) == 0 && s.places(false) == 1, "mm mode: long 8/10 -> offer only (inventory skew)");
  }
  {  // short-locate cap
    arena::MmParams m2 = mm;
    m2.short_limit = 2;
    Sink s;
    auto q_p = std::make_unique<arena::QueueStrategy>(0.01, s, arena::PolicyParams{}, m2);
    auto& q = *q_p;
    q.set_position("A", -2);
    q.on_book(bk.ref("A", 10.00, 10.01), true);
    check(s.places(false) == 0, "mm mode: short at the locate cap -> no offer");
  }
  {  // toxic: three fills marked out badly -> stricter floor -> no quotes on a neutral book
    arena::MmParams m2 = mm;
    m2.markout_books = 1;
    m2.skew = 0;
    Sink s;
    auto q_p = std::make_unique<arena::QueueStrategy>(0.01, s, arena::PolicyParams{}, m2);
    auto& q = *q_p;
    double px = 10.00;
    for (int i = 0; i < 3; ++i) {
      q.on_book(bk.ref("A", px, px + 0.01), true);           // quotes go out
      q.on_order_ack("id" + std::to_string(i), "A", "buy", 50, 100);
      q.on_fill("buy", "A", 1, px);                           // bought at px ...
      px -= 0.03;                                             // ... then the price drops 3 ticks
      q.on_book(bk.ref("A", px, px + 0.01), true);           // markout due: -2.5 ticks
      q.set_position("A", 0);
    }
    s.sent.clear();
    q.on_book(bk.ref("A", px, px + 0.01), true);
    check(s.places(true) == 0 && s.places(false) == 0, "mm mode: negative markouts -> toxic -> stop quoting");
  }
  {  // cross-venue: two strategies, one shared cache
    const std::string name = "/hft16_mmtest_" + std::to_string(::getpid());
    xvenue::Cache c0, c1;
    check(c0.open(name.c_str(), 0) && c1.open(name.c_str(), 1), "xvenue: shared cache maps for both venues");
    Sink s0, s1;
    auto v0_p = std::make_unique<arena::QueueStrategy>(0.01, s0, arena::PolicyParams{}, mm, &c0);
    auto v1_p = std::make_unique<arena::QueueStrategy>(0.01, s1, arena::PolicyParams{}, mm, &c1);
    auto& v0 = *v0_p;
    auto& v1 = *v1_p;
    v0.set_clock(1000);
    v1.set_clock(1000);
    v1.on_book(bk.ref("A", 9.97, 9.98), true);  // venue 1 is stale and low
    v0.on_book(bk.ref("A", 10.00, 10.01), true);  // venue 0: bid 10.00 > venue 1 ask 9.98 by 2c > 2 x 0.6c fees
    check(s0.places(false) == 1 && s0.places(true) == 0 && !s0.sent.empty() && s0.sent[0].price == 10.00,
          "xvenue: crossed by more than both fees -> venue 0 sells at its bid (pickoff leg)");
    s1.sent.clear();
    v1.on_book(bk.ref("A", 9.97, 9.98), true);  // venue 1 sees venue 0's bid above its ask
    check(s1.places(true) == 1 && s1.sent[0].price == 9.98, "xvenue: venue 1 lifts its stale ask (other leg)");
    // NBBO guard: other venue's offer at our bid, cross too small to pay fees
    Sink s2, s3;
    xvenue::Cache c2, c3;
    const std::string n2 = name + "b";
    c2.open(n2.c_str(), 0);
    c3.open(n2.c_str(), 1);
    auto w0_p = std::make_unique<arena::QueueStrategy>(0.01, s2, arena::PolicyParams{}, mm, &c2);
    auto w1_p = std::make_unique<arena::QueueStrategy>(0.01, s3, arena::PolicyParams{}, mm, &c3);
    auto& w0 = *w0_p;
    auto& w1 = *w1_p;
    w0.set_clock(1);
    w1.set_clock(1);
    w1.on_book(bk.ref("A", 9.99, 10.00), true);
    s2.sent.clear();
    w0.on_book(bk.ref("A", 10.00, 10.01), true);  // other venue offers 10.00 = our bid: locked
    check(s2.places(true) == 0 && s2.places(false) == 1, "xvenue: locked NBBO -> no passive bid (would be picked off)");
    ::shm_unlink(name.c_str());
    ::shm_unlink(n2.c_str());
  }
  std::printf(failures ? "mm_test: %d FAILED\n" : "mm_test: all passed\n", failures);
  return failures ? 1 : 0;
}
