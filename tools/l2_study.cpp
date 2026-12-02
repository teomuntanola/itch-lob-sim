// How wrong is a queue-position estimate that only uses L2 information?
//
// Same experiment as queue_study (hypothetical orders at the best bid/ask, one per side every
// --every seconds), but each order also carries three estimators that only see level sizes and
// trades (see l2_est.hpp). Their estimated "shares ahead" is compared with the exact value that
// ITCH (order-by-order) data gives, and their implied fill rates with the exact queue-aware one.
//
//   l2_study --symbol MSFT [--l2-ms N] [--window SEC] [--from HH:MM:SS] [--to HH:MM:SS] [--every SEC] <itch-file|->
//
// --l2-ms 0 (default): the estimators see every event (best case for an L2 feed)
// --l2-ms N          : they only look at the book every N ms, like a snapshot-based L2 feed
// --window SEC       : for the ranking test, "will the order fill in the next SEC seconds?" (default 10)
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "itch/l2_est.hpp"
#include "itch/parser.hpp"
#include "itch/queue_book.hpp"
#include "itch/queue_sim.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace itch;

namespace {

uint64_t parse_clock(const char* text) {
  unsigned h = 0, m = 0, s = 0;
  if (std::sscanf(text, "%u:%u:%u", &h, &m, &s) != 3 || h > 23 || m > 59 || s > 59) {
    std::fprintf(stderr, "bad time '%s' (expected HH:MM:SS)\n", text);
    std::exit(2);
  }
  return (uint64_t(h) * 3600 + uint64_t(m) * 60 + s) * 1000000000ULL;
}


struct Rec {  // one shadow at one checkpoint, while still waiting in the exact model
  size_t id;
  int64_t truth;
  int64_t level;  // total shares resting at the order's price when the checkpoint was taken
  int64_t est[kNumEst];
};

struct Study {
  std::string symbol;
  char sym[8];
  uint64_t from_ns = 0, to_ns = ~0ULL, every_ns = 1000000000ULL, horizon_ns = 300ULL * 1000000000ULL;
  uint64_t l2_ns = 0;
  uint64_t window_ns = 10000000000ULL;
  uint64_t cp_ns[3] = {1000000000ULL, 10000000000ULL, 30000000000ULL};  // error checkpoints
  uint32_t size = 100;

  QueueBook book;
  ShadowTracker tracker;
  L2Estimators est;
  bool found = false;
  uint16_t locate = 0;
  uint64_t next_spawn = 0, next_sample = 0, last_ts = 0, messages = 0, applied = 0;
  std::vector<Rec> recs[3];

  void init() {
    std::memset(sym, ' ', sizeof(sym));
    std::memcpy(sym, symbol.data(), std::min<size_t>(symbol.size(), sizeof(sym)));
  }
  bool mine(uint16_t loc) const { return found && loc == locate; }

  void checkpoints(uint64_t ts) {
    for (size_t k : tracker.active()) {
      const Shadow& s = tracker.all()[k];
      EstState& e = est.state(k);
      if (e.cp_done == 7) continue;
      for (int c = 0; c < 3; ++c) {
        if (e.cp_done & (1u << c)) continue;
        const uint64_t at = s.join_ts + cp_ns[c];
        if (ts < at) continue;
        e.cp_done |= uint8_t(1u << c);
        if (s.fill_ts != 0 && s.fill_ts <= at) continue;  // already filled: no queue position any more
        Rec r;
        r.id = k;
        r.truth = int64_t(s.ahead);
        r.level = int64_t(book.level_qty(s.side, s.price));
        for (int m = 0; m < kNumEst; ++m) r.est[m] = int64_t(e.ahead[m]);
        recs[c].push_back(r);
      }
    }
  }

  // Called before every event of our symbol.
  void tick(uint64_t ts) {
    last_ts = ts;
    if (l2_ns > 0 && ts >= next_sample) {
      est.sample_all(tracker, book, ts);
      next_sample = (ts / l2_ns + 1) * l2_ns;
    }
    checkpoints(ts);
    if (ts >= from_ns && ts <= to_ns) {
      if (next_spawn == 0) next_spawn = from_ns;
      if (ts >= next_spawn) {
        for (Side s : {Side::Bid, Side::Ask}) {
          const auto best = s == Side::Bid ? book.best_bid() : book.best_ask();
          if (!best) continue;
          const uint64_t total = book.level_qty(s, best->price);
          const size_t id = tracker.join(s, best->price, size, book.next_seq(), total, ts);
          est.join(id, total, total);
        }
        while (next_spawn <= ts) next_spawn += every_ns;
      }
    }
    if (ts > horizon_ns) tracker.retire(ts - horizon_ns);
  }

