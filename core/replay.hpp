// Single-stock replay: decodes a stock's log pages, rebuilds its book record by record and
// keeps keyframes so the book at any record (any nanosecond) is one restore plus at most
// kKeyframeEvery records away. This is the "jump to any moment" path of the viewer.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "book.hpp"
#include "itch.hpp"
#include "log_codec.hpp"

namespace tickmap {

constexpr uint32_t kKeyframeEvery = 4096;
// One stock holds a few thousand live orders at most: a 4 KB ring plus the overflow map is
// plenty, and building a book per seek must not touch megabytes.
constexpr int kReplayRingBits = 10;

#pragma pack(push, 1)
struct BookLevelOut {  // serialized by Replay::seek
  uint32_t price;
  uint32_t count;
  uint64_t shares;
  uint32_t first_order;  // index into the orders array
  uint32_t orders_out;   // orders serialized for this level (capped)
};
struct BookOrderOut {
  uint64_t ref;
  uint64_t add_ts;  // when the order joined the book (its add or replace record)
  uint32_t shares;
  uint32_t mpid;
  uint32_t add_rec;
};
struct RecordOut {  // decoded record for the message inspector
  uint64_t ts;
  uint64_t ref;         // order acted on (resolved) or the new order's reference
  uint64_t new_ref;     // U: the new reference
  uint64_t match;
  uint64_t cross_shares;
  uint32_t shares, price;
  uint32_t mpid;
  uint32_t order_shares_before;  // E/C/X/D/U: the order's size before this message
  uint32_t order_price;          // E/C/X/D/U: the order's price
  uint32_t index;
  uint8_t kind, flags, side, cross_type;
  uint8_t raw_type, raw_len;
  uint8_t raw[48];
  uint8_t pad[2];
};
#pragma pack(pop)

class Replay {
 public:
  // pages: this stock's pages concatenated in stream order. Returns the record count.
  size_t load(const uint8_t* pages, size_t n_pages) {
    pages_.assign(pages, pages + n_pages * kPageSize);
    n_pages_ = n_pages;
    clear_outputs();
    Books books(kReplayRingBits);
    Cursor c;
    for (size_t p = 0; p < n_pages_; ++p) {
      const PageHeader& h = header(p);
      if (h.magic != kPageMagic) break;
      if (p == 0) locate_ = h.locate;
      c.page = p;
      c.off = 0;
      c.s = page_state(h);
      for (uint32_t i = 0; i < h.count; ++i) {
        c.in_page = i;
        if (n_ % kKeyframeEvery == 0) keyframe(books, c);
        Record r;
        const uint8_t* base = pages_.data() + p * kPageSize + kPageHeader;
        const uint8_t* q = decode_record(base + c.off, c.s, r);
        c.off = uint32_t(q - base);
        uint32_t px = r.price;
        apply(books, r, n_, &px);
        rec_ts_.push_back(r.ts);
        rec_kind_.push_back(uint8_t(r.kind | r.flags));
        rec_price_.push_back(px);
        rec_shares_.push_back(r.kind == kCross ? uint32_t(std::min<uint64_t>(r.cross_shares, 0xFFFFFFFFu)) : r.shares);
        const Top t = books.top(0);
        if (!t.same_quote(last_top_)) {
          bbo_rec_.push_back(uint32_t(n_));
          bbo_bid_px_.push_back(t.bid_px);
          bbo_ask_px_.push_back(t.ask_px);
          bbo_bid_sz_.push_back(uint32_t(std::min<uint64_t>(t.bid_sz, 0xFFFFFFFFu)));
          bbo_ask_sz_.push_back(uint32_t(std::min<uint64_t>(t.ask_sz, 0xFFFFFFFFu)));
          last_top_ = t;
        }
        ++n_;
      }
    }
    stats_ = books.stats;
    return n_;
  }

  size_t records() const { return n_; }
  uint16_t locate() const { return locate_; }

