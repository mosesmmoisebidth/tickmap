// End-to-end check of the storage format on real or synthetic data:
//   raw ITCH -> Engine (1 or N shards) -> per-stock pages -> Replay
// must give, for every stock, exactly the best bid/offer sequence that applying the raw
// messages directly to a book gives, and seek(i) must land on the same book as the replay.
//
//   tickmap-test <file[.gz]> [MB]      first MB of a real day (default 300)
//   tickmap-test --synthetic           a generated day
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "../cli/gz_reader.hpp"
#include "../core/apply.hpp"
#include "../core/asm/kernels_native.hpp"
#include "../core/engine.hpp"
#include "../core/gen.hpp"
#include "../core/pcap.hpp"
#include "../core/replay.hpp"

using namespace tickmap;

static int failures = 0;
#define CHECK(cond, ...)                                    \
  do {                                                      \
    if (!(cond)) {                                          \
      ++failures;                                           \
      std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      std::fprintf(stderr, __VA_ARGS__);                    \
      std::fprintf(stderr, "\n");                           \
    }                                                       \
  } while (0)

struct Quote { uint64_t ts; Top t; };

static std::vector<uint8_t> load(const std::string& path, size_t mb) {
  ChunkReader r(path);
  std::vector<uint8_t> d;
  while (d.size() < (mb << 20)) {
    std::vector<uint8_t> c = r.next();
    if (c.empty()) break;
    d.insert(d.end(), c.begin(), c.end());
  }
  return d;
}

static void test_framer_splits(const std::vector<uint8_t>& data) {
  Framer whole;
  uint64_t sum_a = 0, n_a = 0;
  whole.feed(data.data(), data.size(), [&](const uint8_t* m, uint16_t len) { sum_a += m[0] * 131u + len + be48(m + 5); ++n_a; });
  std::mt19937 rng(7);
  for (int trial = 0; trial < 3; ++trial) {
    Framer f;
    uint64_t sum_b = 0, n_b = 0;
    size_t i = 0;
    while (i < data.size()) {
      size_t step = trial == 0 ? 1 + rng() % 3 : 1 + rng() % 100000;  // includes 1-byte chunks
      if (trial == 0 && i > 200000) step = 1 + rng() % 4096;          // keep the byte-wise run short
      step = std::min(step, data.size() - i);
      f.feed(data.data() + i, step, [&](const uint8_t* m, uint16_t len) { sum_b += m[0] * 131u + len + be48(m + 5); ++n_b; });
      i += step;
    }
    CHECK(n_a == n_b && sum_a == sum_b, "framer split trial %d: %" PRIu64 " vs %" PRIu64 " messages", trial, n_a, n_b);
  }
  std::printf("  framer: %" PRIu64 " messages identical under random chunking (incl. 1-byte chunks)\n", n_a);
}

