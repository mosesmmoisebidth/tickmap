// tickmap-cli: native front end of the TickMap core.
//
//   tickmap-cli stats    <file[.gz]>                       message counts, book invariants, throughput
//   tickmap-cli bbo      <file[.gz]> --symbols AAPL,MSFT   every best bid/offer change as CSV
//   tickmap-cli bbo-hash <file[.gz]>                       per-symbol fingerprint of the BBO stream
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "../core/apply.hpp"
#include "../core/book.hpp"
#include "../core/framer.hpp"
#include "../core/gen.hpp"
#include "../core/pcap.hpp"
#include "../core/itch.hpp"
#include "gz_reader.hpp"

using namespace tickmap;
using Clock = std::chrono::steady_clock;

namespace {

uint64_t mix64(uint64_t x) {
  x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27; x *= 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}

// Row fingerprint shared with tools/verify_itchbook.py (keep the two in sync).
uint64_t bbo_row_hash(uint64_t idx, uint64_t ts, const Top& t) {
  uint64_t v = mix64(ts ^ (idx * 0x9E3779B97F4A7C15ull));
  v = mix64(v ^ uint64_t(t.bid_px) ^ (t.bid_sz << 32));
  v = mix64(v ^ uint64_t(t.ask_px) ^ (t.ask_sz << 32));
  v = mix64(v ^ uint64_t(t.bid_ct) ^ (uint64_t(t.ask_ct) << 32));
  return v;
}

struct Args {
  std::string cmd, file, out;
  std::set<std::string> symbols;
};

Args parse_args(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--symbols" && i + 1 < argc) {
      std::string list = argv[++i];
      size_t p = 0;
      while (p <= list.size()) {
        size_t q = list.find(',', p);
        if (q == std::string::npos) q = list.size();
        if (q > p) a.symbols.insert(list.substr(p, q - p));
        p = q + 1;
      }
    } else if (s == "--out" && i + 1 < argc) {
      a.out = argv[++i];
    } else if (a.cmd.empty()) {
      a.cmd = s;
    } else {
      a.file = s;
    }
  }
  return a;
}

void usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  tickmap-cli stats    <file[.gz]>\n"
               "  tickmap-cli bbo      <file[.gz]> [--symbols AAPL,MSFT] [--out bbo.csv]\n"
               "  tickmap-cli bbo-hash <file[.gz]> [--out hashes.csv]\n"
               "  tickmap-cli bench    <file[.gz]> [--out MB]\n"
               "  tickmap-cli capture  <file.pcap|.pcapng>\n"
               "  tickmap-cli make-capture <out.pcap> [--out messages]\n");
}

}  // namespace

// bench: decompress the first N MB into RAM, then time each stage with no IO in the loop.
static int bench(const std::string& file, size_t mb) {
  ChunkReader reader(file);
  std::vector<uint8_t> data;
  data.reserve(mb << 20);
  while (data.size() < (mb << 20)) {
    std::vector<uint8_t> c = reader.next();
    if (c.empty()) break;
    data.insert(data.end(), c.begin(), c.end());
  }
  std::fprintf(stderr, "bench on %.0f MB in RAM\n", data.size() / 1e6);
  auto run = [&](const char* name, auto&& body) {
    double best = 1e30;
    uint64_t n = 0;
    for (int rep = 0; rep < 3; ++rep) {
      const auto t0 = Clock::now();
      n = body();
      best = std::min(best, std::chrono::duration<double>(Clock::now() - t0).count());
    }
    std::fprintf(stderr, "  %-28s %8.1f M msg/s  %6.2f ns/msg  (%.0f MB/s)\n", name, n / best / 1e6, best * 1e9 / n,
                 data.size() / best / 1e6);
  };
  run("framing walk", [&] {
    Framer f;
    return f.feed(data.data(), data.size(), [](const uint8_t*, uint16_t) {});
  });
  uint64_t sink = 0;
  run("framing + header decode", [&] {
    Framer f;
    return f.feed(data.data(), data.size(), [&](const uint8_t* m, uint16_t) { sink += be48(m + off::kTs) ^ m[0]; });
  });
  run("framing + ring index only", [&] {
    Framer f;
    OrderIndex refs;
    return f.feed(data.data(), data.size(), [&](const uint8_t* m, uint16_t) {
      switch (m[0]) {
        case 'A': case 'F': refs.put(be64(m + 11), 1); break;
        case 'D': refs.erase(be64(m + 11)); break;
        case 'U': refs.erase(be64(m + 11)); refs.put(be64(m + 19), 1); break;
        case 'E': case 'C': case 'X': sink += refs.find(be64(m + 11)); break;
      }
    });
  });
  run("framing + full book apply", [&] {
    Framer f;
    Books books;
    books.reserve_stocks(16384);
    return f.feed(data.data(), data.size(), [&](const uint8_t* m, uint16_t) { sink += uint64_t(apply_message(books, m)); });
  });
  run("framing + book, prefetched batches", [&] {
    Framer f;
    Books books;
    books.reserve_stocks(16384);
    return f.feed_batched(data.data(), data.size(), [&](const uint8_t* const* msgs, uint32_t n) {
      apply_batch(books, msgs, n, [&](uint32_t, int loc) { sink += uint64_t(loc); });
    });
  });
  std::fprintf(stderr, "  (checksum %" PRIu64 ")\n", sink);
  return 0;
}