  // First record with ts >= t (records() if none).
  size_t lower_bound_ts(uint64_t t) const {
    return size_t(std::lower_bound(rec_ts_.begin(), rec_ts_.end(), t) - rec_ts_.begin());
  }

  // Book state after record `index` (index < 0: before the first record). Serializes up to
  // max_levels per side and max_orders per level into levels()/orders().
  void seek(int64_t index, uint32_t max_levels = 64, uint32_t max_orders = 400) {
    if (index >= int64_t(n_)) index = int64_t(n_) - 1;  // a request for a previously loaded, longer stock
    Books books(kReplayRingBits);
    Cursor c;
    const size_t target = index < 0 ? 0 : size_t(index) + 1;  // records to apply
    if (target > 0) {
      const size_t kf = (target - 1) / kKeyframeEvery;
      restore(books, kf, c);
      size_t rec = kf * kKeyframeEvery;
      Record r;
      while (rec < target) {
        next(c, r);
        uint32_t px;
        apply(books, r, rec, &px);
        ++rec;
      }
    }
    serialize(books, max_levels, max_orders);
    seek_index_ = index;
  }

  // Decodes record `index` and resolves the order it acts on.
  RecordOut record(size_t index) {
    RecordOut o{};
    if (index >= n_) return o;
    Books books(kReplayRingBits);
    Cursor c;
    const size_t kf = index / kKeyframeEvery;
    restore(books, kf, c);
    Record r;
    size_t rec = kf * kKeyframeEvery;
    for (;; ++rec) {
      next(c, r);
      if (rec == index) break;
      uint32_t px;
      apply(books, r, rec, &px);
    }
    o.ts = r.ts; o.kind = r.kind; o.flags = r.flags; o.index = uint32_t(index);
    o.shares = r.shares; o.price = r.price; o.match = r.match; o.mpid = r.mpid;
    o.cross_shares = r.cross_shares; o.cross_type = r.cross_type;
    o.raw_type = r.raw_type; o.raw_len = r.raw_len;
    std::memcpy(o.raw, r.raw, sizeof(o.raw));
    if (r.kind == kAdd) { o.ref = r.ref; o.side = (r.flags & kFlagSell) ? 'S' : 'B'; }
    if (r.kind == kTrade) { o.ref = r.ref; o.side = (r.flags & kFlagSell) ? 'S' : 'B'; }
    if (r.kind >= kExec && r.kind <= kReplace && r.target_k < ref_of_k_.size()) {
      o.ref = ref_of_k_[r.target_k];
      if (const Order* ord = books.order(o.ref)) {
        o.order_shares_before = ord->shares;
        o.order_price = ord->price;
        o.side = ord->side;
        o.mpid = ord->mpid;
      }
      if (r.kind == kReplace) o.new_ref = r.ref;
    }
    return o;
  }

  // ---- outputs ----
  const std::vector<uint64_t>& rec_ts() const { return rec_ts_; }
  const std::vector<uint8_t>& rec_kind() const { return rec_kind_; }
  const std::vector<uint32_t>& rec_price() const { return rec_price_; }
  const std::vector<uint32_t>& rec_shares() const { return rec_shares_; }
  const std::vector<uint32_t>& bbo_rec() const { return bbo_rec_; }
  const std::vector<uint32_t>& bbo_bid_px() const { return bbo_bid_px_; }
  const std::vector<uint32_t>& bbo_ask_px() const { return bbo_ask_px_; }
  const std::vector<uint32_t>& bbo_bid_sz() const { return bbo_bid_sz_; }
  const std::vector<uint32_t>& bbo_ask_sz() const { return bbo_ask_sz_; }
  const std::vector<BookLevelOut>& levels() const { return levels_out_; }
  const std::vector<BookOrderOut>& orders() const { return orders_out_; }
  uint32_t bid_levels() const { return bid_levels_; }   // levels()[0, bid_levels) are bids, best first
  uint32_t ask_levels() const { return ask_levels_; }   // then asks, best first
  uint32_t live_orders() const { return live_; }
  const BookStats& stats() const { return stats_; }