static void test_roundtrip(const std::vector<uint8_t>& data, uint32_t shards) {
  // Direct: raw messages into one book, top-of-book after every book event.
  std::map<uint16_t, std::vector<Quote>> direct;
  std::map<uint16_t, uint64_t> msgs_per_locate;
  {
    Framer f;
    Books books;
    f.feed(data.data(), data.size(), [&](const uint8_t* m, uint16_t) {
      ++msgs_per_locate[be16(m + 1)];
      const int loc = apply_message(books, m);
      Top t;
      if (loc >= 0 && books.top_changed(uint16_t(loc), &t)) direct[uint16_t(loc)].push_back({be48(m + 5), t});
    });
  }
  // The prefetched batch path (used by the CLI) must give exactly the per-message result.
  {
    Framer f;
    Books books;
    std::map<uint16_t, std::vector<Quote>> batched;
    f.feed_batched(data.data(), data.size(), [&](const uint8_t* const* msgs, uint32_t n) {
      apply_batch(books, msgs, n, [&](uint32_t i, int loc) {
        Top t;
        if (loc >= 0 && books.top_changed(uint16_t(loc), &t)) batched[uint16_t(loc)].push_back({be48(msgs[i] + 5), t});
      });
    });
    bool same = batched.size() == direct.size();
    size_t rows = 0;
    for (auto& [loc, v] : direct) {
      const auto& w = batched[loc];
      if (w.size() != v.size()) { same = false; break; }
      for (size_t i = 0; i < v.size() && same; ++i)
        same = v[i].ts == w[i].ts && v[i].t.same_quote(w[i].t) && v[i].t.bid_ct == w[i].t.bid_ct && v[i].t.ask_ct == w[i].t.ask_ct;
      rows += v.size();
    }
    CHECK(same, "prefetched batch path differs from per-message application");
    if (shards == 1) std::printf("  prefetched batches: %zu bbo rows identical to per-message application\n", rows);
  }
  // Engine with N shards (each would run on its own thread in the browser).
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<Engine*> engines;
  std::vector<std::vector<uint8_t>> files(shards);
  for (uint32_t s = 0; s < shards; ++s) engines.push_back(new Engine(s, shards));
  for (size_t i = 0; i < data.size(); i += 1 << 20) {  // 1 MB chunks like the browser pipeline
    const size_t n = std::min<size_t>(1 << 20, data.size() - i);
    for (Engine* e : engines) {
      e->feed(data.data() + i, n);
      auto& pg = e->pages();
      files[e->shard()].insert(files[e->shard()].end(), pg.begin(), pg.end());
      pg.clear();
    }
  }
  uint64_t page_bytes = 0, records = 0;
  for (Engine* e : engines) {
    e->finish();
    auto& pg = e->pages();
    files[e->shard()].insert(files[e->shard()].end(), pg.begin(), pg.end());
    pg.clear();
    page_bytes += files[e->shard()].size();
  }
  const double ingest_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  // Replay every stock from its pages and compare.
  std::map<uint16_t, std::vector<const PageEntry*>> by_stock;
  for (Engine* e : engines)
    for (const PageEntry& pe : e->page_index()) by_stock[pe.locate].push_back(&pe);
  std::mt19937 rng(11);
  size_t stocks = 0, quotes = 0, seeks = 0;
  for (auto& [loc, entries] : by_stock) {
    std::vector<uint8_t> pages;
    const uint32_t shard = loc == 0 ? 0 : loc % shards;
    for (const PageEntry* pe : entries)
      pages.insert(pages.end(), files[shard].begin() + std::ptrdiff_t(size_t(pe->page_no) * kPageSize),
                   files[shard].begin() + std::ptrdiff_t(size_t(pe->page_no + 1) * kPageSize));
    Replay rp;
    const size_t n = rp.load(pages.data(), entries.size());
    records += n;
    CHECK(n == msgs_per_locate[loc], "locate %u: %zu records vs %" PRIu64 " messages", loc, n, msgs_per_locate[loc]);
    const auto& want = direct[loc];
    CHECK(rp.bbo_rec().size() == want.size(), "locate %u: %zu bbo rows vs %zu direct", loc, rp.bbo_rec().size(), want.size());
    const size_t m = std::min(rp.bbo_rec().size(), want.size());
    for (size_t i = 0; i < m; ++i) {
      const Top& t = want[i].t;
      const bool same = rp.rec_ts()[rp.bbo_rec()[i]] == want[i].ts && rp.bbo_bid_px()[i] == t.bid_px &&
                        rp.bbo_ask_px()[i] == t.ask_px && rp.bbo_bid_sz()[i] == t.bid_sz && rp.bbo_ask_sz()[i] == t.ask_sz;
      if (!same) { CHECK(false, "locate %u: bbo row %zu differs", loc, i); break; }
    }
    quotes += m;
    // Random seeks: the serialized book's best levels must equal the replay's top at that record.
    for (int s = 0; s < 4 && n > 0; ++s) {
      const size_t idx = rng() % n;
      rp.seek(int64_t(idx));
      size_t j = size_t(std::upper_bound(rp.bbo_rec().begin(), rp.bbo_rec().end(), uint32_t(idx)) - rp.bbo_rec().begin());
      uint32_t bid = 0, ask = 0;
      if (j > 0) { bid = rp.bbo_bid_px()[j - 1]; ask = rp.bbo_ask_px()[j - 1]; }
      const uint32_t got_bid = rp.bid_levels() ? rp.levels()[0].price : 0;
      const uint32_t got_ask = rp.ask_levels() ? rp.levels()[rp.bid_levels()].price : 0;
      CHECK(bid == got_bid && ask == got_ask, "locate %u seek %zu: book %u/%u vs replay %u/%u", loc, idx, got_bid, got_ask, bid, ask);
      ++seeks;
    }
    ++stocks;
  }
  for (Engine* e : engines) delete e;
  std::printf("  %u shard(s): %zu stocks, %" PRIu64 " records, %zu bbo rows and %zu random seeks match; pages %.1f MB for %.1f MB of ITCH (%.2fx), ingest %.2f s\n",
              shards, stocks, records, quotes, seeks, page_bytes / 1e6, data.size() / 1e6, double(data.size()) / double(page_bytes), ingest_s);
}

// Capture mode: pack the day into MoldUDP64 packets with known drops and duplicates; the
// analyzer must find exactly those gaps and forward every message that was not lost, once.
static void test_capture(const std::vector<uint8_t>& day) {
  CaptureGenConfig cfg;
  uint64_t dropped = 0;
  const std::vector<uint8_t> cap = make_capture(day, cfg, &dropped);
  uint64_t total = 0;
  { Framer f; f.feed(day.data(), day.size(), [&](const uint8_t*, uint16_t) { ++total; }); }
  for (size_t chunk : {size_t(1) << 20, size_t(7777)}) {  // odd chunking splits records and blocks
    std::vector<uint8_t> itch;
    PcapAnalyzer a(&itch);
    for (size_t i = 0; i < cap.size(); i += chunk) a.feed(cap.data() + i, std::min(chunk, cap.size() - i));
    a.finish();
    const CaptureStats& s = a.stats;
    uint64_t framed = 0;
    { Framer f; f.feed(itch.data(), itch.size(), [&](const uint8_t*, uint16_t) { ++framed; }); }
    CHECK(s.missing == dropped, "capture: missing %" PRIu64 " vs dropped %" PRIu64, s.missing, dropped);
    CHECK(s.messages + dropped == total, "capture: %" PRIu64 " forwarded + %" PRIu64 " dropped vs %" PRIu64, s.messages, dropped, total);
    CHECK(framed == s.messages, "capture: re-framed stream has %" PRIu64 " messages", framed);
    CHECK(s.duplicates > 0 && s.duplicate_messages > 0, "capture: duplicates not detected");
    CHECK(!a.bursts.empty(), "capture: no bursts");
    if (chunk == (size_t(1) << 20))
      std::printf("  capture: %.1f MB pcap, %" PRIu64 " packets, %" PRIu64 " gaps (%" PRIu64 " messages lost), %" PRIu64
                  " duplicate packets, busiest 100 us: %u messages\n",
                  cap.size() / 1e6, s.packets, s.gaps, s.missing, s.duplicates, a.bursts.empty() ? 0 : a.bursts[0].messages);
  }
}

