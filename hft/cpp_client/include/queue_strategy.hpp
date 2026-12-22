// queue_strategy.hpp — Team 16 strategy: local book + queue-aware quoting
// under an order_quota (the Phase 2/3 logic, independent of transport).
//
// Per symbol: a flat LocalBook rebuilt from each snapshot, an EWMA signal, and
// at most one order per side (size 1). Each order walks a small state machine:
//
//   Idle --signal past entry--> PendingNew --order_ack--> Resting
//   Resting --resting_decision() says cancel--> PendingCancel --grace--> Idle
//   any state --fill--> Idle
//
// The protocol has no cancel confirmation, so PendingCancel returns to Idle
// after kCancelGrace snapshots without a fill. PendingNew without an ack for
// kAckTimeout snapshots is treated as rejected.
//
// Orders leave through an OrderSink, so the same class runs inside the
// strategy process (sink = shared-memory ring to the gateway) or in tests.
//
// Phase 7 (tournament) adds, all behind MmParams (STRATEGY_MODE=signal and the
// defaults below reproduce the Phase 2-6 strategy exactly):
//  * two-sided market making: each side quotes while its edge is above a
//    floor, instead of only one side on a strong signal;
//  * inventory skew: both sides' edges lean against the position, so a long
//    book bids less and offers more;
//  * markout tracking: every fill is marked against the mid MARKOUT_BOOKS
//    snapshots later; a symbol whose EWMA markout turns negative is "toxic"
//    and only quoted on a strong edge until it recovers;
//  * position limit and short-locate cap as parameters (finale: 1200 / 600);
//  * cross-venue (xvenue.hpp): with two venues, never post a passive quote
//    the other venue already trades through, and take a stale quote when the
//    two books cross by more than both fees.
#pragma once
#include <array>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>

#include "local_book.hpp"
#include "quote_policy.hpp"
#include "xvenue.hpp"

namespace arena {

class OrderSink {
 public:
  virtual ~OrderSink() = default;
  virtual void place_limit(std::string_view symbol, bool buy, int quantity, double price) = 0;
  virtual void cancel(std::string_view order_id, std::string_view symbol) = 0;
  virtual bool quota_allows(bool cancel) = 0;
  virtual void request_stop() = 0;
};

// A book update, wherever it came from.
struct BookRef {
  std::string_view symbol;
  const Level* bids;
  int bid_count;
  const Level* asks;
  int ask_count;
  double mid, spread, microprice, obi;
};

// Phase 7 parameters. Defaults = Phase 6 behaviour; strategy.cpp reads the env.
struct MmParams {
  bool mm = false;             // STRATEGY_MODE=mm: two-sided quoting
  int position_limit = 5;      // POSITION_LIMIT: |position| per symbol, long side
  int short_limit = 5;         // min(POSITION_LIMIT, SHORT_LOCATE_CAP): short side
  int quote_size = 1;          // QUOTE_SIZE
  double floor = -0.10;        // MM_FLOOR: a side is quoted while its edge > floor
  double skew = 1.00;          // INV_SKEW: edge shift at a full position (chosen on a tuning tape)
  int markout_books = 0;       // MARKOUT_BOOKS: horizon (snapshots of the symbol); 0 = off
  double toxic_ticks = 0.3;    // TOXIC_TICKS: EWMA markout below -this => toxic
  double toxic_extra = 0.35;   // TOXIC_EXTRA: added to the floor while toxic
  double fee = 0.006;          // FEE_PER_SIDE ($/share) for the cross-venue test
  double arb_margin = 0.0;     // ARB_MARGIN ($/share) required beyond both fees
  long long xvenue_max_age_ns = 500'000'000;  // XVENUE_MAX_AGE_MS: older touch ignored
  double improve_edge = -1;    // PRICE_IMPROVE_EDGE: with a spread of >= 2 ticks and an edge above
                               // this, post one tick inside the spread (front of a new level); <0 off
};

class QueueStrategy {
 public:
  static constexpr int kAckTimeout = 5;    // snapshots of that symbol
  static constexpr int kCancelGrace = 2;   // snapshots of that symbol
  static constexpr int kMaxErrors = 100;   // stop after this many non-fatal venue errors
  static constexpr std::size_t kMaxId = 128;
  static constexpr std::size_t kMaxSymbols = 64;
  static constexpr long long kRejectSamples = 3;