 private:
  struct Cursor {
    size_t page = 0;
    uint32_t off = 0;     // payload offset of the next record
    uint32_t in_page = 0; // records consumed in this page
    DeltaState s;
  };
  struct Keyframe {
    Cursor c;
    uint32_t first_order;  // into kf_orders_
    uint32_t n_orders;
  };
  struct KfOrder {
    uint64_t ref;
    uint32_t price, shares, mpid, k;
    uint8_t side;
  };

  const PageHeader& header(size_t p) const { return *reinterpret_cast<const PageHeader*>(pages_.data() + p * kPageSize); }

  void clear_outputs() {
    n_ = 0;
    rec_ts_.clear(); rec_kind_.clear(); rec_price_.clear(); rec_shares_.clear();
    bbo_rec_.clear(); bbo_bid_px_.clear(); bbo_ask_px_.clear(); bbo_bid_sz_.clear(); bbo_ask_sz_.clear();
    keyframes_.clear(); kf_orders_.clear(); ref_of_k_.clear(); rec_of_k_.clear();
    last_top_ = Top{};
  }

  // Reads the next record at cursor c, moving to the next page when this one is exhausted.
  void next(Cursor& c, Record& r) {
    while (c.in_page >= header(c.page).count) {
      ++c.page;
      c.off = 0;
      c.in_page = 0;
      c.s = page_state(header(c.page));
    }
    const uint8_t* base = pages_.data() + c.page * kPageSize + kPageHeader;
    const uint8_t* q = decode_record(base + c.off, c.s, r);
    c.off = uint32_t(q - base);
    ++c.in_page;
  }

  void keyframe(const Books& books, const Cursor& c) {
    Keyframe kf;
    kf.c = c;
    kf.c.in_page = c.in_page;
    kf.first_order = uint32_t(kf_orders_.size());
    const Books::StockBook* b = books.stock(0);
    if (b) {
      for (const auto* side : {&b->bid, &b->ask}) {
        for (const auto& lr : *side) {
          for (uint32_t oi = books.level(lr.handle).head; oi != kNil; oi = books.order_at(oi).next) {
            const Order& o = books.order_at(oi);
            kf_orders_.push_back({o.ref, o.price, o.shares, o.mpid, o.k, o.side});
          }
        }
      }
    }
    kf.n_orders = uint32_t(kf_orders_.size()) - kf.first_order;
    keyframes_.push_back(kf);
  }

  void restore(Books& books, size_t kf_index, Cursor& c) {
    const Keyframe& kf = keyframes_[kf_index];
    for (uint32_t i = 0; i < kf.n_orders; ++i) {
      const KfOrder& o = kf_orders_[kf.first_order + i];
      books.add(0, o.ref, o.side, o.shares, o.price, o.mpid, o.k);
    }
    books.stats = BookStats{};
    c = kf.c;
  }