  void level_changed(Side side, uint32_t price, uint64_t ts) {
    if (l2_ns == 0) est.process_level(tracker, book, side, price, ts);
  }

  void on(const StockDirectory& m) {
    if (!found && std::memcmp(m.stock, sym, sizeof(sym)) == 0) {
      found = true;
      locate = m.locate;
    }
  }
  void on(const AddOrder& m) {
    if (!mine(m.locate)) return;
    tick(m.ts);
    ++applied;
    book.add(m.ref, m.side, m.shares, m.price);
    level_changed(m.side, m.price, m.ts);
  }
  void on(const OrderExecuted& m) {
    if (!mine(m.locate)) return;
    tick(m.ts);
    ++applied;
    QueueBook::OrderInfo b;
    if (book.reduce(m.ref, m.shares, &b)) {
      const uint32_t q = std::min(m.shares, b.shares);
      tracker.on_execute(b, q, m.ts);
      est.on_trade(tracker, b.side, b.price, q, m.ts);
      level_changed(b.side, b.price, m.ts);
    }
  }
  void on(const OrderCancel& m) {
    if (!mine(m.locate)) return;
    tick(m.ts);
    ++applied;
    QueueBook::OrderInfo b;
    if (book.reduce(m.ref, m.shares, &b)) {
      tracker.on_reduce(b, std::min(m.shares, b.shares));
      level_changed(b.side, b.price, m.ts);
    }
  }
  void on(const OrderDelete& m) {
    if (!mine(m.locate)) return;
    tick(m.ts);
    ++applied;
    QueueBook::OrderInfo b;
    if (book.remove(m.ref, &b)) {
      tracker.on_reduce(b, b.shares);
      level_changed(b.side, b.price, m.ts);
    }
  }
  void on(const OrderReplace& m) {
    if (!mine(m.locate)) return;
    tick(m.ts);
    ++applied;
    QueueBook::OrderInfo b;
    if (book.replace(m.old_ref, m.new_ref, m.shares, m.price, &b)) {
      tracker.on_reduce(b, b.shares);
      level_changed(b.side, b.price, m.ts);
      level_changed(b.side, m.price, m.ts);
    }
  }

  void process(const uint8_t* msg, size_t len) {
    ++messages;
    parse_message(msg, len, *this);
  }
};

double pct(size_t n, size_t d) { return d ? 100.0 * double(n) / double(d) : 0.0; }

int64_t quantile(std::vector<int64_t> v, double q) {
  if (v.empty()) return 0;
  const size_t i = std::min(v.size() - 1, size_t(q * double(v.size())));
  std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(i), v.end());
  return v[i];
}

// Area under the ROC curve for "higher score = more likely positive" (ties get half credit).
// 0.5 = no better than random, 1.0 = perfect ranking. Returns -1 if one class is empty.
double auc(const std::vector<int64_t>& score, const std::vector<char>& pos) {
  const size_t n = score.size();
  std::vector<size_t> idx(n);
  for (size_t i = 0; i < n; ++i) idx[i] = i;
  std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return score[a] < score[b]; });
  double rank_sum = 0;
  size_t np = 0;
  for (size_t i = 0; i < n;) {
    size_t j = i;
    while (j < n && score[idx[j]] == score[idx[i]]) ++j;
    const double avg_rank = 0.5 * double(i + 1 + j);  // ranks are 1-based
    for (size_t k = i; k < j; ++k)
      if (pos[idx[k]]) { rank_sum += avg_rank; ++np; }
    i = j;
  }
  const size_t nn = n - np;
  if (np == 0 || nn == 0) return -1.0;
  return (rank_sum - 0.5 * double(np) * double(np + 1)) / (double(np) * double(nn));
}

}  // namespace