// Pyramid kernels: scalar reference vs SSE2 intrinsics vs the hand-written AVX2 assembly.
static void test_kernels() {
  const uint32_t n = 1u << 24;  // 16M outputs from 32M inputs (128 MB)
  std::vector<uint32_t> src(size_t(n) * 2 + 7), a(n + 3), b(n + 3), c(n + 3);
  uint32_t x = 2463534242u;
  for (auto& v : src) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; v = x >> 8; }
  auto time = [&](auto&& f) {
    double best = 1e30;
    for (int r = 0; r < 5; ++r) {
      const auto t0 = std::chrono::steady_clock::now();
      f();
      best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
    return src.size() * 4 / 2.0 / best / 1e9 * 2;  // GB/s of input
  };
  const double gs = time([&] { for (uint32_t i = 0; i < n; ++i) a[i] = src[2 * i] + src[2 * i + 1]; });
  const double gv = time([&] { simd::halve_u32(b.data(), src.data(), n); });
  const double ga = time([&] { native::halve_u32(c.data(), src.data(), n); });
  for (uint32_t odd : {1u, 3u, 7u, 9u, 15u}) native::halve_u32(c.data(), src.data(), odd);  // tails
  bool same = true;
  for (uint32_t i = 0; i < n; ++i) if (a[i] != b[i] || a[i] != c[i]) { same = false; break; }
  CHECK(same, "pyramid kernels disagree");
  std::printf("  pyramid kernel, 128 MB (RAM-bound): scalar %.1f GB/s, SSE2 %.1f GB/s, %s %.1f GB/s, identical\n", gs, gv,
              native::has_avx2() ? "AVX2 assembly" : "dispatch", ga);
  // Cache-resident: 64 KB in, repeated, so the instruction mix decides.
  const uint32_t m = 1u << 13;
  auto hot = [&](auto&& f) {
    double best = 1e30;
    for (int r = 0; r < 5; ++r) {
      const auto t0 = std::chrono::steady_clock::now();
      for (int k = 0; k < 4000; ++k) f();
      best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
    return 4000.0 * m * 8 / best / 1e9;
  };
  volatile uint32_t sink = 0;
  const double hs = hot([&] { for (uint32_t i = 0; i < m; ++i) a[i] = src[2 * i] + src[2 * i + 1]; sink = sink + a[m - 1]; });
  const double hv = hot([&] { simd::halve_u32(b.data(), src.data(), m); sink = sink + b[m - 1]; });
  const double ha = hot([&] { native::halve_u32(c.data(), src.data(), m); sink = sink + c[m - 1]; });
  std::printf("  pyramid kernel, 64 KB (L2-resident): scalar %.1f GB/s, SSE2 %.1f GB/s, %s %.1f GB/s\n", hs, hv,
              native::has_avx2() ? "AVX2 assembly" : "dispatch", ha);
}

int main(int argc, char** argv) {
  std::vector<uint8_t> data;
  if (argc >= 2 && std::string(argv[1]) == "--synthetic") {
    GenConfig cfg;
    cfg.stocks = 40;
    cfg.target_messages = 3'000'000;
    const auto g0 = std::chrono::steady_clock::now();
    data = generate_day(cfg);
    std::printf("synthetic day: %.1f MB generated in %.2f s\n", data.size() / 1e6,
                std::chrono::duration<double>(std::chrono::steady_clock::now() - g0).count());
  } else if (argc >= 2) {
    const size_t mb = argc >= 3 ? size_t(std::stoul(argv[2])) : 300;
    data = load(argv[1], mb);
    std::printf("%s: first %.1f MB\n", argv[1], data.size() / 1e6);
  } else {
    std::fprintf(stderr, "usage: tickmap-test <file[.gz]> [MB] | --synthetic\n");
    return 2;
  }
  test_kernels();
  test_framer_splits(data);
  test_roundtrip(data, 1);
  test_roundtrip(data, 3);
  test_capture(data);
  std::printf(failures ? "FAILED (%d)\n" : "all checks passed\n", failures);
  return failures ? 1 : 0;
}
