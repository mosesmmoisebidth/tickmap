// Synthetic NASDAQ TotalView-ITCH 5.0 day, for tests and the in-browser demo.
//
// Produces a valid, time-ordered BinaryFILE stream: system events, a stock directory,
// trading actions, then order flow (adds, cancels, deletes, replaces, executions, hidden
// trades), opening and closing crosses with NOII imbalance messages, news bursts and
// microbursts. The intraday intensity follows the familiar U shape: quiet pre-market, a
// burst at the 09:30 open, a lull at midday, a rush into the 16:00 close, then after-hours.
//
// It is NOT market data: symbols, prices and flow are invented. Deterministic per seed.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <queue>
#include <random>
#include <string>
#include <vector>

#include "itch.hpp"

namespace tickmap {

struct GenConfig {
  uint32_t stocks = 48;
  uint64_t target_messages = 6'000'000;
  uint64_t seed = 20191230;
};

class DayGenerator {
 public:
  explicit DayGenerator(const GenConfig& cfg) : cfg_(cfg), rng_(cfg.seed) {
    static const char* kNames[] = {"ACME", "BOLT", "CRUX", "DYNO", "EMBR", "FERN", "GLYF", "HUSK", "IRIS", "JADE",
                                   "KELP", "LUMN", "MOSS", "NIMB", "OPAL", "PLUM", "QUIL", "RIVT", "SILO", "TUSK",
                                   "UMBR", "VELA", "WISP", "XYLO", "YURT", "ZINC", "ARCX", "BRIX", "CYAN", "DUNE",
                                   "ETCH", "FROX", "GUST", "HIVE", "INKY", "JOLT", "KNOT", "LOOM", "MIRA", "NEON",
                                   "ORCA", "PEAK", "QUOX", "REEF", "SOLR", "TIDE", "UPLX", "VIBE", "WREN", "XERA",
                                   "YOKE", "ZEPH", "AXLE", "BYTE", "CORE", "DART", "EDGE", "FLOW", "GRIT", "HAZE"};
    std::lognormal_distribution<double> px(std::log(40.0), 1.0);
    double total_w = 0;
    for (uint32_t i = 0; i < cfg_.stocks; ++i) {
      Stock s;
      const std::string name = i < 60 ? kNames[i] : ("SYN" + std::to_string(i));
      std::memset(s.sym, ' ', 8);
      std::memcpy(s.sym, name.data(), name.size() > 8 ? 8 : name.size());
      s.mid = std::max(2.0, std::min(900.0, px(rng_)));
      s.weight = 1.0 / std::pow(double(i + 1), 0.9);  // Zipf-like activity
      s.vol = 0.0006 + 0.0012 * unif();
      total_w += s.weight;
      stocks_.push_back(s);
    }
    cum_.resize(stocks_.size());
    double c = 0;
    for (size_t i = 0; i < stocks_.size(); ++i) { c += stocks_[i].weight / total_w; cum_[i] = c; }
    // News: a few stocks get a sudden burst of activity and a price jump.
    for (int k = 0; k < 6; ++k) {
      News n;
      n.stock = uint32_t(rng_() % stocks_.size());
      n.t = hms(9, 45) + uint64_t(unif() * double(hms(15, 30) - hms(9, 45)));
      n.len = uint64_t((20 + unif() * 90) * 1e9);
      n.jump = (unif() < 0.5 ? -1 : 1) * (0.01 + 0.03 * unif());
      news_.push_back(n);
    }
    // Normalize the intensity so the day lands near target_messages.
    double area = 0;
    for (uint64_t t = kStart; t < kEnd; t += kNsPerSec) area += shape(t);
    scale_ = double(cfg_.target_messages) / area;
    schedule_fixed();
    t_ = kStart;
  }

  // Appends framed messages to out until about `budget` bytes were written. Returns false
  // once the day is complete.
  bool next(std::vector<uint8_t>& out, size_t budget) {
    const size_t stop = out.size() + budget;
    while (out.size() < stop) {
      if (done_) return false;
      step(out);
    }
    return !done_;
  }

