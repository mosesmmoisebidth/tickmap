// C ABI of the core for WebAssembly (and any other FFI). Built standalone: no Emscripten
// JS runtime, the page instantiates the module itself (web/js/wasm.js).
//
// Conventions: objects are opaque pointers; bulk outputs are (pointer, byte length) pairs
// into linear memory that stay valid until the next mutating call on the same object.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "engine.hpp"
#include "gen.hpp"
#include "log_codec.hpp"
#include "pcap.hpp"
#include "replay.hpp"
#include "simd.hpp"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define API extern "C" EMSCRIPTEN_KEEPALIVE
#else
#define API extern "C"
#endif

using namespace tickmap;

namespace {
uint32_t g_len = 0;  // byte length of the last returned output
template <class T>
uint32_t out(const std::vector<T>& v) {
  g_len = uint32_t(v.size() * sizeof(T));
  return uint32_t(uintptr_t(v.data()));
}
}  // namespace

API uint32_t tm_out_len() { return g_len; }
API void* tm_alloc(uint32_t n) { return std::malloc(n); }
API void tm_dealloc(void* p) { std::free(p); }

// ---------------------------------------------------------------- ingest engine
API Engine* tm_engine_new(uint32_t shard, uint32_t shards) { return new Engine(shard, shards); }
API void tm_engine_free(Engine* e) { delete e; }
API void tm_engine_feed(Engine* e, const uint8_t* p, uint32_t n) { e->feed(p, n); }
API void tm_engine_finish(Engine* e) { e->finish(); }
API uint32_t tm_engine_pages(Engine* e) { return out(e->pages()); }
API void tm_engine_pages_clear(Engine* e) { e->pages().clear(); }

enum EngineOut : uint32_t { kOutPageIndex, kOutStockInfo, kOutStockStats, kOutBins1s, kOutBins100ms, kOutBins10ms, kOutMinutes };
API uint32_t tm_engine_out(Engine* e, uint32_t which) {
  switch (which) {
    case kOutPageIndex: return out(e->page_index());
    case kOutStockInfo: return out(e->stock_info());
    case kOutStockStats: return out(e->stock_stats());
    case kOutBins1s: return out(e->bins_1s());
    case kOutBins100ms: return out(e->bins_100ms());
    case kOutBins10ms: return out(e->bins_10ms());
    case kOutMinutes: return out(e->minutes());
    default: g_len = 0; return 0;
  }
}
API double tm_engine_type_count(Engine* e, uint32_t type) { return double(e->type_counts()[type & 0xFF]); }
API double tm_engine_stat(Engine* e, uint32_t which) {
  const BookStats& b = e->book_stats();
  switch (which) {
    case 0: return double(e->messages_seen());
    case 1: return double(e->messages_owned());
    case 2: return double(e->bytes());
    case 3: return double(e->first_ts());
    case 4: return double(e->last_ts());
    case 5: return double(e->pages_written());
    case 6: return double(e->max_locate());
    case 7: return double(e->live_orders());
    case 8: return double(b.unknown_ref);
    case 9: return double(b.duplicate_add);
    case 10: return double(b.clamped);
    case 11: return double(b.rejected);
    default: return 0;
  }
}
API uint32_t tm_sizeof(uint32_t which) {
  switch (which) {
    case 0: return sizeof(PageEntry);
    case 1: return sizeof(StockInfo);
    case 2: return sizeof(StockStats);
    case 3: return sizeof(BookLevelOut);
    case 4: return sizeof(BookOrderOut);
    case 5: return sizeof(RecordOut);
    case 6: return kPageSize;
    default: return 0;
  }
}

