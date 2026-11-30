// Limit order books for every stock of the day, rebuilt order by order.
//
// Layout (all flat arrays, no per-message allocation once warm):
//   * RefMap: open-addressing hash, order reference number -> order pool index.
//   * Order pool: price, remaining shares, side, level handle and FIFO links.
//   * Level pool: aggregate shares, order count and the FIFO head/tail of each price level.
//   * Per stock, two sorted vectors of level handles, best price at the back. Ask keys are
//     stored bit-inverted so both sides share one ascending order and one scan-from-back
//     loop. Activity clusters at the touch, so the scan usually stops after a few steps.
//
// Fault handling (mirrors itch-book so best bid/offer can be diffed message for message):
// unknown references are counted and ignored, a duplicate add replaces the stale order,
// executes and cancels larger than the remaining size clamp to it, zero-share and
// zero-price adds are rejected.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace tickmap {

constexpr uint32_t kNil = 0xFFFFFFFFu;

struct Order {
  uint64_t ref;
  uint32_t price;
  uint32_t shares;
  uint32_t level;
  uint32_t prev, next;  // FIFO chain inside the level (order pool indices)
  uint32_t k;           // stock-local ordinal of the add (used by the log codec)
  uint32_t mpid;        // attribution of 'F' adds (4 ASCII bytes), 0 otherwise
  uint16_t locate;
  uint8_t side;  // 'B' or 'S'
};

struct Level {
  uint32_t price;
  uint32_t count;
  uint64_t shares;
  uint32_t head, tail;
};

struct Top {
  uint32_t bid_px = 0, ask_px = 0;  // 0 = empty side
  uint64_t bid_sz = 0, ask_sz = 0;
  uint32_t bid_ct = 0, ask_ct = 0;
  bool same_quote(const Top& o) const {
    return bid_px == o.bid_px && bid_sz == o.bid_sz && ask_px == o.ask_px && ask_sz == o.ask_sz;
  }
};

// u64 -> u32 hash map, linear probing, backward-shift deletion (no tombstones, so the
// delete-heavy ITCH workload never degrades it). Key 0 marks an empty slot.
class RefMap {
 public:
  explicit RefMap(int bits = 16) { alloc(bits); }

  uint32_t find(uint64_t key) const {
    for (size_t i = slot(key);; i = (i + 1) & mask_) {
      if (keys_[i] == key) return vals_[i];
      if (keys_[i] == 0) return kNil;
    }
  }
  // Inserts or overwrites.
  void put(uint64_t key, uint32_t val) {
    if ((size_ + 1) * 2 > keys_.size()) grow();
    for (size_t i = slot(key);; i = (i + 1) & mask_) {
      if (keys_[i] == key) { vals_[i] = val; return; }
      if (keys_[i] == 0) { keys_[i] = key; vals_[i] = val; ++size_; return; }
    }
  }
  bool erase(uint64_t key) {
    size_t i = slot(key);
    for (;; i = (i + 1) & mask_) {
      if (keys_[i] == key) break;
      if (keys_[i] == 0) return false;
    }
    for (size_t j = i;;) {  // shift the following cluster back over the hole
      j = (j + 1) & mask_;
      if (keys_[j] == 0) break;
      const size_t home = slot(keys_[j]);
      const bool stays = (i <= j) ? (i < home && home <= j) : (i < home || home <= j);
      if (!stays) { keys_[i] = keys_[j]; vals_[i] = vals_[j]; i = j; }
    }
    keys_[i] = 0;
    --size_;
    return true;
  }
  size_t size() const { return size_; }
  size_t capacity() const { return keys_.size(); }
  void clear() { std::fill(keys_.begin(), keys_.end(), 0); size_ = 0; }

 private:
  size_t slot(uint64_t key) const { return size_t((key * 0x9E3779B97F4A7C15ull) >> shift_); }
  void alloc(int bits) {
    keys_.assign(size_t(1) << bits, 0);
    vals_.assign(size_t(1) << bits, 0);
    mask_ = (size_t(1) << bits) - 1;
    shift_ = 64 - bits;
    bits_ = bits;
  }
  void grow() {
    std::vector<uint64_t> k = std::move(keys_);
    std::vector<uint32_t> v = std::move(vals_);
    alloc(bits_ + 1);
    size_ = 0;
    for (size_t i = 0; i < k.size(); ++i)
      if (k[i]) put(k[i], v[i]);
  }
  std::vector<uint64_t> keys_;
  std::vector<uint32_t> vals_;
  size_t mask_ = 0, size_ = 0;
  int shift_ = 48, bits_ = 16;
};