  uint64_t messages() const { return msgs_; }

 private:
  static constexpr uint64_t hms(int h, int m, int s = 0) { return (uint64_t(h) * 3600 + uint64_t(m) * 60 + uint64_t(s)) * kNsPerSec; }
  static constexpr uint64_t kStart = 4ull * 3600 * kNsPerSec, kEnd = 20ull * 3600 * kNsPerSec;

  struct LiveOrder { uint64_t ref; uint32_t price; uint32_t shares; uint8_t side; };
  struct Stock {
    char sym[8];
    double mid, weight, vol;
    std::vector<LiveOrder> live;
    uint32_t best_bid = 0, best_ask = 0;
  };
  struct News { uint32_t stock; uint64_t t, len; double jump; bool applied = false; };
  struct Fixed {  // scheduled message
    uint64_t t;
    int kind;  // 0 system event, 1 opening cross, 2 closing cross, 3 NOII, 4 trading action
    uint32_t stock;
    char code;
    bool operator>(const Fixed& o) const { return t > o.t; }
  };

  double unif() { return std::uniform_real_distribution<double>(0, 1)(rng_); }

  // Relative intensity at time t (messages per second before scaling).
  double shape(uint64_t t) const {
    const double h = double(t) / 3.6e12;
    if (h < 9.5) return 0.03 + 0.05 * std::exp((h - 9.5) * 3);       // pre-market, building into the open
    if (h < 16.0) {
      const double open = 2.2 * std::exp(-(h - 9.5) / 0.22);          // opening burst
      const double close = 1.4 * std::exp(-(16.0 - h) / 0.35);        // closing rush
      const double lunch = -0.12 * std::exp(-std::pow((h - 12.7) / 0.9, 2));
      return 0.45 + open + close + lunch;
    }
    return 0.04 * std::exp(-(h - 16.0) * 0.5) + 0.01;                 // after hours
  }
  double rate(uint64_t t) const {
    double r = shape(t) * scale_;
    for (const News& n : news_)
      if (t >= n.t && t < n.t + n.len) r *= 1.0 + 6.0 * std::exp(-double(t - n.t) / double(n.len) * 3);
    return r;
  }

  void schedule_fixed() {
    auto sys = [&](uint64_t t, char c) { fixed_.push({t, 0, 0, c}); };
    sys(kStart - hms(0, 0, 30), 'O');
    sys(kStart, 'S');
    sys(hms(9, 30), 'Q');
    sys(hms(16, 0), 'M');
    sys(kEnd, 'E');
    sys(kEnd + hms(0, 5), 'C');
    for (uint32_t i = 0; i < stocks_.size(); ++i) {
      fixed_.push({kStart - hms(0, 0, 20) + i * 1000, 5, i, 'R'});  // stock directory
      fixed_.push({kStart - hms(0, 0, 10) + i * 1000, 4, i, 'T'});
      fixed_.push({hms(9, 30) + 1000 + i * 3000, 1, i, 'O'});
      fixed_.push({hms(16, 0) + 2000 + i * 3000, 2, i, 'C'});
      for (int s = 120; s > 0; s -= 1) {
        fixed_.push({hms(9, 30) - uint64_t(s) * kNsPerSec + i * 500, 3, i, 'O'});
        if (s <= 600) fixed_.push({hms(16, 0) - uint64_t(s) * kNsPerSec + i * 500, 3, i, 'C'});
      }
      for (int s = 600; s > 120; s -= 1) fixed_.push({hms(16, 0) - uint64_t(s) * kNsPerSec + i * 500, 3, i, 'C'});
    }
  }

  uint8_t* frame(std::vector<uint8_t>& out, uint8_t type, uint16_t locate, uint64_t ts) {
    const uint8_t len = kMsgSize.v[type];
    const size_t at = out.size();
    out.resize(at + 2 + len);
    uint8_t* p = out.data() + at;
    put_be16(p, len);
    std::memset(p + 2, 0, len);
    p[2] = type;
    put_be16(p + 3, locate);
    put_be48(p + 7, ts);
    ++msgs_;
    return p + 2;
  }