// ---------------------------------------------------------------- single-stock replay
API Replay* tm_replay_new() { return new Replay(); }
API void tm_replay_free(Replay* r) { delete r; }
API uint32_t tm_replay_load(Replay* r, const uint8_t* pages, uint32_t n_pages) { return uint32_t(r->load(pages, n_pages)); }
enum ReplayOut : uint32_t { kRecTs, kRecKind, kRecPrice, kRecShares, kBboRec, kBboBidPx, kBboAskPx, kBboBidSz, kBboAskSz, kLevels, kOrders };
API uint32_t tm_replay_out(Replay* r, uint32_t which) {
  switch (which) {
    case kRecTs: return out(r->rec_ts());
    case kRecKind: return out(r->rec_kind());
    case kRecPrice: return out(r->rec_price());
    case kRecShares: return out(r->rec_shares());
    case kBboRec: return out(r->bbo_rec());
    case kBboBidPx: return out(r->bbo_bid_px());
    case kBboAskPx: return out(r->bbo_ask_px());
    case kBboBidSz: return out(r->bbo_bid_sz());
    case kBboAskSz: return out(r->bbo_ask_sz());
    case kLevels: return out(r->levels());
    case kOrders: return out(r->orders());
    default: g_len = 0; return 0;
  }
}
// index < 0: the book before the first record.
API void tm_replay_seek(Replay* r, double index, uint32_t max_levels, uint32_t max_orders) {
  r->seek(int64_t(index), max_levels, max_orders);
}
API uint32_t tm_replay_book_meta(Replay* r, uint32_t which) {
  return which == 0 ? r->bid_levels() : which == 1 ? r->ask_levels() : r->live_orders();
}
API uint32_t tm_replay_record(Replay* r, uint32_t index) {
  static RecordOut rec;
  rec = r->record(index);
  g_len = sizeof(rec);
  return uint32_t(uintptr_t(&rec));
}
API double tm_replay_lower_bound(Replay* r, double ts) { return double(r->lower_bound_ts(uint64_t(ts))); }

// ---------------------------------------------------------------- synthetic day
struct Gen {
  DayGenerator g;
  std::vector<uint8_t> buf;
  bool more = true;
  explicit Gen(const GenConfig& c) : g(c) {}
};
API Gen* tm_gen_new(uint32_t stocks, double target_messages, double seed) {
  GenConfig c;
  c.stocks = stocks;
  c.target_messages = uint64_t(target_messages);
  c.seed = uint64_t(seed);
  return new Gen(c);
}
API void tm_gen_free(Gen* g) { delete g; }
// Generates about `budget` bytes; returns the buffer (length via tm_out_len), empty when done.
API uint32_t tm_gen_next(Gen* g, uint32_t budget) {
  g->buf.clear();
  if (g->more) g->more = g->g.next(g->buf, budget);
  return out(g->buf);
}
API double tm_gen_messages(Gen* g) { return double(g->g.messages()); }

// ---------------------------------------------------------------- time-window queries
// Bins every record of the given pages that falls in [t0, t1) into `nbins` columns:
// cats[bin * kCats + category] and, for stocks mapped by row_of[locate] (0xFFFF = none),
// rows[row * nbins + bin]. Pages decode on their own (delta bases are in the header).
API uint32_t tm_window_bins(const uint8_t* pages, uint32_t n_pages, double t0d, double t1d, uint32_t nbins,
                            uint32_t* cats, const uint16_t* row_of, uint32_t* rows) {
  const uint64_t t0 = uint64_t(t0d), t1 = uint64_t(t1d);
  if (t1 <= t0 || nbins == 0) return 0;
  const double scale = double(nbins) / double(t1 - t0);
  uint32_t hits = 0;
  for (uint32_t p = 0; p < n_pages; ++p) {
    const uint8_t* page = pages + size_t(p) * kPageSize;
    PageHeader h;
    std::memcpy(&h, page, sizeof h);
    if (h.magic != kPageMagic || h.last_ts < t0) continue;
    DeltaState s = page_state(h);
    const uint8_t* q = page + kPageHeader;
    const uint16_t row = row_of ? row_of[h.locate] : 0xFFFF;
    Record r;
    for (uint32_t i = 0; i < h.count; ++i) {
      q = decode_record(q, s, r);
      if (r.ts < t0) continue;
      if (r.ts >= t1) break;
      const uint32_t b = std::min(nbins - 1, uint32_t(double(r.ts - t0) * scale));
      static const uint8_t kKindCat[kKinds] = {kCatAdd, kCatTrade, kCatTrade, kCatCancel, kCatCancel, kCatReplace,
                                               kCatTrade, kCatTrade, kCatTrade, kCatOther};
      uint8_t cat = kKindCat[r.kind < kKinds ? r.kind : kRaw];
      if (r.kind == kRaw) cat = category(r.raw_type);
      ++cats[b * kCats + cat];
      if (row != 0xFFFF && rows) ++rows[size_t(row) * nbins + b];
      ++hits;
    }
  }
  return hits;
}