// Order reference -> order pool index, built for how ITCH assigns references: they grow
// almost monotonically through the day and most orders die within milliseconds. Recent
// references live in a direct-mapped ring indexed by (ref & mask), so consecutive orders
// sit in consecutive slots and stay in cache. When the window slides past an order that is
// still alive, it moves to a small hash map. Lookups are one array read for >95% of
// messages, against a cache miss per message for a hash over the whole live set.
class OrderIndex {
 public:
  explicit OrderIndex(int ring_bits = 22)
      : ring_(size_t(1) << ring_bits, kNil), mask_((uint64_t(1) << ring_bits) - 1), window_(uint64_t(1) << ring_bits) {}

  uint32_t find(uint64_t ref) const {
    if (in_window(ref)) return ring_[ref & mask_];
    return overflow_.find(ref);
  }
  void put(uint64_t ref, uint32_t val) {
    if (ref > hi_) advance(ref);
    if (in_window(ref)) {
      uint32_t& slot = ring_[ref & mask_];
      if (slot == kNil) ++size_;
      slot = val;
    } else {
      const size_t before = overflow_.size();
      overflow_.put(ref, val);
      size_ += overflow_.size() - before;
    }
  }
  bool erase(uint64_t ref) {
    if (in_window(ref)) {
      uint32_t& slot = ring_[ref & mask_];
      if (slot == kNil) return false;
      slot = kNil;
      --size_;
      return true;
    }
    if (!overflow_.erase(ref)) return false;
    --size_;
    return true;
  }
  size_t size() const { return size_; }
  size_t overflow_size() const { return overflow_.size(); }
  // Prefetch hints for batched application (see apply_batch): never change state.
  void prefetch(uint64_t ref) const { __builtin_prefetch(&ring_[ref & mask_]); }
  uint32_t peek(uint64_t ref) const { return in_window(ref) ? ring_[ref & mask_] : kNil; }
  void clear() { std::fill(ring_.begin(), ring_.end(), kNil); overflow_.clear(); hi_ = 0; size_ = 0; }

 private:
  bool in_window(uint64_t ref) const { return ref <= hi_ && ref + window_ > hi_; }
  // Slides the window up to `new_hi`, moving still-live orders that fall out to the overflow map.
  void advance(uint64_t new_hi) {
    if (new_hi - hi_ >= window_) {
      for (uint64_t i = 0; i <= mask_; ++i) {
        if (ring_[i] == kNil) continue;
        const uint64_t ref = hi_ - ((hi_ - i) & mask_);  // the window ref that maps to slot i
        overflow_.put(ref, ring_[i]);
        ring_[i] = kNil;
      }
    } else {
      for (uint64_t r = hi_ + 1; r <= new_hi; ++r) {
        uint32_t& slot = ring_[r & mask_];
        if (slot != kNil) { overflow_.put(r - window_, slot); slot = kNil; }
      }
    }
    hi_ = new_hi;
  }

  std::vector<uint32_t> ring_;
  uint64_t mask_, window_;
  uint64_t hi_ = 0;
  size_t size_ = 0;
  RefMap overflow_{14};
};

struct BookStats {
  uint64_t adds = 0, executes = 0, cancels = 0, deletes = 0, replaces = 0;
  uint64_t unknown_ref = 0, duplicate_add = 0, clamped = 0, rejected = 0;
};

class Books {
 public:
  struct LevelRef {
    uint32_t key;     // price for bids, ~price for asks: ascending order, best level at the back
    uint32_t handle;  // index into the level pool
  };
  struct StockBook {
    std::vector<LevelRef> bid, ask;  // contiguous keys, so the touch scan never chases pointers
    uint32_t live = 0;               // resting orders
    Top last;                        // last reported top of book
  };

  explicit Books(int ring_bits = 22) : refs_(ring_bits) {}

