// Ingest engine: one pass over the day builds everything the viewer needs.
//
// An engine owns the stocks with (locate % shards == shard); locate 0 (system-wide
// messages) belongs to shard 0. Every shard frames the whole stream (framing is ~5 ns per
// message) but only processes its own stocks, so N shards run in parallel on N threads
// with no locking: an order always belongs to one stock, so books never cross shards.
//
// Per message of an owned stock it
//   * applies the message to the order book (needed to encode order references compactly),
//   * appends a compact record to the stock's log page (see log_codec.hpp),
//   * counts it into the time pyramids: 1 s and 100 ms bins per message category, 10 ms
//     bins in total, and per-stock per-minute counts for the heatmap,
//   * updates per-stock statistics (messages, trades, volume, VWAP, high/low).
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

#include "book.hpp"
#include "framer.hpp"
#include "itch.hpp"
#include "log_codec.hpp"

namespace tickmap {

constexpr uint64_t kDayStart = 3ull * 3600 * kNsPerSec;  // 03:00, before NASDAQ's first message
constexpr uint64_t kDaySpan = 18ull * 3600 * kNsPerSec;  // through 21:00
constexpr uint32_t kBins1s = 64800, kBins100ms = 648000, kBins10ms = 6480000, kMinutes = 1080;
enum Cat : uint8_t { kCatAdd = 0, kCatCancel = 1, kCatReplace = 2, kCatTrade = 3, kCatOther = 4, kCats = 5 };

inline uint8_t category(uint8_t type) {
  switch (type) {
    case 'A': case 'F': return kCatAdd;
    case 'X': case 'D': return kCatCancel;
    case 'U': return kCatReplace;
    case 'E': case 'C': case 'P': case 'Q': case 'B': return kCatTrade;
    default: return kCatOther;
  }
}

#pragma pack(push, 1)
struct PageEntry {  // 40 bytes, one per flushed page
  uint16_t locate;
  uint16_t count;
  uint32_t page_no;    // index of the page in this shard's page file
  uint32_t first_rec;  // stock-local index of the page's first record
  uint32_t k_start;
  uint64_t first_ts;   // timestamp of the first record
  uint64_t last_ts;
  uint64_t reserved;
};
struct StockInfo {  // from the stock directory message (R)
  char symbol[8];
  uint16_t locate;
  char market_category, financial_status;
  uint32_t round_lot;
  char issue_class, etp_flag, authenticity, trading_state;  // trading_state from H (T/H/P/Q)
  uint32_t halts;
};
struct StockStats {
  uint64_t messages, adds, cancels, deletes, executions, replaces;
  uint64_t trades, volume;  // printable executions, trades and crosses
  double notional;          // sum of price * shares, dollars
  uint32_t open_px, last_px, high_px, low_px;
  uint64_t first_ts, last_ts;
  uint32_t records, pages;
  uint32_t peak_live, live_at_close;
  uint32_t close_bid, close_ask;
};
#pragma pack(pop)

class Engine {
 public:
  Engine(uint32_t shard = 0, uint32_t shards = 1)
      : shard_(shard), shards_(shards ? shards : 1),
        bins_1s_(size_t(kBins1s) * kCats), bins_100ms_(size_t(kBins100ms) * kCats), bins_10ms_(kBins10ms) {}

  bool owns(uint16_t locate) const { return locate == 0 ? shard_ == 0 : locate % shards_ == shard_; }

  void feed(const uint8_t* p, size_t n) {
    framer_.feed(p, n, [this](const uint8_t* m, uint16_t len) { on_message(m, len); });
  }

  // Flushes the open page of every stock and fills the end-of-day statistics.
  void finish() {
    for (Writer& w : writers_)
      if (w.open) flush(w, w.locate);
    for (size_t loc = 0; loc < stats_.size(); ++loc) {
      if (stats_[loc].messages) {
        const Books::StockBook* b = books_.stock(uint16_t(loc));
        stats_[loc].live_at_close = b ? b->live : 0;
        const Top t = books_.top(uint16_t(loc));
        stats_[loc].close_bid = t.bid_px;
        stats_[loc].close_ask = t.ask_px;
      }
    }
    finished_ = true;
  }