  QueueStrategy(double tick, OrderSink& sink, PolicyParams params = {}, MmParams mm = {},
                xvenue::Cache* xv = nullptr)
      : params_(params), mm_(mm), xv_(xv && xv->ok() ? xv : nullptr), tick_(tick), sink_(sink) {
    if (!std::isfinite(tick_) || tick_ <= 0) throw std::runtime_error("invalid TICK_SIZE");
    for (auto& name : symbols_) name.reserve(kMaxId);
    for (auto& s : states_) {
      s.book = LocalBook(tick_);
      s.buy.id.reserve(kMaxId);
      s.sell.id.reserve(kMaxId);
    }
  }

  void set_clock(long long now_ns) { now_ns_ = now_ns; }  // venue time of the current message

  // ── hot path ─────────────────────────────────────────────────────────────
  void on_book(const BookRef& b, bool session_open) {
    ++book_stats_.snapshots;
    State* s = state(b.symbol);
    if (!s) {
      ++book_stats_.no_slot;
      return;
    }
    s->valid = s->book.update(b.bids, b.bid_count, b.asks, b.ask_count);
    if (!s->valid) {
      count_reject(s->book, b);
      return;
    }
    if (const int c = s->book.last_clipped()) {
      ++book_stats_.clipped_snapshots;
      book_stats_.clipped_levels += c;
    }
    check_against_venue(s->book, b);
    ++s->books;
    if (s->book.has_bid() && s->book.has_ask()) settle_markouts(*s, 0.5 * (s->book.bid() + s->book.ask()));
    xvenue::Touch other;
    const bool have_other = xv_ && cross_venue(*s, b, other);
    if (!session_open || !s->book.has_bid() || !s->book.has_ask()) return;
    s->signal.update(b.microprice, b.mid, s->book.ask() - s->book.bid(), b.obi);
    const double value = s->signal.value;
    if (!mm_.mm) {  // Phase 2-6: one side on a strong signal
      step(*s, s->buy, true, value, 0.0, params_.entry, true, b.symbol);
      step(*s, s->sell, false, -value, 0.0, params_.entry, true, b.symbol);
      return;
    }
    // Phase 7: both sides, leaning against inventory, stricter while toxic.
    const double inv = s->position >= 0 ? static_cast<double>(s->position) / mm_.position_limit
                                        : static_cast<double>(s->position) / mm_.short_limit;
    const double floor = mm_.floor + (s->toxic ? mm_.toxic_extra : 0.0);
    bool post_buy = true, post_sell = true;
    age_arb(*s, b.symbol);
    if (have_other) {
      if (take_stale(*s, b, other)) return;  // spent this snapshot's messages on the pickoff
      // NBBO guard: a passive bid at or above the other venue's offer is stale on arrival.
      post_buy = !(other.ask > 0 && other.ask <= s->book.bid() + 0.5 * tick_);
      post_sell = !(other.bid > 0 && other.bid >= s->book.ask() - 0.5 * tick_);
      if (!post_buy) ++mm_stats_.nbbo_blocked;
      if (!post_sell) ++mm_stats_.nbbo_blocked;
    }
    step(*s, s->buy, true, value - mm_.skew * inv, floor, 0.0, post_buy, b.symbol);
    step(*s, s->sell, false, -value + mm_.skew * inv, floor, 0.0, post_sell, b.symbol);
  }

  // ── order lifecycle ───────────────────────────────────────────────────────
  void on_order_ack(std::string_view id, std::string_view symbol, std::string_view side,
                    int ahead, int level_qty) {
    State* s = state(symbol);
    Order* o = s ? side_order(*s, side) : nullptr;
    if (s && s->arb.status == Status::kPendingNew && (side == "buy") == s->arb_buy) o = &s->arb;
    if (!o || o->status != Status::kPendingNew || id.empty() || id.size() > kMaxId) return;
    o->id.assign(id.data(), id.size());
    o->queue.update(ahead, level_qty);
    o->status = Status::kResting;
    o->age = 0;
  }

  void on_queue_update(std::string_view id, std::string_view symbol, std::string_view side,
                       int ahead, int level_qty) {
    State* s = state(symbol);
    Order* o = s ? side_order(*s, side) : nullptr;
    if (o && !o->id.empty() && o->id == id) o->queue.update(ahead, level_qty);
  }

  void on_fill(std::string_view side, std::string_view symbol, int quantity, double price = 0) {
    State* s = state(symbol);
    Order* o = s ? side_order(*s, side) : nullptr;
    if (!o || quantity <= 0) return;  // not our trade
    const bool buy = side == "buy";
    if (s->arb.status != Status::kIdle && s->arb_buy == buy) o = &s->arb;  // marketable: fills first
    s->position += buy ? quantity : -quantity;
    ++queue_stats_.fills;
    if (mm_.markout_books > 0) {
      const double px = price > 0 ? price : s->book.tick_to_price(o->price_tick);
      if (s->pending_n < static_cast<int>(s->pending.size()))
        s->pending[s->pending_n++] = {s->books + mm_.markout_books, px, buy ? 1 : -1, quantity};
    }
    o->reset();
  }

