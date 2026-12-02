// Tests for the L2 queue-position estimators. No framework; exit code != 0 on failure.
#include <cstdint>
#include <cstdio>
#include <random>

#include "itch/l2_est.hpp"
#include "itch/queue_book.hpp"
#include "itch/queue_sim.hpp"

using namespace itch;

static int g_fail = 0;
#define CHECK(c)                                                                \
  do {                                                                          \
    if (!(c)) {                                                                 \
      std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #c); \
      ++g_fail;                                                                 \
    }                                                                           \
  } while (0)

static const uint32_t P = 1000000;

struct World {
  QueueBook book;
  ShadowTracker tracker;
  L2Estimators est;
  uint64_t ts = 0;

  void add(uint64_t ref, uint32_t sh) {
    ++ts;
    book.add(ref, Side::Bid, sh, P);
    est.process_level(tracker, book, Side::Bid, P, ts);
  }
  void cancel(uint64_t ref, uint32_t sh) {
    ++ts;
    QueueBook::OrderInfo b;
    book.reduce(ref, sh, &b);
    tracker.on_reduce(b, sh);
    est.process_level(tracker, book, Side::Bid, P, ts);
  }
  void trade(uint64_t ref, uint32_t sh) {
    ++ts;
    QueueBook::OrderInfo b;
    book.reduce(ref, sh, &b);
    tracker.on_execute(b, sh, ts);
    est.on_trade(tracker, b.side, b.price, sh, ts);
    est.process_level(tracker, book, Side::Bid, P, ts);
  }
  size_t join(uint32_t size) {
    const uint64_t tot = book.level_qty(Side::Bid, P);
    const size_t id = tracker.join(Side::Bid, P, size, book.next_seq(), tot, ts);
    est.join(id, tot, tot);
    return id;
  }
};

// Trades and new orders alone are fully visible in L2: all estimators must equal the exact position.
static void test_trades_and_adds_are_exact() {
  World w;
  w.add(1, 100);
  w.add(2, 200);
  const size_t id = w.join(100);
  w.add(3, 80);                      // behind us
  w.trade(1, 60);
  const Shadow& s = w.tracker.all()[id];
  CHECK(s.ahead == 240);
  for (int m = 0; m < kNumEst; ++m) CHECK(w.est.state(id).ahead[m] == 240);
}

// Cancels are the ambiguity: where in the queue were they?
static void test_cancel_ambiguity() {
  World w;
  w.add(1, 100);
  w.add(2, 200);
  const size_t id = w.join(100);     // 300 ahead
  w.add(3, 100);                     // behind us: level is now 400
  w.cancel(2, 100);                  // a cancel AHEAD of us: truth = 200
  CHECK(w.tracker.all()[id].ahead == 200);
  CHECK(w.est.state(id).ahead[kBehind] == 300);   // thinks it was behind us
  CHECK(w.est.state(id).ahead[kAhead] == 200);    // correct here
  // proportional: level before the cancel was 400, we had 300 ahead -> 75% of 100 = 75 ahead
  CHECK(w.est.state(id).ahead[kProp] == 225);

  w.cancel(3, 50);                   // a cancel BEHIND us: truth stays 200
  CHECK(w.tracker.all()[id].ahead == 200);
  CHECK(w.est.state(id).ahead[kBehind] == 300);   // still 300, unaffected
  CHECK(w.est.state(id).ahead[kAhead] == 150);    // wrongly moved up
}

// Volume-based fill: after the estimated queue is gone, `size` more shares must trade.
static void test_volume_fill() {
  World w;
  w.add(1, 100);
  const size_t id = w.join(100);
  w.add(2, 300);                     // behind us
  w.trade(1, 100);                   // front empties
  CHECK(w.est.state(id).fill_ts[kBehind] == 0);
  w.trade(2, 99);
  CHECK(w.est.state(id).fill_ts[kBehind] == 0);
  w.trade(2, 1);
  CHECK(w.est.state(id).fill_ts[kBehind] != 0);
}

// Random adds and trades only (no cancels): estimates must track the exact queue position.
static void test_random_no_cancels() {
  std::mt19937_64 rng(7);
  World w;
  uint64_t ref = 1;
  std::vector<uint64_t> live;
  for (int i = 0; i < 20; ++i) { w.add(ref, 50 + rng() % 200); live.push_back(ref++); }
  const size_t id = w.join(100);
  for (int step = 0; step < 4000; ++step) {
    if (rng() % 2 == 0 || live.empty()) {
      w.add(ref, 10 + rng() % 100);
      live.push_back(ref++);
    } else {
      // trade against the front-most order (FIFO), small size
      size_t pick = 0;
      QueueBook::OrderInfo b;
      if (!w.book.lookup(live[pick], b)) { live.erase(live.begin()); continue; }
      const uint32_t q = std::min<uint32_t>(b.shares, 1 + uint32_t(rng() % 40));
      w.trade(live[pick], q);
      if (!w.book.lookup(live[pick], b)) live.erase(live.begin());
    }
    const Shadow& s = w.tracker.all()[id];
    if (s.fill_ts == 0)
      for (int m = 0; m < kNumEst; ++m)
        if (w.est.state(id).fill_ts[m] == 0) CHECK(w.est.state(id).ahead[m] == s.ahead);
    if (s.fill_ts != 0) break;
  }
}

int main() {
  test_trades_and_adds_are_exact();
  test_cancel_ambiguity();
  test_volume_fill();
  test_random_no_cancels();
  if (g_fail) {
    std::fprintf(stderr, "%d check(s) failed\n", g_fail);
    return 1;
  }
  std::puts("l2 tests passed");
  return 0;
}