  // ---- outputs ----
  std::vector<uint8_t>& pages() { return out_pages_; }  // completed pages, caller drains
  const std::vector<PageEntry>& page_index() const { return page_index_; }
  const std::vector<StockInfo>& stock_info() const { return info_; }
  const std::vector<StockStats>& stock_stats() const { return stats_; }
  const std::vector<uint32_t>& bins_1s() const { return bins_1s_; }
  const std::vector<uint32_t>& bins_100ms() const { return bins_100ms_; }
  const std::vector<uint32_t>& bins_10ms() const { return bins_10ms_; }
  const std::vector<uint32_t>& minutes() const { return minutes_; }  // [local stock][minute]
  const uint64_t* type_counts() const { return type_count_; }
  uint64_t messages_seen() const { return seen_; }
  uint64_t messages_owned() const { return owned_; }
  uint64_t bytes() const { return framer_.bytes(); }
  uint64_t first_ts() const { return first_ts_; }
  uint64_t last_ts() const { return last_ts_; }
  uint32_t pages_written() const { return page_no_; }
  uint32_t max_locate() const { return max_locate_; }
  const BookStats& book_stats() const { return books_.stats; }
  size_t live_orders() const { return books_.live_orders(); }
  uint32_t shard() const { return shard_; }
  uint32_t shards() const { return shards_; }
  // Row of `locate` in minutes(): owned stocks are packed (locate / shards).
  uint32_t local_row(uint16_t locate) const { return locate / shards_; }

 private:
  struct Writer {
    uint8_t buf[kPageSize];
    DeltaState s;
    PageHeader h;
    uint64_t first_rec_ts = 0;  // timestamp of the page's first record
    uint32_t used = 0, records = 0;
    uint16_t locate = 0;
    bool open = false;
  };

  // Writers are packed by local row (owned locates are congruent to the shard).
  Writer& writer(uint16_t loc) {
    const size_t row = local_row(loc);
    if (row >= writers_.size()) writers_.resize(row + 1);
    Writer& w = writers_[row];
    w.locate = loc;
    return w;
  }
  StockStats& st(uint16_t loc) {
    if (loc >= stats_.size()) stats_.resize(size_t(loc) + 1, StockStats{});
    return stats_[loc];
  }

  void open_page(Writer& w, uint16_t loc) {
    PageHeader& h = w.h;
    h.magic = kPageMagic;
    h.locate = loc;
    h.count = 0;
    h.first_rec = w.records;
    h.k_start = w.s.k;
    h.first_ts = w.s.ts;
    h.last_ts = w.s.ts;
    h.last_ref = w.s.ref;
    h.last_match = w.s.match;
    h.last_price = w.s.price;
    h.used = 0;
    h.reserved = 0;
    w.used = 0;
    w.open = true;
  }

  void flush(Writer& w, uint16_t loc) {
    w.h.used = w.used;
    std::memcpy(w.buf, &w.h, kPageHeader);
    std::memset(w.buf + kPageHeader + w.used, 0, kPagePayload - w.used);
    out_pages_.insert(out_pages_.end(), w.buf, w.buf + kPageSize);
    PageEntry e{};
    e.locate = loc;
    e.count = w.h.count;
    e.page_no = page_no_++;
    e.first_rec = w.h.first_rec;
    e.k_start = w.h.k_start;
    e.first_ts = w.first_rec_ts;
    e.last_ts = w.h.last_ts;
    page_index_.push_back(e);
    st(loc).pages += 1;
    w.open = false;
  }