  // Order rejects and cancels of filled orders are recoverable (the pending
  // timeouts return the side to Idle); a flood of errors is not.
  void on_error(std::string_view code, std::string_view message) {
    if (++errors_ > kMaxErrors) {
      std::fprintf(stderr, "[strategy] stopping after %d errors (last %.*s: %.*s)\n", errors_,
                   static_cast<int>(code.size()), code.data(), static_cast<int>(message.size()),
                   message.data());
      sink_.request_stop();
    }
  }

  // After a restart: adopt the gateway's position (its open orders were cancelled).
  void set_position(std::string_view symbol, int position) {
    if (State* s = state(symbol)) s->position = position;
  }
  int position(std::string_view symbol) {
    State* s = state(symbol);
    return s ? s->position : 0;
  }

  void print_stats() const {
    const BookStats& b = book_stats_;
    const QueueStats& q = queue_stats_;
    std::fprintf(stderr,
                 "[book] snapshots=%lld rejected=%lld checked=%lld mid_mismatch=%lld "
                 "spread_mismatch=%lld\n",
                 b.snapshots, b.rejected, b.checked, b.mid_mismatch, b.spread_mismatch);
    std::fprintf(stderr, "[book] unchecked: one_sided=%lld no_mid=%lld no_slot=%lld\n",
                 b.one_sided, b.no_mid, b.no_slot);
    std::fprintf(stderr, "[book] clipped_snapshots=%lld clipped_levels=%lld\n",
                 b.clipped_snapshots, b.clipped_levels);
    std::fprintf(stderr, "[book] rejected by reason:");
    for (int i = 1; i < LocalBook::kRejectKinds; ++i)
      std::fprintf(stderr, " %s=%lld", LocalBook::reject_name(static_cast<LocalBook::Reject>(i)),
                   b.by_reason[i]);
    std::fprintf(stderr, "\n");
    std::fprintf(stderr,
                 "[queue] aware=%d orders=%lld fills=%lld held_near_front=%lld "
                 "cancel_behind_touch=%lld cancel_strong_adverse=%lld "
                 "cancel_adverse_far_back=%lld ack_timeouts=%lld errors=%d\n",
                 params_.queue_aware ? 1 : 0, q.orders, q.fills, q.held_near_front,
                 q.behind_touch, q.strong_adverse, q.adverse_far_back, q.ack_timeouts, errors_);
    const MmStats& m = mm_stats_;
    std::fprintf(stderr,
                 "[mm] mode=%s position_limit=%d short_limit=%d size=%d floor=%.2f skew=%.2f "
                 "improve_edge=%.2f markouts=%lld avg_markout_ticks=%.3f toxic_on=%lld xvenue=%d "
                 "nbbo_blocked=%lld arb_orders=%lld\n",
                 mm_.mm ? "mm" : "signal", mm_.position_limit, mm_.short_limit, mm_.quote_size, mm_.floor,
                 mm_.skew, mm_.improve_edge, m.markouts, m.markouts ? m.markout_ticks / m.markouts : 0.0, m.toxic_on,
                 xv_ ? 1 : 0, m.nbbo_blocked, m.arb_orders);
  }

 private:
  enum class Status { kIdle, kPendingNew, kResting, kPendingCancel };

  struct Order {
    Status status = Status::kIdle;
    std::string id;
    long long price_tick = 0;
    int age = 0;  // snapshots in the current status
    bool held_near_front = false;
    QueueState queue;
    void reset() {
      status = Status::kIdle;
      id.clear();
      age = 0;
      held_near_front = false;
      queue = {};
    }
  };

  struct PendingMarkout {
    long long due = 0;  // s.books value at which to mark
    double price = 0;
    int dir = 0;        // +1 bought, -1 sold
    int qty = 0;
  };

  struct alignas(64) State {  // one symbol's hot data starts on its own cache line
    LocalBook book;
    Signal signal;
    Order buy, sell;
    int position = 0;
    bool valid = false;
    // Phase 7
    long long books = 0;  // snapshots of this symbol seen
    std::array<PendingMarkout, 32> pending{};
    int pending_n = 0;
    double markout_ewma = 0;
    int markout_n = 0;
    bool toxic = false;
    xvenue::Slot* xslot = nullptr;
    Order arb;            // the pickoff order, separate from the two quotes
    bool arb_buy = false;
  };
  struct MmStats {
    long long markouts = 0, toxic_on = 0, nbbo_blocked = 0, arb_orders = 0;
    double markout_ticks = 0;
  };

