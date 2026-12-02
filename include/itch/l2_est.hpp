#pragma once
// Queue-position estimators that only see what an L2 feed shows.
//
// An L2 feed gives the total size of each price level and the trades, but not who is where in
// the queue. A trader with only that has to guess how many shares are ahead of their order.
// These estimators make that guess from L2 information alone, so it can be compared with the
// exact position that ShadowTracker keeps from the full order-by-order (L3) ITCH data.
//
// What an estimator is allowed to see, per price level where a shadow order rests:
//   * trades at the level  -> they hit the front of the queue, so `ahead` shrinks by that volume
//   * net size change that is not a trade -> a cancel (size drops) or new orders (size grows)
//     New orders always join the back, so they never change `ahead`.
//     A cancel is the problem: it may have been ahead of us or behind us. The rules differ here:
//       kBehind  assume every cancel was behind us   (optimistic: we move up only via trades)
//       kAhead   assume every cancel was ahead of us (pessimistic: we move up as fast as possible)
//       kProp    assume cancels are spread evenly over the queue (ahead / total of them are ahead)
//
// The estimators can be fed event by event (best case) or sampled every N ms, like a real L2
// feed that only sends snapshots/net changes (see process_level / sample_all).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "itch/queue_book.hpp"
#include "itch/queue_sim.hpp"
#include "itch/types.hpp"

namespace itch {

enum Est { kBehind = 0, kAhead = 1, kProp = 2, kNumEst = 3 };

inline const char* est_name(int e) {
  static const char* n[] = {"cancels-behind", "cancels-ahead", "proportional"};
  return n[e];
}

struct EstState {
  uint64_t ahead[kNumEst] = {0, 0, 0};       // estimated shares ahead
  uint64_t after_zero[kNumEst] = {0, 0, 0};  // volume traded since the estimate reached 0
  uint64_t fill_ts[kNumEst] = {0, 0, 0};     // 0 = not filled (volume-based fill)
  uint64_t last_total = 0;                   // level size at the last observation
  uint64_t trade_acc = 0;                    // volume traded at the level since then
  uint8_t cp_done = 0;                       // checkpoints already recorded
};

class L2Estimators {
 public:
  // Call right after ShadowTracker::join, with the level size seen at that moment.
  void join(size_t id, uint64_t ahead, uint64_t level_total) {
    if (st_.size() <= id) st_.resize(id + 1);
    EstState& e = st_[id];
    for (int k = 0; k < kNumEst; ++k) e.ahead[k] = ahead;
    e.last_total = level_total;
  }

  EstState& state(size_t id) { return st_[id]; }
  const EstState& state(size_t id) const { return st_[id]; }

  // A trade of `qty` shares at (side, price). Shadows at that level accumulate the volume;
  // shadows resting at a worse price see their level swept and count as filled.
  void on_trade(const ShadowTracker& t, Side side, uint32_t price, uint32_t qty, uint64_t ts) {
    for (size_t k : t.active()) {
      const Shadow& s = t.all()[k];
      if (s.side != side) continue;
      const bool bid = s.side == Side::Bid;
      if (price == s.price) {
        st_[k].trade_acc += qty;
      } else if (bid ? price < s.price : price > s.price) {
        for (int e = 0; e < kNumEst; ++e)
          if (st_[k].fill_ts[e] == 0) st_[k].fill_ts[e] = ts;
      }
    }
  }

  // Observe one level (event-by-event mode): update every shadow resting at (side, price).
  void process_level(const ShadowTracker& t, const QueueBook& book, Side side, uint32_t price, uint64_t ts) {
    for (size_t k : t.active()) {
      const Shadow& s = t.all()[k];
      if (s.side == side && s.price == price) observe(k, s, book.level_qty(side, price), ts);
    }
  }

  // Observe every active shadow's level (sampled mode: call every N ms of market time).
  void sample_all(const ShadowTracker& t, const QueueBook& book, uint64_t ts) {
    for (size_t k : t.active()) {
      const Shadow& s = t.all()[k];
      observe(k, s, book.level_qty(s.side, s.price), ts);
    }
  }

 private:
  void observe(size_t k, const Shadow& s, uint64_t now_total, uint64_t ts) {
    EstState& e = st_[k];
    const uint64_t trades = e.trade_acc;
    // Level size just before the (net) non-trade change: last size minus what traded.
    const uint64_t before = e.last_total > trades ? e.last_total - trades : 0;
    const uint64_t cancelled = before > now_total ? before - now_total : 0;  // net removed (adds net to 0)
    for (int m = 0; m < kNumEst; ++m) {
      if (e.fill_ts[m] != 0) continue;
      // 1) trades consume the front of the queue
      const uint64_t used = std::min(trades, e.ahead[m]);
      e.ahead[m] -= used;
      const uint64_t left = trades - used;
      if (left > 0 && e.ahead[m] == 0) {
        e.after_zero[m] += left;
        if (e.after_zero[m] >= s.size) {
          e.fill_ts[m] = ts;
          continue;
        }
      }
      // 2) cancels: where were they?
      if (cancelled > 0 && e.ahead[m] > 0) {
        uint64_t d = 0;
        if (m == kAhead) {
          d = cancelled;
        } else if (m == kProp) {
          const double frac = before ? std::min(1.0, double(e.ahead[m]) / double(before)) : 0.0;
          d = uint64_t(std::llround(double(cancelled) * frac));
        }
        e.ahead[m] -= std::min(d, e.ahead[m]);
      }
    }
    e.last_total = now_total;
    e.trade_acc = 0;
  }

  std::vector<EstState> st_;
};

}  // namespace itch