  uint32_t tick_round(double px) const { return uint32_t(std::llround(px * 100.0)) * 100; }  // $0.01 ticks

  void refresh_touch(Stock& s) {
    s.best_bid = 0;
    s.best_ask = 0;
    for (const LiveOrder& o : s.live) {
      if (o.side == 'B' && o.price > s.best_bid) s.best_bid = o.price;
      if (o.side == 'S' && (!s.best_ask || o.price < s.best_ask)) s.best_ask = o.price;
    }
  }

  void emit_fixed(std::vector<uint8_t>& out, const Fixed& f) {
    const uint16_t loc = uint16_t(f.stock + 1);
    Stock* s = f.kind ? &stocks_[f.stock] : nullptr;
    switch (f.kind) {
      case 0: {
        uint8_t* m = frame(out, 'S', 0, f.t);
        m[11] = uint8_t(f.code);
        if (f.code == 'C') done_ = true;
        break;
      }
      case 5: {
        uint8_t* m = frame(out, 'R', loc, f.t);
        std::memcpy(m + dir::kStock, s->sym, 8);
        m[dir::kMarketCat] = 'Q'; m[dir::kFinStatus] = 'N';
        put_be32(m + dir::kRoundLot, 100);
        m[dir::kRoundLotsOnly] = 'N'; m[dir::kIssueClass] = 'C'; m[dir::kIssueSub] = 'Z'; m[dir::kIssueSub + 1] = ' ';
        m[dir::kAuth] = 'P'; m[dir::kShortSale] = 'N'; m[dir::kIpo] = ' '; m[dir::kLuldTier] = '1'; m[dir::kEtp] = 'N';
        m[dir::kInverse] = 'N';
        break;
      }
      case 4: {
        uint8_t* m = frame(out, 'H', loc, f.t);
        std::memcpy(m + 11, s->sym, 8);
        m[19] = 'T'; m[20] = ' '; std::memcpy(m + 21, "    ", 4);
        break;
      }
      case 1:
      case 2: {
        uint8_t* m = frame(out, 'Q', loc, f.t);
        const uint64_t shares = uint64_t(5000 + unif() * 400000 * s->weight * 10);
        put_be64(m + crs::kShares, shares);
        std::memcpy(m + crs::kStock, s->sym, 8);
        put_be32(m + crs::kPrice, tick_round(s->mid));
        put_be64(m + crs::kMatch, ++match_);
        m[crs::kType] = uint8_t(f.code);
        break;
      }
      case 3: {
        uint8_t* m = frame(out, 'I', loc, f.t);
        put_be64(m + 11, uint64_t(20000 + unif() * 200000));
        put_be64(m + 19, uint64_t(unif() * 50000));
        m[27] = unif() < 0.5 ? 'B' : 'S';
        std::memcpy(m + 28, s->sym, 8);
        const uint32_t px = tick_round(s->mid);
        put_be32(m + 36, px); put_be32(m + 40, px); put_be32(m + 44, px);
        m[48] = uint8_t(f.code); m[49] = 'L';
        break;
      }
    }
  }

  void step(std::vector<uint8_t>& out) {
    // Next random order-flow event, unless a scheduled message comes first.
    if (next_flow_ == 0) next_flow_ = advance(t_);
    if (!fixed_.empty() && fixed_.top().t <= next_flow_) {
      const Fixed f = fixed_.top();
      fixed_.pop();
      t_ = std::max(t_, f.t);
      emit_fixed(out, Fixed{t_, f.kind, f.stock, f.code});
      return;
    }
    if (next_flow_ >= kEnd) { next_flow_ = UINT64_MAX; return; }
    t_ = next_flow_;
    next_flow_ = 0;
    flow(out);
  }