  struct BookStats {
    long long snapshots = 0, rejected = 0, checked = 0, mid_mismatch = 0, spread_mismatch = 0;
    long long no_slot = 0, one_sided = 0, no_mid = 0;
    long long clipped_snapshots = 0, clipped_levels = 0;
    std::array<long long, LocalBook::kRejectKinds> by_reason{};
  };
  struct QueueStats {
    long long orders = 0, fills = 0, ack_timeouts = 0;
    long long behind_touch = 0, strong_adverse = 0, adverse_far_back = 0, held_near_front = 0;
  };

  // Linear over <= 64 names, last hit checked first. Names are reserved, so
  // registering a symbol never allocates.
  State* state(std::string_view symbol) {
    if (last_ < count_ && symbols_[last_] == symbol) return &states_[last_];
    for (int i = 0; i < count_; ++i)
      if (symbols_[i] == symbol) return &states_[last_ = i];
    if (count_ == static_cast<int>(states_.size()) || symbol.empty() || symbol.size() > kMaxId)
      return nullptr;
    symbols_[count_].assign(symbol.data(), symbol.size());
    last_ = count_;
    return &states_[count_++];
  }

  static Order* side_order(State& s, std::string_view side) {
    if (side == "buy") return &s.buy;
    if (side == "sell") return &s.sell;
    return nullptr;
  }

  bool room(const State& s, bool buy) const {
    return buy ? s.position + mm_.quote_size <= mm_.position_limit
               : s.position - mm_.quote_size >= -mm_.short_limit;
  }

  // Advance one side's order by one snapshot. `edge` is the signal in this
  // side's favour; `base` is subtracted before the hold/cancel policy (0 in
  // Phase 6 mode, the quoting floor in MM mode), `entry` is the edge above
  // `base` needed to post. `may_post` = false blocks new orders only.
  void step(State& s, Order& o, bool buy, double edge, double base, double entry, bool may_post,
            std::string_view symbol) {
    const long long touch = buy ? s.book.bid_tick() : s.book.ask_tick();
    edge -= base;
    switch (o.status) {
      case Status::kIdle: {
        if (!may_post || edge <= entry || !room(s, buy)) return;
        if (!sink_.quota_allows(false)) return;  // budget spent: stay Idle, try next tick
        o.status = Status::kPendingNew;
        o.price_tick = touch;
        // Phase 7: a 2+ tick spread and a good edge: improve by one tick, first in the new level's queue.
        if (mm_.improve_edge >= 0 && edge > mm_.improve_edge && s.book.ask_tick() - s.book.bid_tick() >= 2)
          o.price_tick = buy ? touch + 1 : touch - 1;
        o.age = 0;
        ++queue_stats_.orders;
        sink_.place_limit(symbol, buy, mm_.quote_size, s.book.tick_to_price(o.price_tick));
        return;
      }
      case Status::kPendingNew:
        if (++o.age >= kAckTimeout) {
          ++queue_stats_.ack_timeouts;
          o.reset();
        }
        return;
      case Status::kResting: {
        const bool behind = buy ? touch > o.price_tick : touch < o.price_tick;
        const Decision d = resting_decision(behind, edge, o.queue, params_);
        if (d.action == Action::kHold) {
          if (d.reason == Reason::kHoldNearFront && !o.held_near_front) {
            o.held_near_front = true;
            ++queue_stats_.held_near_front;
          }
          return;
        }
        if (!sink_.quota_allows(true)) return;  // even the cancel reserve is spent
        count_cancel(d.reason);
        sink_.cancel(o.id, symbol);
        o.status = Status::kPendingCancel;
        o.age = 0;
        return;
      }
      case Status::kPendingCancel:
        if (++o.age >= kCancelGrace) o.reset();
        return;
    }
  }

  // Mark fills whose horizon has come against the current mid (in ticks).
  void settle_markouts(State& s, double mid) {
    int keep = 0;
    for (int i = 0; i < s.pending_n; ++i) {
      const PendingMarkout& p = s.pending[i];
      if (p.due > s.books) {
        s.pending[keep++] = p;
        continue;
      }
      const double mo = p.dir * (mid - p.price) / tick_;
      s.markout_ewma = s.markout_n == 0 ? mo : s.markout_ewma + 0.2 * (mo - s.markout_ewma);
      ++s.markout_n;
      ++mm_stats_.markouts;
      mm_stats_.markout_ticks += mo;
      const bool toxic = s.markout_n >= 3 && s.markout_ewma < -mm_.toxic_ticks;
      if (toxic && !s.toxic) ++mm_stats_.toxic_on;
      s.toxic = toxic;
    }
    s.pending_n = keep;
  }