int main(int argc, char** argv) {
  Study st;
  std::string path;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--symbol") st.symbol = next();
    else if (a == "--from") st.from_ns = parse_clock(next());
    else if (a == "--to") st.to_ns = parse_clock(next());
    else if (a == "--every") st.every_ns = uint64_t(std::atof(next()) * 1e9);
    else if (a == "--l2-ms") st.l2_ns = uint64_t(std::atof(next()) * 1e6);
    else if (a == "--window") st.window_ns = uint64_t(std::atof(next()) * 1e9);
    else if (a == "--size") st.size = uint32_t(std::atoi(next()));
    else if (a == "--cp") {
      double x[3];
      if (std::sscanf(next(), "%lf,%lf,%lf", &x[0], &x[1], &x[2]) != 3) { std::fputs("--cp expects a,b,c seconds\n", stderr); return 2; }
      for (int c = 0; c < 3; ++c) st.cp_ns[c] = uint64_t(x[c] * 1e9);
    }
    else if (a == "--horizon") st.horizon_ns = uint64_t(std::atof(next()) * 1e9);
    else if (a == "-h" || a == "--help") path = "";
    else path = a;
  }
  if (st.symbol.empty() || path.empty() || st.every_ns == 0 || st.size == 0) {
    std::fputs("usage: l2_study --symbol SYM [--l2-ms N] [--from HH:MM:SS] [--to HH:MM:SS] [--every SEC]\n"
               "                [--window SEC] [--size N] [--horizon SEC] <itch-file|->\n", stderr);
    return 2;
  }
  st.init();
  if (st.from_ns == 0) st.from_ns = parse_clock("09:35:00");
  if (st.to_ns == ~0ULL) st.to_ns = parse_clock("15:55:00");

  std::FILE* f = stdin;
  if (path != "-") {
    f = std::fopen(path.c_str(), "rb");
    if (!f) {
      std::perror(path.c_str());
      return 1;
    }
  }
#ifdef _WIN32
  else _setmode(_fileno(stdin), _O_BINARY);