// capture: MoldUDP64 gap / duplicate / microburst report of a pcap or pcapng file.
static int capture_report(const std::string& file) {
  ChunkReader reader(file);
  std::vector<uint8_t> itch;
  PcapAnalyzer an(&itch);
  for (;;) {
    std::vector<uint8_t> c = reader.next();
    if (c.empty()) break;
    an.feed(c.data(), c.size());
    itch.clear();
  }
  an.finish();
  const CaptureStats& s = an.stats;
  std::printf("%s capture, link type %u, %" PRIu64 " packets (%" PRIu64 " UDP, %" PRIu64 " MoldUDP64), %u stream(s)\n",
              s.pcapng ? "pcapng" : "pcap", s.linktype, s.packets, s.udp, s.mold, s.streams);
  std::printf("messages %" PRIu64 ", heartbeats %" PRIu64 ", gaps %" PRIu64 " (%" PRIu64 " messages lost), duplicate packets %" PRIu64 "\n",
              s.messages, s.heartbeats, s.gaps, s.missing, s.duplicates);
  for (size_t i = 0; i < an.gaps.size() && i < 10; ++i) {
    const CaptureGap& g = an.gaps[i];
    std::printf("  gap    stream %u  first missing seq %" PRIu64 "  lost %" PRIu64 "  at %02d:%02d:%02d.%09d\n", g.stream,
                g.first_missing, g.missing, int(g.itch_ts / 3600000000000ull), int(g.itch_ts / 60000000000ull % 60),
                int(g.itch_ts / 1000000000ull % 60), int(g.itch_ts % 1000000000ull));
  }
  for (size_t i = 0; i < an.bursts.size() && i < 5; ++i)
    std::printf("  burst  %u messages in %u us\n", an.bursts[i].messages, an.bursts[i].window_ns / 1000);
  return 0;
}