  // Publish our touch, read the other venue's. False if it is unknown or old.
  bool cross_venue(State& s, const BookRef& b, xvenue::Touch& other) {
    if (!s.xslot && !(s.xslot = xv_->slot(b.symbol))) return false;
    xvenue::Touch mine;
    mine.bid = s.book.has_bid() ? s.book.bid() : 0;
    mine.ask = s.book.has_ask() ? s.book.ask() : 0;
    mine.bid_qty = b.bid_count ? b.bids[0].quantity : 0;
    mine.ask_qty = b.ask_count ? b.asks[0].quantity : 0;
    mine.stamp_ns = now_ns_;
    xv_->write(*s.xslot, mine);
    if (!xv_->read_other(*s.xslot, other)) return false;
    return now_ns_ - other.stamp_ns <= mm_.xvenue_max_age_ns;
  }

  // Crossed NBBO net of both fees: trade our side against our (fresh) book;
  // the other venue's process takes the mirror leg against its stale quote.
  bool take_stale(State& s, const BookRef& b, const xvenue::Touch& other) {
    const double need = 2 * mm_.fee + mm_.arb_margin;
    const bool buy_here = other.bid > 0 && s.book.has_ask() && other.bid - s.book.ask() > need;
    const bool sell_here = other.ask > 0 && s.book.has_bid() && s.book.bid() - other.ask > need;
    if (!buy_here && !sell_here) return false;
    Order& o = s.arb;
    if (o.status != Status::kIdle || !room(s, buy_here) || !sink_.quota_allows(false)) return false;
    s.arb_buy = buy_here;
    const long long px = buy_here ? s.book.ask_tick() : s.book.bid_tick();
    o.status = Status::kPendingNew;
    o.price_tick = px;
    o.age = 0;
    ++queue_stats_.orders;
    ++mm_stats_.arb_orders;
    sink_.place_limit(b.symbol, buy_here, mm_.quote_size, s.book.tick_to_price(px));
    return true;
  }

  // A pickoff that did not fill within two snapshots missed the window: pull it.
  void age_arb(State& s, std::string_view symbol) {
    Order& o = s.arb;
    if (o.status == Status::kIdle || ++o.age < 2) return;
    if (o.status == Status::kResting) {
      if (!sink_.quota_allows(true)) return;
      sink_.cancel(o.id, symbol);
    }
    o.reset();
  }

  void count_cancel(Reason r) {
    switch (r) {
      case Reason::kBehindTouch: ++queue_stats_.behind_touch; break;
      case Reason::kStrongAdverse: ++queue_stats_.strong_adverse; break;
      case Reason::kAdverseFarBack: ++queue_stats_.adverse_far_back; break;
      default: break;
    }
  }

  void count_reject(const LocalBook& book, const BookRef& b) {
    ++book_stats_.rejected;
    const auto why = book.last_reject();
    long long& n = book_stats_.by_reason[static_cast<int>(why)];
    if (++n <= kRejectSamples)
      std::fprintf(stderr, "[book-reject] %.*s reason=%s bad_price=%.10g span_ticks=%lld levels=%d/%d\n",
                   static_cast<int>(b.symbol.size()), b.symbol.data(), LocalBook::reject_name(why),
                   book.bad_price(), book.bad_span(), b.bid_count, b.ask_count);
  }

  // Compare the local touch with the venue's own mid_price / spread.
  void check_against_venue(const LocalBook& book, const BookRef& b) {
    if (!book.has_bid() || !book.has_ask()) {
      ++book_stats_.one_sided;
      return;
    }
    if (!(b.mid > 0)) {
      ++book_stats_.no_mid;
      return;
    }
    ++book_stats_.checked;
    const double tol = 0.25 * tick_;
    const bool mid_bad = std::abs(0.5 * (book.bid() + book.ask()) - b.mid) > tol;
    const bool spread_bad = b.spread > 0 && std::abs(book.ask() - book.bid() - b.spread) > tol;
    book_stats_.mid_mismatch += mid_bad;
    book_stats_.spread_mismatch += spread_bad;
  }

  PolicyParams params_;
  MmParams mm_;
  xvenue::Cache* xv_;
  MmStats mm_stats_;
  long long now_ns_ = 0;
  double tick_;
  OrderSink& sink_;
  std::array<std::string, kMaxSymbols> symbols_;
  std::array<State, kMaxSymbols> states_;
  int count_ = 0, last_ = 0, errors_ = 0;
  BookStats book_stats_;
  QueueStats queue_stats_;
};

}  // namespace arena