#endif
  read_frames(f, [&](const uint8_t* m, size_t n) { st.process(m, n); });
  if (f != stdin) std::fclose(f);

  const auto& all = st.tracker.all();
  std::vector<char> scored(all.size(), 0);
  size_t n_scored = 0;
  for (size_t k = 0; k < all.size(); ++k)
    if (all[k].join_ts + st.horizon_ns <= st.last_ts) { scored[k] = 1; ++n_scored; }

  std::printf("symbol %s | %llu messages read, %llu applied | L2 view: %s\n", st.symbol.c_str(),
              (unsigned long long)st.messages, (unsigned long long)st.applied,
              st.l2_ns == 0 ? "every event" : "sampled");
  if (st.l2_ns) std::printf("L2 sampling interval: %.3g ms\n", double(st.l2_ns) / 1e6);
  std::printf("hypothetical orders: %u shares, one per side every %.3g s, scored over %.0f s: %zu of %zu\n\n",
              st.size, double(st.every_ns) / 1e9, double(st.horizon_ns) / 1e9, n_scored, all.size());
  if (n_scored == 0) {
    std::puts("nothing to score: was the symbol found and is the time window inside the data?");
    return 0;
  }

  std::puts("Error of the estimated shares ahead (estimate minus exact), for orders still waiting:");
  std::puts("  positive = the estimate thinks the order is further back than it really is");
  for (int c = 0; c < 3; ++c) {
    std::vector<const Rec*> rs;
    for (const Rec& r : st.recs[c]) if (scored[r.id]) rs.push_back(&r);
    std::vector<int64_t> truth;
    for (const Rec* r : rs) truth.push_back(r->truth);
    std::printf("\n  after %.3g s (n = %zu, exact shares ahead: median %lld)\n", st.cp_ns[c] / 1e9,
                rs.size(), (long long)quantile(truth, 0.5));
    std::puts("    estimator          median error   median |error|   p90 |error|   within 100 sh");
    for (int m = 0; m < kNumEst; ++m) {
      std::vector<int64_t> err, aerr;
      size_t within = 0;
      for (const Rec* r : rs) {
        const int64_t e = r->est[m] - r->truth;
        err.push_back(e);
        aerr.push_back(e < 0 ? -e : e);
        if (e >= -100 && e <= 100) ++within;
      }
      std::printf("    %-16s %12lld %16lld %11lld %12.1f %%\n", est_name(m), (long long)quantile(err, 0.5),
                  (long long)quantile(aerr, 0.5), (long long)quantile(aerr, 0.9), pct(within, rs.size()));
    }
  }

  {
    std::vector<int64_t> at_join;
    double sum = 0;
    size_t zero = 0;
    for (size_t k = 0; k < all.size(); ++k) {
      if (!scored[k]) continue;
      at_join.push_back(int64_t(all[k].ahead_at_join));
      sum += double(all[k].ahead_at_join);
      if (all[k].ahead_at_join == 0) ++zero;
    }
    std::printf("\nShares ahead at the moment of joining (all %zu scored orders): mean %.0f, p10 %lld, median %lld, p90 %lld, empty queue %.1f %%\n",
                at_join.size(), sum / double(at_join.size()), (long long)quantile(at_join, 0.1),
                (long long)quantile(at_join, 0.5), (long long)quantile(at_join, 0.9), pct(zero, at_join.size()));
  }

  std::printf("\nRanking test: at each checkpoint, can the estimate tell which waiting orders fill in the next %.3g s?\n",
              double(st.window_ns) / 1e9);
  std::puts("  AUC of -(shares ahead) against the exact outcome: 0.5 = random, 1.0 = perfect ranking");
  std::puts("  \"at join\" = never update the position after joining (no L2 tracking at all)");
  for (int c = 0; c < 3; ++c) {
    std::vector<const Rec*> rs;
    for (const Rec& r : st.recs[c]) {
      const Shadow& s = all[r.id];
      if (scored[r.id] && s.join_ts + st.cp_ns[c] + st.window_ns <= st.last_ts) rs.push_back(&r);
    }
    std::vector<char> pos;
    size_t npos = 0;
    for (const Rec* r : rs) {
      const Shadow& s = all[r->id];
      const bool f = s.fill_ts != 0 && s.fill_ts <= s.join_ts + st.cp_ns[c] + st.window_ns;
      pos.push_back(f ? 1 : 0);
      npos += f ? 1 : 0;
    }
    std::printf("\n  at %.3g s (n = %zu waiting, %.1f %% fill in the next window)\n", st.cp_ns[c] / 1e9, rs.size(),
                pct(npos, rs.size()));
    std::puts("    predictor            AUC");
    auto line = [&](const char* name, auto get) {
      std::vector<int64_t> sc;
      for (const Rec* r : rs) sc.push_back(-get(*r));
      const double a = auc(sc, pos);
      if (a < 0) std::printf("    %-16s %8s\n", name, "n/a");
      else std::printf("    %-16s %8.3f\n", name, a);
    };
    line("exact (ITCH)", [&](const Rec& r) { return r.truth; });
    for (int m = 0; m < kNumEst; ++m) line(est_name(m), [&](const Rec& r) { return r.est[m]; });
    line("at join", [&](const Rec& r) { return int64_t(all[r.id].ahead_at_join); });
    line("level size", [&](const Rec& r) { return r.level; });

    // Control: within groups of orders that have the SAME exact position, any AUC above 0.5 is
    // information the estimate carries about something other than where the order really is.
    struct Band { const char* name; int64_t lo, hi; };
    for (const Band& bd : {Band{"exact ahead = 0", 0, 0}, Band{"exact ahead 1-100", 1, 100}, Band{"exact ahead > 100", 101, INT64_MAX}}) {
      std::vector<const Rec*> sub;
      std::vector<char> sp;
      for (size_t i = 0; i < rs.size(); ++i)
        if (rs[i]->truth >= bd.lo && rs[i]->truth <= bd.hi) { sub.push_back(rs[i]); sp.push_back(pos[i]); }
      size_t sn = 0;
      for (char x : sp) sn += x;
      if (sub.size() < 200 || sn == 0 || sn == sub.size()) continue;
      std::printf("      control, %s (n = %zu, %.1f %% fill):", bd.name, sub.size(), pct(sn, sub.size()));
      for (int m = 0; m < kNumEst; ++m) {
        std::vector<int64_t> sc;
        for (const Rec* r : sub) sc.push_back(-r->est[m]);
        std::printf("  %s %.3f", est_name(m), auc(sc, sp));
      }
      {
        std::vector<int64_t> sc;
        for (const Rec* r : sub) sc.push_back(-r->level);
        std::printf("  level-size %.3f", auc(sc, sp));
      }
      std::putchar('\n');
    }
  }

  std::puts("\nShare of orders filled within T seconds: exact queue-aware vs implied by each L2 estimator");
  std::puts("     T        exact   cancels-behind   cancels-ahead   proportional");
  for (double T : {1.0, 10.0, 30.0, 60.0, 120.0, 300.0}) {
    const uint64_t lim = uint64_t(T * 1e9);
    if (lim > st.horizon_ns) continue;
    size_t ex = 0, e[kNumEst] = {0, 0, 0};
    for (size_t k = 0; k < all.size(); ++k) {
      if (!scored[k]) continue;
      const Shadow& s = all[k];
      if (s.fill_ts && s.fill_ts - s.join_ts <= lim) ++ex;
      const EstState& es = st.est.state(k);
      for (int m = 0; m < kNumEst; ++m)
        if (es.fill_ts[m] && es.fill_ts[m] - s.join_ts <= lim) ++e[m];
    }
    std::printf("%5.0f s %9.1f %% %15.1f %% %14.1f %% %12.1f %%\n", T, pct(ex, n_scored), pct(e[0], n_scored),
                pct(e[1], n_scored), pct(e[2], n_scored));
  }
  return 0;
}