  uint64_t advance(uint64_t t) {
    // Microbursts: sometimes the next message is only nanoseconds away.
    if (burst_left_ > 0) { --burst_left_; return t + 1 + rng_() % 400; }
    if (unif() < 0.0007) burst_left_ = 20 + rng_() % 200;
    const double r = std::max(rate(t), 1e-3);
    const double gap = -std::log(1.0 - unif()) / r;  // exponential inter-arrival, seconds
    return t + std::max<uint64_t>(1, uint64_t(gap * 1e9));
  }

  uint32_t pick_stock() {
    double u = unif();
    for (const News& n : news_)
      if (t_ >= n.t && t_ < n.t + n.len && unif() < 0.35) return n.stock;
    size_t lo = 0, hi = cum_.size() - 1;
    while (lo < hi) { const size_t mid = (lo + hi) / 2; if (cum_[mid] < u) lo = mid + 1; else hi = mid; }
    return uint32_t(lo);
  }

  void flow(std::vector<uint8_t>& out) {
    const uint32_t si = pick_stock();
    Stock& s = stocks_[si];
    const uint16_t loc = uint16_t(si + 1);
    for (News& n : news_)
      if (n.stock == si && !n.applied && t_ >= n.t) { s.mid *= 1.0 + n.jump; n.applied = true; }
    s.mid *= std::exp(s.vol * std::normal_distribution<double>(0, 1)(rng_) * 0.25);
    s.mid = std::max(1.0, s.mid);

    // Event mix: adds ~45%, deletes ~42% (cancels dominate real feeds), the rest replaces,
    // partial cancels, executions and hidden trades. Deep books get swept toward balance.
    double u = unif();
    const bool can_touch = !s.live.empty();
    if (s.live.size() > 300 && u < 0.45 && unif() < 0.4) u = 0.5;
    if (!can_touch || u < 0.45) {  // add
      const uint8_t side = unif() < 0.5 ? 'B' : 'S';
      const double depth = std::floor(-std::log(1.0 - unif()) * 3.0);  // ticks from the touch
      uint32_t price = side == 'B' ? tick_round(s.mid - 0.01 * (1 + depth)) : tick_round(s.mid + 0.01 * (1 + depth));
      if (side == 'B' && s.best_ask && price >= s.best_ask) price = s.best_ask - 100;
      if (side == 'S' && s.best_bid && price <= s.best_bid) price = s.best_bid + 100;
      if (price < 100) price = 100;
      const uint32_t shares = 100 * uint32_t(1 + std::floor(-std::log(1.0 - unif()) * 2.5));
      const uint64_t ref = ++ref_;
      const bool mpid = unif() < 0.01;
      uint8_t* m = frame(out, mpid ? 'F' : 'A', loc, t_);
      put_be64(m + add::kRef, ref);
      m[add::kSide] = side;
      put_be32(m + add::kShares, shares);
      std::memcpy(m + add::kStock, s.sym, 8);
      put_be32(m + add::kPrice, price);
      if (mpid) std::memcpy(m + add::kMpid, "SYNT", 4);
      s.live.push_back({ref, price, shares, side});
      if (side == 'B' && price > s.best_bid) s.best_bid = price;
      if (side == 'S' && (!s.best_ask || price < s.best_ask)) s.best_ask = price;
      return;
    }
    // Pick a resting order, biased to recent ones (most orders die young).
    const size_t n = s.live.size();
    const size_t back = std::min(n - 1, size_t(-std::log(1.0 - unif()) * 6.0));
    // Bias to recent orders, but sweep stale ones once a book gets deep so it stays bounded.
    const size_t idx = (unif() < 0.8 && n < 400) ? n - 1 - back : size_t(rng_() % n);
    LiveOrder& o = s.live[idx];
    auto at_touch = [&](const LiveOrder& x) {
      return (x.side == 'B' && x.price == s.best_bid) || (x.side == 'S' && x.price == s.best_ask);
    };
    auto remove = [&] {  // only a touch order can move the touch: rescan just then
      const bool touch = at_touch(o);
      s.live[idx] = s.live.back();
      s.live.pop_back();
      if (touch) refresh_touch(s);
    };
    if (u < 0.87) {  // delete
      uint8_t* m = frame(out, 'D', loc, t_);
      put_be64(m + del::kRef, o.ref);
      remove();
    } else if (u < 0.89) {  // partial cancel
      const uint32_t c = std::max<uint32_t>(1, o.shares / 2);
      uint8_t* m = frame(out, 'X', loc, t_);
      put_be64(m + cxl::kRef, o.ref);
      put_be32(m + cxl::kShares, c);
      if (c >= o.shares) remove(); else o.shares -= c;
    } else if (u < 0.93) {  // replace
      const uint64_t nref = ++ref_;
      const int dt = int(rng_() % 3) - 1;
      uint32_t np = o.price + uint32_t(dt * 100);
      if (o.side == 'B' && s.best_ask && np >= s.best_ask) np = s.best_ask - 100;
      if (o.side == 'S' && s.best_bid && np <= s.best_bid) np = s.best_bid + 100;
      if (np < 100) np = 100;
      uint8_t* m = frame(out, 'U', loc, t_);
      put_be64(m + rep::kOld, o.ref);
      put_be64(m + rep::kNew, nref);
      put_be32(m + rep::kShares, o.shares);
      put_be32(m + rep::kPrice, np);
      const bool touch = at_touch(o);
      o.ref = nref;
      o.price = np;
      if (touch) refresh_touch(s);
      else if (o.side == 'B' && np > s.best_bid) s.best_bid = np;
      else if (o.side == 'S' && (!s.best_ask || np < s.best_ask)) s.best_ask = np;
    } else if (u < 0.99) {  // execution at the touch
      const uint8_t side = unif() < 0.5 ? 'B' : 'S';
      const uint32_t touch = side == 'B' ? s.best_bid : s.best_ask;
      size_t j = SIZE_MAX;
      for (size_t q = 0; q < n; ++q)
        if (s.live[q].side == side && s.live[q].price == touch) { j = q; break; }
      if (j == SIZE_MAX) return;
      LiveOrder& e = s.live[j];
      const uint32_t qty = std::min(e.shares, 100 * uint32_t(1 + rng_() % 3));
      const bool with_price = unif() < 0.04;
      uint8_t* m = frame(out, with_price ? 'C' : 'E', loc, t_);
      put_be64(m + exe::kRef, e.ref);
      put_be32(m + exe::kShares, qty);
      put_be64(m + exe::kMatch, ++match_);
      if (with_price) { m[exe::kPrintable] = 'Y'; put_be32(m + exe::kPrice, e.price); }
      if (qty >= e.shares) { s.live[j] = s.live.back(); s.live.pop_back(); refresh_touch(s); }  // was at the touch
      else e.shares -= qty;
    } else {  // non-displayed trade
      uint8_t* m = frame(out, 'P', loc, t_);
      m[trd::kSide] = unif() < 0.5 ? 'B' : 'S';
      put_be32(m + trd::kShares, 100 * uint32_t(1 + rng_() % 5));
      std::memcpy(m + trd::kStock, s.sym, 8);
      put_be32(m + trd::kPrice, tick_round(s.mid));
      put_be64(m + trd::kMatch, ++match_);
    }
  }

  GenConfig cfg_;
  std::mt19937_64 rng_;
  std::vector<Stock> stocks_;
  std::vector<double> cum_;
  std::vector<News> news_;
  std::priority_queue<Fixed, std::vector<Fixed>, std::greater<Fixed>> fixed_;
  double scale_ = 1;
  uint64_t t_ = 0, next_flow_ = 0, ref_ = 1000, match_ = 0, msgs_ = 0;
  uint32_t burst_left_ = 0;
  bool done_ = false;
};

inline std::vector<uint8_t> generate_day(const GenConfig& cfg) {
  DayGenerator g(cfg);
  std::vector<uint8_t> out;
  out.reserve(size_t(cfg.target_messages) * 32);
  while (g.next(out, 1 << 20)) {}
  return out;
}

}  // namespace tickmap