// ---------------------------------------------------------------- SIMD kernels
// dst[i] += src[i] (merging the pyramids of parallel shards).
API void tm_add_u32(uint32_t* dst, const uint32_t* src, uint32_t n) { simd::add_u32(dst, src, n); }
// dst[i] = src[2i] + src[2i+1] for i < n (one zoom level up the pyramid).
API void tm_halve_u32(uint32_t* dst, const uint32_t* src, uint32_t n) { simd::halve_u32(dst, src, n); }
// Strided variant for interleaved category bins: dst[i*c+k] = src[2i*c+k] + src[(2i+1)*c+k].
API void tm_halve_strided_u32(uint32_t* dst, const uint32_t* src, uint32_t n, uint32_t c) {
  simd::halve_strided_u32(dst, src, n, c);
}
API uint32_t tm_has_simd() { return simd::kVector; }

// ---------------------------------------------------------------- network capture mode
struct Capture {
  std::vector<uint8_t> itch;
  PcapAnalyzer a{&itch};
};
API Capture* tm_pcap_new() { return new Capture(); }
API void tm_pcap_free(Capture* c) { delete c; }
API uint32_t tm_pcap_is_capture(const uint8_t* p, uint32_t n) { return PcapAnalyzer::is_capture(p, n) ? 1 : 0; }
// Feeds capture bytes; returns the recovered ITCH stream so far (length via tm_out_len).
// Call tm_pcap_clear after copying it out.
API uint32_t tm_pcap_feed(Capture* c, const uint8_t* p, uint32_t n) { c->a.feed(p, n); return out(c->itch); }
API void tm_pcap_clear(Capture* c) { c->itch.clear(); }
API uint32_t tm_pcap_finish(Capture* c) { c->a.finish(); return out(c->itch); }
API double tm_pcap_stat(Capture* c, uint32_t which) {
  const CaptureStats& s = c->a.stats;
  const double v[] = {double(s.bytes), double(s.packets), double(s.udp), double(s.mold), double(s.messages), double(s.heartbeats),
                      double(s.end_of_session), double(s.gaps), double(s.missing), double(s.duplicates), double(s.duplicate_messages),
                      double(s.non_ip), double(s.fragments), double(s.truncated), double(s.first_ns), double(s.last_ns),
                      double(s.streams), double(s.linktype), s.pcapng ? 1.0 : 0.0, s.nanos ? 1.0 : 0.0};
  return which < sizeof(v) / sizeof(v[0]) ? v[which] : 0;
}
API uint32_t tm_pcap_gaps(Capture* c) { return out(c->a.gaps); }
API uint32_t tm_pcap_bursts(Capture* c) { return out(c->a.bursts); }

// Demo capture: a synthetic day packed into MoldUDP64 packets with drops and duplicates.
API uint32_t tm_capture_demo(uint32_t stocks, double messages, double seed) {
  static std::vector<uint8_t> cap;
  GenConfig g;
  g.stocks = stocks;
  g.target_messages = uint64_t(messages);
  g.seed = uint64_t(seed);
  const std::vector<uint8_t> day = generate_day(g);
  cap = make_capture(day, CaptureGenConfig{});
  return out(cap);
}