  void on_message(const uint8_t* m, uint16_t len) {
    ++seen_;
    const uint16_t loc = be16(m + off::kLocate);
    if (!owns(loc)) return;
    ++owned_;
    const uint8_t type = m[0];
    const uint64_t ts = be48(m + off::kTs);
    ++type_count_[type];
    if (!first_ts_) first_ts_ = ts;
    last_ts_ = ts;
    if (loc > max_locate_) max_locate_ = loc;

    // time pyramids
    const uint8_t cat = category(type);
    if (ts >= kDayStart && ts < kDayStart + kDaySpan) {
      const uint64_t t = ts - kDayStart;
      ++bins_10ms_[t / 10000000ull];
      ++bins_100ms_[(t / 100000000ull) * kCats + cat];
      ++bins_1s_[(t / kNsPerSec) * kCats + cat];
      if (loc) {
        const size_t row = local_row(loc);
        if ((row + 1) * kMinutes > minutes_.size()) minutes_.resize((row + 1) * kMinutes, 0);
        ++minutes_[row * kMinutes + t / (60 * kNsPerSec)];
      }
    }

    StockStats& s = st(loc);
    if (!s.messages) s.first_ts = ts;
    ++s.messages;
    s.last_ts = ts;

    if (type == 'R') {
      if (loc >= info_.size()) info_.resize(size_t(loc) + 1, StockInfo{});
      StockInfo& in = info_[loc];
      std::memcpy(in.symbol, m + dir::kStock, 8);
      in.locate = loc;
      in.market_category = char(m[dir::kMarketCat]);
      in.financial_status = char(m[dir::kFinStatus]);
      in.round_lot = be32(m + dir::kRoundLot);
      in.issue_class = char(m[dir::kIssueClass]);
      in.etp_flag = char(m[dir::kEtp]);
      in.authenticity = char(m[dir::kAuth]);
    } else if (type == 'H' && loc < info_.size()) {
      info_[loc].trading_state = char(m[19]);
      if (m[19] == 'H') info_[loc].halts += 1;
    }

    Writer& w = writer(loc);
    if (!w.open) open_page(w, loc);
    else if (w.used + kMaxRecord > kPagePayload) { flush(w, loc); open_page(w, loc); }
    if (w.h.count == 0) w.first_rec_ts = ts;
    uint8_t* const start = w.buf + kPageHeader + w.used;
    uint8_t* p = start;

    switch (type) {
      case 'A':
      case 'F': {
        const uint64_t ref = be64(m + add::kRef);
        const uint32_t shares = be32(m + add::kShares), px = be32(m + add::kPrice);
        uint32_t mpid = 0;
        if (type == 'F') std::memcpy(&mpid, m + add::kMpid, 4);
        const uint32_t k = w.s.k;
        p = Encoder::add(p, w.s, ts, ref, m[add::kSide] == 'S', shares, px, mpid);
        books_.add(loc, ref, m[add::kSide], shares, px, mpid, k);
        ++s.adds;
        break;
      }
      case 'E':
      case 'C': {
        const uint64_t ref = be64(m + exe::kRef);
        const uint32_t oi = books_.find_index(ref);
        const uint32_t shares = be32(m + exe::kShares);
        if (oi == kNil || books_.order_at(oi).locate != loc) {
          p = Encoder::raw(p, w.s, ts, m, len);
          books_.reduce(ref, shares, true);
          break;
        }
        const Order& o = books_.order_at(oi);
        uint32_t px = o.price;
        bool printable = true;
        if (type == 'E') {
          p = Encoder::exec(p, w.s, ts, o.k, shares, be64(m + exe::kMatch));
        } else {
          px = be32(m + exe::kPrice);
          printable = m[exe::kPrintable] == 'Y';
          p = Encoder::exec_px(p, w.s, ts, o.k, shares, be64(m + exe::kMatch), printable, px);
        }
        const uint32_t done = shares < o.shares ? shares : o.shares;
        books_.reduce(ref, shares, true);
        ++s.executions;
        if (printable) trade(s, px, done);
        break;
      }
      case 'X':
      case 'D': {
        const uint64_t ref = be64(m + cxl::kRef);
        const uint32_t oi = books_.find_index(ref);
        if (oi == kNil || books_.order_at(oi).locate != loc) {
          p = Encoder::raw(p, w.s, ts, m, len);
          if (type == 'X') books_.reduce(ref, be32(m + cxl::kShares), false); else books_.erase(ref);
          break;
        }
        if (type == 'X') {
          p = Encoder::cancel(p, w.s, ts, books_.order_at(oi).k, be32(m + cxl::kShares));
          books_.reduce(ref, be32(m + cxl::kShares), false);
          ++s.cancels;
        } else {
          p = Encoder::del(p, w.s, ts, books_.order_at(oi).k);
          books_.erase(ref);
          ++s.deletes;
        }
        break;
      }
      case 'U': {
        const uint64_t old_ref = be64(m + rep::kOld);
        const uint32_t oi = books_.find_index(old_ref);
        if (oi == kNil || books_.order_at(oi).locate != loc) {
          p = Encoder::raw(p, w.s, ts, m, len);
          books_.replace(old_ref, be64(m + rep::kNew), be32(m + rep::kShares), be32(m + rep::kPrice));
          break;
        }
        const uint32_t k_new = w.s.k;
        p = Encoder::replace(p, w.s, ts, books_.order_at(oi).k, be64(m + rep::kNew), be32(m + rep::kShares),
                             be32(m + rep::kPrice));
        books_.replace(old_ref, be64(m + rep::kNew), be32(m + rep::kShares), be32(m + rep::kPrice), nullptr, k_new);
        ++s.replaces;
        break;
      }
      case 'P': {
        const uint32_t shares = be32(m + trd::kShares), px = be32(m + trd::kPrice);
        p = Encoder::trade(p, w.s, ts, m[trd::kSide] == 'S', shares, px, be64(m + trd::kMatch), be64(m + trd::kRef));
        trade(s, px, shares);
        break;
      }
      case 'Q': {
        const uint64_t shares = be64(m + crs::kShares);
        const uint32_t px = be32(m + crs::kPrice);
        p = Encoder::cross(p, w.s, ts, shares, px, be64(m + crs::kMatch), m[crs::kType]);
        if (shares) trade(s, px, shares);
        break;
      }
      case 'B':
        p = Encoder::broken(p, w.s, ts, be64(m + brk::kMatch));
        break;
      default:
        p = Encoder::raw(p, w.s, ts, m, len);
        break;
    }
    w.used += uint32_t(p - start);
    w.h.count += 1;
    w.h.last_ts = ts;
    w.records += 1;
    s.records = w.records;
    const Books::StockBook* b = books_.stock(loc);
    if (b && b->live > s.peak_live) s.peak_live = b->live;
  }

  static void trade(StockStats& s, uint32_t px, uint64_t shares) {
    ++s.trades;
    s.volume += shares;
    s.notional += double(px) * kPriceScale * double(shares);
    if (!s.open_px) s.open_px = px;
    s.last_px = px;
    if (px > s.high_px) s.high_px = px;
    if (!s.low_px || px < s.low_px) s.low_px = px;
  }

  uint32_t shard_, shards_;
  Framer framer_;
  Books books_;
  std::vector<Writer> writers_;
  std::vector<StockStats> stats_;
  std::vector<StockInfo> info_;
  std::vector<uint8_t> out_pages_;
  std::vector<PageEntry> page_index_;
  std::vector<uint32_t> bins_1s_, bins_100ms_, bins_10ms_, minutes_;
  uint64_t type_count_[256] = {};
  uint64_t seen_ = 0, owned_ = 0, first_ts_ = 0, last_ts_ = 0;
  uint32_t page_no_ = 0, max_locate_ = 0;
  bool finished_ = false;
};

}  // namespace tickmap