  void reserve_stocks(size_t n) { if (books_.size() < n) books_.resize(n); }
  StockBook& book(uint16_t locate) {
    if (locate >= books_.size()) books_.resize(size_t(locate) + 1);
    return books_[locate];
  }
  const Order* order(uint64_t ref) const {
    const uint32_t i = refs_.find(ref);
    return i == kNil ? nullptr : &orders_[i];
  }
  const Order& order_at(uint32_t i) const { return orders_[i]; }
  const Level& level(uint32_t h) const { return levels_[h]; }
  uint32_t find_index(uint64_t ref) const { return refs_.find(ref); }

  // ---- book events; each returns true if the book changed ----
  bool add(uint16_t locate, uint64_t ref, uint8_t side, uint32_t shares, uint32_t price, uint32_t mpid = 0,
           uint32_t k = 0) {
    if (shares == 0 || price == 0) { ++stats.rejected; return false; }
    const uint32_t existing = refs_.find(ref);
    if (existing != kNil) { ++stats.duplicate_add; remove(existing); }
    const uint32_t oi = alloc_order();
    Order& o = orders_[oi];
    o.ref = ref; o.price = price; o.shares = shares; o.side = side; o.locate = locate;
    o.mpid = mpid; o.k = k; o.next = kNil;
    StockBook& b = book(locate);
    const uint32_t lh = find_or_insert_level(side == 'B' ? b.bid : b.ask, key(side, price), price);
    Level& l = levels_[lh];
    o.level = lh;
    o.prev = l.tail;
    if (l.tail != kNil) orders_[l.tail].next = oi; else l.head = oi;
    l.tail = oi;
    l.count += 1;
    l.shares += shares;
    b.live += 1;
    refs_.put(ref, oi);
    ++stats.adds;
    return true;
  }

  // Removes up to `shares` from an order (execute or partial cancel). Returns the order's
  // locate in *locate_out, or false if the reference is unknown.
  bool reduce(uint64_t ref, uint32_t shares, bool is_exec, uint16_t* locate_out = nullptr) {
    const uint32_t oi = refs_.find(ref);
    if (oi == kNil) { ++stats.unknown_ref; return false; }
    Order& o = orders_[oi];
    if (locate_out) *locate_out = o.locate;
    if (is_exec) ++stats.executes; else ++stats.cancels;
    if (shares >= o.shares) {
      if (shares > o.shares) ++stats.clamped;
      remove(oi);
      return true;
    }
    o.shares -= shares;
    levels_[o.level].shares -= shares;
    return true;
  }

  bool erase(uint64_t ref, uint16_t* locate_out = nullptr) {
    const uint32_t oi = refs_.find(ref);
    if (oi == kNil) { ++stats.unknown_ref; return false; }
    if (locate_out) *locate_out = orders_[oi].locate;
    ++stats.deletes;
    remove(oi);
    return true;
  }

  // Order replace: the old order leaves the book, the new one joins the back of its level.
  bool replace(uint64_t old_ref, uint64_t new_ref, uint32_t shares, uint32_t price, uint16_t* locate_out = nullptr,
               uint32_t k = 0) {
    const uint32_t oi = refs_.find(old_ref);
    if (oi == kNil) { ++stats.unknown_ref; return false; }
    if (shares == 0 || price == 0) { ++stats.rejected; return false; }
    const Order old = orders_[oi];
    if (locate_out) *locate_out = old.locate;
    remove(oi);
    ++stats.replaces;
    --stats.adds;  // add() below counts it; a replace is not a new add
    add(old.locate, new_ref, old.side, shares, price, old.mpid, k);
    return true;
  }

  Top top(uint16_t locate) const {
    Top t;
    if (locate >= books_.size()) return t;
    const StockBook& b = books_[locate];
    if (!b.bid.empty()) { const Level& l = levels_[b.bid.back().handle]; t.bid_px = l.price; t.bid_sz = l.shares; t.bid_ct = l.count; }
    if (!b.ask.empty()) { const Level& l = levels_[b.ask.back().handle]; t.ask_px = l.price; t.ask_sz = l.shares; t.ask_ct = l.count; }
    return t;
  }

