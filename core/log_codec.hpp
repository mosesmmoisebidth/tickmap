// Per-stock message log: the day re-encoded into compact, independently decodable pages.
//
// Every stock gets its own stream of records. A record is
//     [kind | flags] [varint dt] [payload]
// where dt is the nanosecond delta from the stock's previous record, prices and match
// numbers are zigzag deltas from the stock's previous ones, and order executions,
// cancels, deletes and replaces point at their order by stock-local ordinal ("the k-th add
// of this stock", stored as distance back from the newest add) instead of the 8-byte
// reference number. A typical record is 4 to 9 bytes against 19 to 40 on the wire.
//
// Records live in 4 KB pages. The 64-byte page header carries the delta bases, so a page
// decodes on its own: time-window queries read only the pages they touch.
#pragma once
#include <cstdint>
#include <cstring>

namespace tickmap {

constexpr uint32_t kPageSize = 4096;
constexpr uint32_t kPageHeader = 64;
constexpr uint32_t kPagePayload = kPageSize - kPageHeader;
constexpr uint32_t kMaxRecord = 64;  // largest encoded record (a raw NOII: 1 + 10 + 1 + 40)
constexpr uint32_t kPageMagic = 0x31504D54;  // "TMP1"

enum Kind : uint8_t {
  kAdd = 0,       // A/F   flags: sell, mpid
  kExec = 1,      // E
  kExecPx = 2,    // C     flags: printable
  kCancel = 3,    // X
  kDelete = 4,    // D
  kReplace = 5,   // U
  kTrade = 6,     // P     flags: sell
  kCross = 7,     // Q
  kBroken = 8,    // B
  kRaw = 9,       // anything else, or a book message whose order is unknown: original bytes
  kKinds = 10,
};
constexpr uint8_t kFlagSell = 0x20, kFlagMpid = 0x40, kFlagPrintable = 0x20;
constexpr uint8_t kKindMask = 0x1F;

#pragma pack(push, 1)
struct PageHeader {
  uint32_t magic;
  uint16_t locate;
  uint16_t count;       // records in this page
  uint32_t first_rec;   // stock-local index of the first record
  uint32_t k_start;     // stock-local add counter when the page starts
  uint64_t first_ts;    // timestamp delta base (= ts of the record before the first one)
  uint64_t last_ts;     // timestamp of the last record
  uint64_t last_ref;    // order reference delta base
  uint64_t last_match;  // match number delta base
  uint32_t last_price;  // price delta base
  uint32_t used;        // payload bytes used
  uint64_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(PageHeader) == kPageHeader, "page header is 64 bytes");

inline uint8_t* put_varint(uint8_t* p, uint64_t v) {
  while (v >= 0x80) { *p++ = uint8_t(v) | 0x80; v >>= 7; }
  *p++ = uint8_t(v);
  return p;
}
inline const uint8_t* get_varint(const uint8_t* p, uint64_t& v) {
  uint64_t r = 0;
  int s = 0;
  for (;;) {
    const uint8_t b = *p++;
    r |= uint64_t(b & 0x7F) << s;
    if (b < 0x80) break;
    s += 7;
  }
  v = r;
  return p;
}
inline uint64_t zigzag(int64_t v) { return (uint64_t(v) << 1) ^ uint64_t(v >> 63); }
inline int64_t unzigzag(uint64_t v) { return int64_t(v >> 1) ^ -int64_t(v & 1); }

// Delta state shared by the encoder and decoder of one stock stream.
struct DeltaState {
  uint64_t ts = 0, ref = 0, match = 0;
  uint32_t price = 0;
  uint32_t k = 0;  // number of adds so far (the next add gets ordinal k)
};

// One decoded record. `back` resolves to the target order's ordinal: k_target = k - back.
struct Record {
  uint8_t kind, flags;
  uint8_t raw_type, raw_len;
  uint32_t shares, price;
  uint32_t mpid;
  uint32_t target_k;  // E/C/X/D/U: ordinal of the order acted on
  uint32_t new_k;     // A/U: ordinal given to the new order
  uint64_t ts;
  uint64_t ref;       // A/U: reference of the new order; P: order reference field
  uint64_t match;     // E/C/P/Q/B
  uint64_t cross_shares;
  uint8_t cross_type;
  uint8_t raw[48];    // kRaw: type byte + message body after the 11-byte header
};

// ---- encoding (one record into `p`, returns the new end) ----
struct Encoder {
  static uint8_t* head(uint8_t* p, DeltaState& s, uint8_t kind_flags, uint64_t ts) {
    *p++ = kind_flags;
    p = put_varint(p, zigzag(int64_t(ts - s.ts)));
    s.ts = ts;
    return p;
  }
  static uint8_t* price(uint8_t* p, DeltaState& s, uint32_t px) {
    p = put_varint(p, zigzag(int64_t(px) - int64_t(s.price)));
    s.price = px;
    return p;
  }
  static uint8_t* match(uint8_t* p, DeltaState& s, uint64_t m) {
    p = put_varint(p, zigzag(int64_t(m - s.match)));
    s.match = m;
    return p;
  }
  static uint8_t* ref(uint8_t* p, DeltaState& s, uint64_t r) {
    p = put_varint(p, zigzag(int64_t(r - s.ref)));
    s.ref = r;
    return p;
  }
  static uint8_t* add(uint8_t* p, DeltaState& s, uint64_t ts, uint64_t r, bool sell, uint32_t shares, uint32_t px,
                      uint32_t mpid) {
    p = head(p, s, uint8_t(kAdd | (sell ? kFlagSell : 0) | (mpid ? kFlagMpid : 0)), ts);
    p = ref(p, s, r);
    p = put_varint(p, shares);
    p = price(p, s, px);
    if (mpid) { std::memcpy(p, &mpid, 4); p += 4; }
    s.k += 1;
    return p;
  }
  static uint8_t* exec(uint8_t* p, DeltaState& s, uint64_t ts, uint32_t target_k, uint32_t shares, uint64_t m) {
    p = head(p, s, kExec, ts);
    p = put_varint(p, s.k - target_k);
    p = put_varint(p, shares);
    return match(p, s, m);
  }
  static uint8_t* exec_px(uint8_t* p, DeltaState& s, uint64_t ts, uint32_t target_k, uint32_t shares, uint64_t m,
                          bool printable, uint32_t px) {
    p = head(p, s, uint8_t(kExecPx | (printable ? kFlagPrintable : 0)), ts);
    p = put_varint(p, s.k - target_k);
    p = put_varint(p, shares);
    p = match(p, s, m);
    return price(p, s, px);
  }
  static uint8_t* cancel(uint8_t* p, DeltaState& s, uint64_t ts, uint32_t target_k, uint32_t shares) {
    p = head(p, s, kCancel, ts);
    p = put_varint(p, s.k - target_k);
    return put_varint(p, shares);
  }
  static uint8_t* del(uint8_t* p, DeltaState& s, uint64_t ts, uint32_t target_k) {
    p = head(p, s, kDelete, ts);
    return put_varint(p, s.k - target_k);
  }
  static uint8_t* replace(uint8_t* p, DeltaState& s, uint64_t ts, uint32_t target_k, uint64_t new_ref, uint32_t shares,
                          uint32_t px) {
    p = head(p, s, kReplace, ts);
    p = put_varint(p, s.k - target_k);
    p = ref(p, s, new_ref);
    p = put_varint(p, shares);
    p = price(p, s, px);
    s.k += 1;
    return p;
  }
  static uint8_t* trade(uint8_t* p, DeltaState& s, uint64_t ts, bool sell, uint32_t shares, uint32_t px, uint64_t m,
                        uint64_t order_ref) {
    p = head(p, s, uint8_t(kTrade | (sell ? kFlagSell : 0)), ts);
    p = put_varint(p, shares);
    p = price(p, s, px);
    p = match(p, s, m);
    return put_varint(p, order_ref);
  }
  static uint8_t* cross(uint8_t* p, DeltaState& s, uint64_t ts, uint64_t shares, uint32_t px, uint64_t m,
                        uint8_t cross_type) {
    p = head(p, s, kCross, ts);
    p = put_varint(p, shares);
    p = price(p, s, px);
    p = match(p, s, m);
    *p++ = cross_type;
    return p;
  }
  static uint8_t* broken(uint8_t* p, DeltaState& s, uint64_t ts, uint64_t m) {
    p = head(p, s, kBroken, ts);
    return match(p, s, m);
  }
  // msg/len: the original message; keeps the type byte and everything after the header.
  static uint8_t* raw(uint8_t* p, DeltaState& s, uint64_t ts, const uint8_t* msg, uint16_t len) {
    p = head(p, s, kRaw, ts);
    const uint8_t body = uint8_t(len > 11 ? len - 11 : 0);
    *p++ = uint8_t(body + 1);
    *p++ = msg[0];
    std::memcpy(p, msg + 11, body);
    return p + body;
  }
};

// Decodes the record at p into r (advancing the delta state). Returns the new position.
inline const uint8_t* decode_record(const uint8_t* p, DeltaState& s, Record& r) {
  uint64_t v;
  const uint8_t kf = *p++;
  r.kind = kf & kKindMask;
  r.flags = kf & ~kKindMask;
  p = get_varint(p, v);
  s.ts += uint64_t(unzigzag(v));
  r.ts = s.ts;
  auto price = [&] { p = get_varint(p, v); s.price = uint32_t(int64_t(s.price) + unzigzag(v)); return s.price; };
  auto match = [&] { p = get_varint(p, v); s.match += uint64_t(unzigzag(v)); return s.match; };
  auto ref = [&] { p = get_varint(p, v); s.ref += uint64_t(unzigzag(v)); return s.ref; };
  auto back = [&] { p = get_varint(p, v); return uint32_t(s.k - uint32_t(v)); };
  switch (r.kind) {
    case kAdd:
      r.ref = ref();
      p = get_varint(p, v); r.shares = uint32_t(v);
      r.price = price();
      r.mpid = 0;
      if (r.flags & kFlagMpid) { std::memcpy(&r.mpid, p, 4); p += 4; }
      r.new_k = s.k++;
      break;
    case kExec:
      r.target_k = back();
      p = get_varint(p, v); r.shares = uint32_t(v);
      r.match = match();
      break;
    case kExecPx:
      r.target_k = back();
      p = get_varint(p, v); r.shares = uint32_t(v);
      r.match = match();
      r.price = price();
      break;
    case kCancel:
      r.target_k = back();
      p = get_varint(p, v); r.shares = uint32_t(v);
      break;
    case kDelete:
      r.target_k = back();
      break;
    case kReplace:
      r.target_k = back();
      r.ref = ref();
      p = get_varint(p, v); r.shares = uint32_t(v);
      r.price = price();
      r.new_k = s.k++;
      break;
    case kTrade:
      p = get_varint(p, v); r.shares = uint32_t(v);
      r.price = price();
      r.match = match();
      p = get_varint(p, v); r.ref = v;
      break;
    case kCross:
      p = get_varint(p, v); r.cross_shares = v;
      r.price = price();
      r.match = match();
      r.cross_type = *p++;
      break;
    case kBroken:
      r.match = match();
      break;
    default: {  // kRaw
      r.raw_len = *p++;
      r.raw_type = p[0];
      std::memcpy(r.raw, p, r.raw_len);
      p += r.raw_len;
      break;
    }
  }
  return p;
}

inline DeltaState page_state(const PageHeader& h) {
  DeltaState s;
  s.ts = h.first_ts;
  s.ref = h.last_ref;
  s.match = h.last_match;
  s.price = h.last_price;
  s.k = h.k_start;
  return s;
}

}  // namespace tickmap