// make-capture: a synthetic day as a MoldUDP64 capture with dropped and duplicated packets.
static int make_capture_file(const std::string& out, uint64_t messages) {
  GenConfig g;
  g.target_messages = messages;
  const std::vector<uint8_t> day = generate_day(g);
  uint64_t dropped = 0;
  const std::vector<uint8_t> cap = make_capture(day, CaptureGenConfig{}, &dropped);
  std::FILE* f = std::fopen(out.c_str(), "wb");
  if (!f) { std::fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
  std::fwrite(cap.data(), 1, cap.size(), f);
  std::fclose(f);
  std::printf("wrote %s: %.1f MB, %" PRIu64 " messages dropped on purpose\n", out.c_str(), cap.size() / 1e6, dropped);
  return 0;
}

int main(int argc, char** argv) {
  Args a = parse_args(argc, argv);
  if (a.cmd == "capture" && !a.file.empty()) return capture_report(a.file);
  if (a.cmd == "make-capture" && !a.file.empty()) return make_capture_file(a.file, a.out.empty() ? 2000000 : std::stoull(a.out));
  if (a.cmd == "bench" && !a.file.empty()) return bench(a.file, a.out.empty() ? 1024 : size_t(std::stoul(a.out)));
  if (a.cmd.empty() || a.file.empty()) { usage(); return 2; }
  const bool want_bbo = a.cmd == "bbo", want_hash = a.cmd == "bbo-hash";
  if (a.cmd != "stats" && !want_bbo && !want_hash) { usage(); return 2; }

  ChunkReader reader(a.file);
  if (!reader.error().empty()) { std::fprintf(stderr, "%s\n", reader.error().c_str()); return 1; }
  std::FILE* out = stdout;
  if (!a.out.empty()) out = std::fopen(a.out.c_str(), "wb");
  if (want_bbo) std::fprintf(out, "seq,ts,locate,symbol,bid_px,bid_sz,bid_ct,ask_px,ask_sz,ask_ct\n");

  Framer framer;
  Books books;
  books.reserve_stocks(16384);
  std::vector<std::string> symbols(65536);
  std::vector<uint8_t> selected(65536, a.symbols.empty() ? 1 : 0);
  std::vector<uint64_t> rows(65536, 0), hashes(65536, 0);
  uint64_t type_count[256] = {};
  uint64_t seq = 0, bbo_rows = 0, peak_live = 0, last_ts = 0;
  std::vector<char> line(256);

  const auto t0 = Clock::now();
  double busy = 0;
  for (;;) {
    std::vector<uint8_t> chunk = reader.next();
    if (chunk.empty()) break;
    const auto c0 = Clock::now();
    framer.feed_batched(chunk.data(), chunk.size(), [&](const uint8_t* const* msgs, uint32_t n) {
      for (uint32_t i = 0; i < n; ++i) {  // bookkeeping that never touches the book
        const uint8_t* m = msgs[i];
        ++type_count[m[0]];
        if (m[0] == 'R') {
          char sym[9];
          symbol(m + dir::kStock, sym);
          const uint16_t loc = be16(m + off::kLocate);
          symbols[loc] = sym;
          if (!a.symbols.empty() && a.symbols.count(sym)) selected[loc] = 1;
        }
      }
      // Book updates with software prefetching across the batch, applied strictly in order.
      apply_batch(books, msgs, n, [&](uint32_t i, int loc) {
        const uint8_t* m = msgs[i];
        if (loc >= 0 && (want_bbo || want_hash)) {
          Top t;
          if (books.top_changed(uint16_t(loc), &t)) {
            const uint64_t ts = be48(m + off::kTs);
            ++bbo_rows;
            if (want_hash) {
              hashes[loc] += bbo_row_hash(rows[loc], ts, t);
              ++rows[loc];
            } else if (selected[loc]) {
              ++rows[loc];
              std::fprintf(out, "%" PRIu64 ",%" PRIu64 ",%d,%s,%u,%" PRIu64 ",%u,%u,%" PRIu64 ",%u\n", seq, ts, loc,
                           symbols[loc].c_str(), t.bid_px, t.bid_sz, t.bid_ct, t.ask_px, t.ask_sz, t.ask_ct);
            }
          }
        }
        last_ts = be48(m + off::kTs);
        ++seq;
      });
    });
    busy += std::chrono::duration<double>(Clock::now() - c0).count();
    if (books.live_orders() > peak_live) peak_live = books.live_orders();
    if ((seq & 0xF) == 0) {
      std::fprintf(stderr, "\r%6.1f%%  %" PRIu64 " M messages  %.2f GB out", 100.0 * reader.compressed_read() / reader.file_size(),
                   seq / 1000000, framer.bytes() / 1e9);
    }
  }
  const double wall = std::chrono::duration<double>(Clock::now() - t0).count();
  std::fprintf(stderr, "\r%80s\r", "");
  if (!reader.error().empty()) { std::fprintf(stderr, "error: %s\n", reader.error().c_str()); return 1; }

  if (want_hash) {
    std::fprintf(out, "locate,symbol,rows,hash\n");
    for (size_t i = 0; i < rows.size(); ++i)
      if (rows[i]) std::fprintf(out, "%zu,%s,%" PRIu64 ",%016" PRIx64 "\n", i, symbols[i].c_str(), rows[i], hashes[i]);
  }

  // Book invariants at the end of the day.
  uint64_t crossed = 0, stocks_with_orders = 0;
  for (size_t i = 0; i < books.stocks(); ++i) {
    const Top t = books.top(uint16_t(i));
    if (t.bid_px && t.ask_px && t.bid_px >= t.ask_px) ++crossed;
    if (books.stock(uint16_t(i))->live) ++stocks_with_orders;
  }
  std::fprintf(stderr, "messages        %" PRIu64 "\n", seq);
  std::fprintf(stderr, "bytes           %" PRIu64 " (%.2f GB, framer carry %zu)\n", framer.bytes(), framer.bytes() / 1e9,
               framer.pending());
  std::fprintf(stderr, "last timestamp  %02d:%02d:%02d.%09d\n", int(last_ts / 3600000000000ull),
               int(last_ts / 60000000000ull % 60), int(last_ts / 1000000000ull % 60), int(last_ts % 1000000000ull));
  std::fprintf(stderr, "wall            %.2f s (%.1f M msg/s, %.0f MB/s decompressed)\n", wall, seq / wall / 1e6,
               framer.bytes() / wall / 1e6);
  std::fprintf(stderr, "parse+book      %.2f s (%.1f M msg/s on this thread)\n", busy, seq / busy / 1e6);
  std::fprintf(stderr, "live orders     %zu at close, peak %" PRIu64 ", %" PRIu64 " stocks with resting orders\n",
               books.live_orders(), peak_live, stocks_with_orders);
  const BookStats& s = books.stats;
  std::fprintf(stderr,
               "book            adds %" PRIu64 ", executes %" PRIu64 ", cancels %" PRIu64 ", deletes %" PRIu64
               ", replaces %" PRIu64 "\n",
               s.adds, s.executes, s.cancels, s.deletes, s.replaces);
  std::fprintf(stderr,
               "invariants      unknown refs %" PRIu64 ", duplicate adds %" PRIu64 ", clamped %" PRIu64 ", rejected %" PRIu64
               ", crossed at close %" PRIu64 "\n",
               s.unknown_ref, s.duplicate_add, s.clamped, s.rejected, crossed);
  if (want_bbo || want_hash) std::fprintf(stderr, "bbo rows        %" PRIu64 "\n", bbo_rows);
  std::fprintf(stderr, "types          ");
  for (int t = 0; t < 256; ++t)
    if (type_count[t]) std::fprintf(stderr, " %c:%" PRIu64, t, type_count[t]);
  std::fprintf(stderr, "\n");
  if (out != stdout) std::fclose(out);
  return 0;
}