  // If the top of book of `locate` moved (price or size) since the last report, stores it
  // and returns true.
  bool top_changed(uint16_t locate, Top* out) {
    StockBook& b = book(locate);
    const Top t = top(locate);
    if (t.same_quote(b.last)) return false;
    b.last = t;
    if (out) *out = t;
    return true;
  }

  size_t live_orders() const { return refs_.size(); }

  // Stage 1 of a prefetched batch: the order-index slot and the stock's book.
  void prefetch_index(uint64_t ref, uint16_t locate) const {
    refs_.prefetch(ref);
    if (locate < books_.size()) __builtin_prefetch(&books_[locate]);
  }
  // Stage 2: the order record and its price level (the index slot is in cache by now).
  void prefetch_order(uint64_t ref) const {
    const uint32_t oi = refs_.peek(ref);
    if (oi < orders_.size()) {
      __builtin_prefetch(&orders_[oi]);
      const uint32_t lv = orders_[oi].level;
      if (lv < levels_.size()) __builtin_prefetch(&levels_[lv]);
    }
  }
  size_t stocks() const { return books_.size(); }
  const StockBook* stock(uint16_t locate) const { return locate < books_.size() ? &books_[locate] : nullptr; }

  void clear() {
    books_.clear(); orders_.clear(); levels_.clear(); free_orders_.clear(); free_levels_.clear(); refs_.clear();
    stats = BookStats{};
  }

  BookStats stats;

 private:
  static uint32_t key(uint8_t side, uint32_t price) { return side == 'B' ? price : ~price; }

  uint32_t alloc_order() {
    if (!free_orders_.empty()) { const uint32_t i = free_orders_.back(); free_orders_.pop_back(); return i; }
    orders_.emplace_back();
    return uint32_t(orders_.size() - 1);
  }
  uint32_t alloc_level(uint32_t price) {
    uint32_t h;
    if (!free_levels_.empty()) { h = free_levels_.back(); free_levels_.pop_back(); }
    else { levels_.emplace_back(); h = uint32_t(levels_.size() - 1); }
    levels_[h] = Level{price, 0, 0, kNil, kNil};
    return h;
  }

  // Position of the first level whose key is >= k: a short scan from the touch (where almost
  // all activity is), then binary search for deep prices.
  static size_t lower_pos(const std::vector<LevelRef>& v, uint32_t k) {
    size_t i = v.size();
    for (int steps = 0; i > 0 && steps < 8; ++steps) {
      if (v[i - 1].key < k) return i;
      --i;
    }
    size_t lo = 0, hi = i;
    while (lo < hi) {
      const size_t mid = (lo + hi) >> 1;
      if (v[mid].key < k) lo = mid + 1; else hi = mid;
    }
    return lo;
  }

  uint32_t find_or_insert_level(std::vector<LevelRef>& side_v, uint32_t k, uint32_t price) {
    const size_t i = lower_pos(side_v, k);
    if (i < side_v.size() && side_v[i].key == k) return side_v[i].handle;
    const uint32_t h = alloc_level(price);
    side_v.insert(side_v.begin() + std::ptrdiff_t(i), LevelRef{k, h});
    return h;
  }

  void remove(uint32_t oi) {
    Order& o = orders_[oi];
    Level& l = levels_[o.level];
    if (o.prev != kNil) orders_[o.prev].next = o.next; else l.head = o.next;
    if (o.next != kNil) orders_[o.next].prev = o.prev; else l.tail = o.prev;
    l.count -= 1;
    l.shares -= o.shares;
    StockBook& b = books_[o.locate];
    b.live -= 1;
    if (l.count == 0) {
      std::vector<LevelRef>& side_v = o.side == 'B' ? b.bid : b.ask;
      const size_t i = lower_pos(side_v, key(o.side, o.price));
      side_v.erase(side_v.begin() + std::ptrdiff_t(i));
      free_levels_.push_back(o.level);
    }
    refs_.erase(o.ref);
    free_orders_.push_back(oi);
  }

  OrderIndex refs_;
  std::vector<Order> orders_;
  std::vector<Level> levels_;
  std::vector<uint32_t> free_orders_, free_levels_;
  std::vector<StockBook> books_;
};

}  // namespace tickmap