  // Applies a decoded record; *px gets the price the event happened at (for plotting).
  void apply(Books& books, const Record& r, size_t rec, uint32_t* px) {
    auto target = [&]() -> uint64_t { return r.target_k < ref_of_k_.size() ? ref_of_k_[r.target_k] : 0; };
    switch (r.kind) {
      case kAdd:
        if (r.new_k >= ref_of_k_.size()) { ref_of_k_.resize(r.new_k + 1); rec_of_k_.resize(r.new_k + 1); }
        ref_of_k_[r.new_k] = r.ref;
        rec_of_k_[r.new_k] = uint32_t(rec);
        books.add(0, r.ref, (r.flags & kFlagSell) ? 'S' : 'B', r.shares, r.price, r.mpid, r.new_k);
        break;
      case kExec:
      case kExecPx:
      case kCancel: {
        const uint64_t ref = target();
        if (const Order* o = books.order(ref)) { if (r.kind != kExecPx) *px = o->price; }
        books.reduce(ref, r.shares, r.kind != kCancel);
        break;
      }
      case kDelete: {
        const uint64_t ref = target();
        if (const Order* o = books.order(ref)) *px = o->price;
        books.erase(ref);
        break;
      }
      case kReplace:
        if (r.new_k >= ref_of_k_.size()) { ref_of_k_.resize(r.new_k + 1); rec_of_k_.resize(r.new_k + 1); }
        ref_of_k_[r.new_k] = r.ref;
        rec_of_k_[r.new_k] = uint32_t(rec);
        books.replace(target(), r.ref, r.shares, r.price, nullptr, r.new_k);
        break;
      case kRaw: {  // unknown-order book messages were stored raw: replay them the same way
        const uint8_t* b = r.raw - 10;  // so that b + wire offset addresses the body
        switch (r.raw_type) {
          case 'E': case 'C': books.reduce(be64(b + exe::kRef), be32(b + exe::kShares), true); break;
          case 'X': books.reduce(be64(b + cxl::kRef), be32(b + cxl::kShares), false); break;
          case 'D': books.erase(be64(b + del::kRef)); break;
          case 'U': books.replace(be64(b + rep::kOld), be64(b + rep::kNew), be32(b + rep::kShares), be32(b + rep::kPrice)); break;
          default: break;
        }
        break;
      }
      default:
        break;
    }
  }

  void serialize(const Books& books, uint32_t max_levels, uint32_t max_orders) {
    levels_out_.clear();
    orders_out_.clear();
    bid_levels_ = ask_levels_ = 0;
    live_ = 0;
    const Books::StockBook* b = books.stock(0);
    if (!b) return;
    live_ = b->live;
    for (int side = 0; side < 2; ++side) {
      const auto& v = side == 0 ? b->bid : b->ask;
      uint32_t emitted = 0;
      for (size_t i = v.size(); i > 0 && emitted < max_levels; --i, ++emitted) {  // best first
        const Level& l = books.level(v[i - 1].handle);
        BookLevelOut lo{l.price, l.count, l.shares, uint32_t(orders_out_.size()), 0};
        for (uint32_t oi = l.head; oi != kNil && lo.orders_out < max_orders; oi = books.order_at(oi).next) {
          const Order& o = books.order_at(oi);
          const uint32_t add_rec = o.k < rec_of_k_.size() ? rec_of_k_[o.k] : 0;
          orders_out_.push_back({o.ref, add_rec < rec_ts_.size() ? rec_ts_[add_rec] : 0, o.shares, o.mpid, add_rec});
          ++lo.orders_out;
        }
        levels_out_.push_back(lo);
      }
      (side == 0 ? bid_levels_ : ask_levels_) = emitted;
    }
  }

  std::vector<uint8_t> pages_;
  size_t n_pages_ = 0, n_ = 0;
  uint16_t locate_ = 0;
  int64_t seek_index_ = -1;
  Top last_top_;
  BookStats stats_;
  std::vector<uint64_t> rec_ts_;
  std::vector<uint8_t> rec_kind_;
  std::vector<uint32_t> rec_price_, rec_shares_;
  std::vector<uint32_t> bbo_rec_, bbo_bid_px_, bbo_ask_px_, bbo_bid_sz_, bbo_ask_sz_;
  std::vector<Keyframe> keyframes_;
  std::vector<KfOrder> kf_orders_;
  std::vector<uint64_t> ref_of_k_;
  std::vector<uint32_t> rec_of_k_;
  std::vector<BookLevelOut> levels_out_;
  std::vector<BookOrderOut> orders_out_;
  uint32_t bid_levels_ = 0, ask_levels_ = 0, live_ = 0;
};

}  // namespace tickmap
