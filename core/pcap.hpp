// Network-capture mode: the live NASDAQ feed as recorded on the wire.
//
//   pcap / pcapng  ->  Ethernet (VLAN) | Linux SLL | raw IP  ->  IPv4  ->  UDP  ->  MoldUDP64
//
// MoldUDP64 packets carry a 10-byte session, the sequence number of their first message and
// a message count. Per (destination, session) stream the analyzer tracks the next expected
// sequence number and reports
//   * gaps: packets lost on the way (sequence jumps), with how many messages are missing,
//   * duplicates / retransmissions (sequence numbers already seen),
//   * microbursts: the busiest 100 us and 1 ms windows by arrival time.
// The recovered ITCH messages are re-framed as a day file ([u16 len][msg]) so the regular
// ingest pipeline can build books from a capture, missing messages and all.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "itch.hpp"

namespace tickmap {

#pragma pack(push, 1)
struct CaptureGap {
  uint64_t capture_ns;  // arrival time of the packet that revealed the gap (epoch ns)
  uint64_t itch_ts;     // ITCH timestamp of that packet's first message (0 if none)
  uint64_t first_missing;
  uint64_t missing;     // messages lost
  uint32_t stream;
  uint32_t reserved;
};
struct CaptureBurst {
  uint64_t start_ns;  // window start (epoch ns)
  uint64_t itch_ts;   // ITCH timestamp of the first message in the window
  uint32_t window_ns;
  uint32_t messages;
};
#pragma pack(pop)

struct CaptureStats {
  uint64_t bytes = 0, packets = 0, udp = 0, mold = 0, messages = 0, heartbeats = 0, end_of_session = 0;
  uint64_t gaps = 0, missing = 0, duplicates = 0, duplicate_messages = 0, non_ip = 0, fragments = 0, truncated = 0;
  uint64_t first_ns = 0, last_ns = 0;
  uint32_t streams = 0, linktype = 0;
  bool pcapng = false, nanos = false;
};

class PcapAnalyzer {
 public:
  // out: receives the recovered ITCH messages, framed as a day file.
  explicit PcapAnalyzer(std::vector<uint8_t>* out) : out_(out) {}

  static bool is_capture(const uint8_t* p, size_t n) {
    if (n < 4) return false;
    uint32_t m;
    std::memcpy(&m, p, 4);
    return m == 0xa1b2c3d4 || m == 0xd4c3b2a1 || m == 0xa1b23c4d || m == 0x4d3cb2a1 || m == 0x0A0D0D0A;
  }

  void feed(const uint8_t* p, size_t n) {
    stats.bytes += n;
    buf_.insert(buf_.end(), p, p + n);
    size_t off = 0;
    for (;;) {
      const size_t used = step(buf_.data() + off, buf_.size() - off);
      if (!used) break;
      off += used;
    }
    buf_.erase(buf_.begin(), buf_.begin() + std::ptrdiff_t(off));
  }

  void finish() {
    if (!buf_.empty()) stats.truncated += 1;
    for (int w = 0; w < 2; ++w) top_bursts(w);
    stats.streams = uint32_t(streams_.size());
  }

  CaptureStats stats;
  std::vector<CaptureGap> gaps;
  std::vector<CaptureBurst> bursts;  // top windows: 100 us first, then 1 ms

 private:
  struct Stream { uint64_t next = 0; uint32_t id = 0; bool started = false; };
  struct Bucket { uint32_t messages = 0; uint64_t itch_ts = 0; };
  static constexpr uint64_t kWindows[2] = {100'000, 1'000'000};
  static constexpr size_t kMaxGaps = 100000, kTopBursts = 25;

  uint16_t u16(const uint8_t* p) const { return swap_ ? uint16_t(p[0] << 8 | p[1]) : uint16_t(p[1] << 8 | p[0]); }
  uint32_t u32(const uint8_t* p) const {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return swap_ ? __builtin_bswap32(v) : v;
  }

  // Consumes one header or record from the front of [p, p+n); returns bytes used or 0.
  size_t step(const uint8_t* p, size_t n) {
    if (state_ == kStart) {
      if (n < 12) return 0;
      uint32_t m;
      std::memcpy(&m, p, 4);
      if (m == 0x0A0D0D0A) { stats.pcapng = true; state_ = kNg; return 0 + ng_block(p, n); }
      if (n < 24) return 0;
      swap_ = (m == 0xd4c3b2a1 || m == 0x4d3cb2a1);
      stats.nanos = (m == 0xa1b23c4d || m == 0x4d3cb2a1);
      linktype_ = u32(p + 20) & 0xFFFF;
      stats.linktype = linktype_;
      state_ = kPcap;
      return 24;
    }
    if (state_ == kPcap) {
      if (n < 16) return 0;
      const uint32_t incl = u32(p + 8);
      if (incl > (1u << 24)) { stats.truncated += 1; return n; }  // corrupt: stop
      if (n < 16 + size_t(incl)) return 0;
      const uint64_t ns = uint64_t(u32(p)) * kNsPerSec + uint64_t(u32(p + 4)) * (stats.nanos ? 1 : 1000);
      packet(p + 16, incl, ns, linktype_);
      return 16 + incl;
    }
    return ng_block(p, n);
  }

  size_t ng_block(const uint8_t* p, size_t n) {
    if (n < 12) return 0;
    uint32_t type;
    std::memcpy(&type, p, 4);
    if (type == 0x0A0D0D0A) {  // section header: byte order from its magic
      uint32_t bom;
      std::memcpy(&bom, p + 8, 4);
      swap_ = bom == 0x4D3C2B1A;
      ifaces_.clear();
    } else if (swap_) {
      type = __builtin_bswap32(type);
    }
    const uint32_t len = u32(p + 4);
    if (len < 12 || len > (1u << 24)) { stats.truncated += 1; return n; }
    if (n < len) return 0;
    if (type == 1 && len >= 20) {  // interface description: link type + timestamp resolution option
      Iface f;
      f.linktype = u16(p + 8);
      f.tick_ns = 1000;  // default microseconds
      size_t o = 16;
      while (o + 4 <= len - 4) {
        const uint16_t code = u16(p + o), olen = u16(p + o + 2);
        if (code == 0) break;
        if (code == 9 && olen >= 1) {
          const uint8_t r = p[o + 4];
          double tick = (r & 0x80) ? 1.0 / double(uint64_t(1) << (r & 0x7F)) : std::pow(10.0, -double(r & 0x7F));
          f.tick_ns = tick * 1e9;
        }
        o += 4 + ((olen + 3u) & ~3u);
      }
      ifaces_.push_back(f);
      if (!stats.linktype) stats.linktype = f.linktype;
    } else if (type == 6 && len >= 32) {  // enhanced packet
      const uint32_t iface = u32(p + 8);
      const uint64_t t = (uint64_t(u32(p + 12)) << 32) | u32(p + 16);
      const uint32_t cap = u32(p + 20);
      const Iface f = iface < ifaces_.size() ? ifaces_[iface] : Iface{};
      if (28 + size_t(cap) <= len) packet(p + 28, cap, uint64_t(double(t) * f.tick_ns), f.linktype);
    } else if (type == 3 && len >= 16) {  // simple packet (no timestamp)
      const uint32_t orig = u32(p + 8);
      const uint32_t cap = std::min<uint32_t>(orig, len - 16);
      packet(p + 12, cap, stats.last_ns, ifaces_.empty() ? 1 : ifaces_[0].linktype);
    }
    return len;
  }

  void packet(const uint8_t* p, uint32_t n, uint64_t ns, uint32_t linktype) {
    ++stats.packets;
    if (!stats.first_ns) stats.first_ns = ns;
    stats.last_ns = ns;
    size_t o = 0;
    uint16_t eth = 0;
    switch (linktype) {
      case 1:  // Ethernet
        if (n < 14) { ++stats.non_ip; return; }
        eth = uint16_t(p[12] << 8 | p[13]);
        o = 14;
        while ((eth == 0x8100 || eth == 0x88a8) && o + 4 <= n) { eth = uint16_t(p[o + 2] << 8 | p[o + 3]); o += 4; }
        break;
      case 113:  // Linux cooked
        if (n < 16) { ++stats.non_ip; return; }
        eth = uint16_t(p[14] << 8 | p[15]);
        o = 16;
        break;
      case 101: case 228: case 12: eth = 0x0800; o = 0; break;  // raw IPv4
      case 0: o = 4; eth = 0x0800; break;                        // BSD loopback
      default: ++stats.non_ip; return;
    }
    if (eth != 0x0800 || o + 20 > n || (p[o] >> 4) != 4) { ++stats.non_ip; return; }
    const size_t ihl = size_t(p[o] & 0x0F) * 4;
    const uint16_t frag = uint16_t(p[o + 6] << 8 | p[o + 7]);
    if (frag & 0x3FFF) { ++stats.fragments; return; }
    if (p[o + 9] != 17 || o + ihl + 8 > n) return;  // UDP only
    ++stats.udp;
    const uint8_t* ip = p + o;
    const uint8_t* udp = ip + ihl;
    const size_t ulen = std::min<size_t>(uint16_t(udp[4] << 8 | udp[5]), n - (o + ihl));
    if (ulen < 8 + 20) return;
    mold(udp + 8, ulen - 8, ns, ip + 16, udp + 2);
  }

  void mold(const uint8_t* p, size_t n, uint64_t ns, const uint8_t* dst_ip, const uint8_t* dst_port) {
    const uint64_t seq = be64(p + 10);
    const uint16_t count = be16(p + 18);
    ++stats.mold;
    std::string key(reinterpret_cast<const char*>(p), 10);
    key.append(reinterpret_cast<const char*>(dst_ip), 4);
    key.append(reinterpret_cast<const char*>(dst_port), 2);
    auto it = streams_.find(key);
    if (it == streams_.end()) it = streams_.emplace(key, Stream{0, uint32_t(streams_.size()), false}).first;
    Stream& s = it->second;
    const uint32_t stream_id = s.id;
    if (count == 0) { ++stats.heartbeats; if (!s.started) { s.next = seq; s.started = true; } return; }
    if (count == 0xFFFF) { ++stats.end_of_session; return; }
    if (!s.started) { s.next = seq; s.started = true; }
    // First message's ITCH timestamp (for placing the event on the map).
    uint64_t first_ts = 0;
    if (n >= 20 + 2 + 11) first_ts = be48(p + 20 + 2 + off::kTs);
    if (seq > s.next) {
      ++stats.gaps;
      stats.missing += seq - s.next;
      if (gaps.size() < kMaxGaps) gaps.push_back({ns, first_ts, s.next, seq - s.next, stream_id, 0});
      s.next = seq;
    }
    uint64_t q = seq;
    size_t o = 20;
    uint32_t emitted = 0;
    for (uint32_t i = 0; i < count && o + 2 <= n; ++i) {
      const uint16_t len = be16(p + o);
      if (o + 2 + len > n) { ++stats.truncated; break; }
      if (q >= s.next) {  // new message: forward it; older ones are retransmissions
        out_->insert(out_->end(), p + o, p + o + 2 + len);
        ++stats.messages;
        ++emitted;
        s.next = q + 1;
      } else {
        ++stats.duplicate_messages;
      }
      ++q;
      o += 2 + len;
    }
    if (emitted == 0 && count) ++stats.duplicates;
    if (emitted) {
      for (int w = 0; w < 2; ++w) {
        Bucket& b = buckets_[w][ns / kWindows[w]];
        if (!b.messages) b.itch_ts = first_ts;
        b.messages += emitted;
      }
    }
  }

  void top_bursts(int w) {
    std::vector<std::pair<uint64_t, Bucket>> v(buckets_[w].begin(), buckets_[w].end());
    const size_t k = std::min(kTopBursts, v.size());
    std::partial_sort(v.begin(), v.begin() + std::ptrdiff_t(k), v.end(),
                      [](const auto& a, const auto& b) { return a.second.messages > b.second.messages; });
    for (size_t i = 0; i < k; ++i)
      bursts.push_back({v[i].first * kWindows[w], v[i].second.itch_ts, uint32_t(kWindows[w]), v[i].second.messages});
  }

  struct Iface { uint32_t linktype = 1; double tick_ns = 1000; };
  enum State { kStart, kPcap, kNg } state_ = kStart;
  std::vector<uint8_t>* out_;
  std::vector<uint8_t> buf_;
  std::vector<Iface> ifaces_;
  std::unordered_map<std::string, Stream> streams_;
  std::unordered_map<uint64_t, Bucket> buckets_[2];
  bool swap_ = false;
  uint32_t linktype_ = 1;
};

// Packs a day file into a MoldUDP64-over-UDP capture (classic pcap, Ethernet, ns timestamps):
// `per_packet` messages per packet, packets [drop_from, drop_from + drop_count) of every
// `drop_every` packets are lost, and every `dup_every`-th packet is sent twice. For tests and
// the capture demo.
struct CaptureGenConfig {
  uint32_t per_packet = 8;
  uint32_t drop_every = 5000, drop_count = 2;
  uint32_t dup_every = 7000;
};
inline std::vector<uint8_t> make_capture(const std::vector<uint8_t>& day, const CaptureGenConfig& cfg,
                                         uint64_t* dropped_messages = nullptr) {
  std::vector<uint8_t> pc;
  auto put32 = [&](uint32_t v) { pc.insert(pc.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); };
  auto put16 = [&](uint16_t v) { pc.insert(pc.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 2); };
  put32(0xa1b23c4d); put16(2); put16(4); put32(0); put32(0); put32(65535); put32(1);
  const uint64_t day0 = 1577682000ull * kNsPerSec;  // 2019-12-30 00:00 New York, as epoch ns
  uint64_t seq = 1, pkt = 0, dropped = 0;
  size_t i = 0;
  std::vector<uint8_t> payload;
  while (i + 2 <= day.size()) {
    payload.clear();
    const uint64_t first_seq = seq;
    uint32_t count = 0;
    uint64_t ts = 0;
    while (count < cfg.per_packet && i + 2 <= day.size()) {
      const uint16_t len = be16(day.data() + i);
      if (i + 2 + len > day.size()) { i = day.size(); break; }
      if (count == 0) ts = be48(day.data() + i + 2 + off::kTs);
      payload.insert(payload.end(), day.begin() + std::ptrdiff_t(i), day.begin() + std::ptrdiff_t(i + 2 + len));
      i += 2 + len;
      ++count;
      ++seq;
    }
    if (!count) break;
    ++pkt;
    const bool drop = cfg.drop_every && (pkt % cfg.drop_every) < cfg.drop_count && pkt > cfg.drop_every;
    if (drop) { dropped += count; continue; }
    const int copies = (cfg.dup_every && pkt % cfg.dup_every == 0) ? 2 : 1;
    for (int c = 0; c < copies; ++c) {
      const uint32_t mold_len = 20 + uint32_t(payload.size());
      const uint32_t udp_len = 8 + mold_len, ip_len = 20 + udp_len, frame = 14 + ip_len;
      const uint64_t wire = day0 + ts + 3000 + uint64_t(c) * 50000;  // ~3 us after the matching engine
      put32(uint32_t(wire / kNsPerSec)); put32(uint32_t(wire % kNsPerSec)); put32(frame); put32(frame);
      const uint8_t eth[14] = {0x01, 0x00, 0x5e, 0x00, 0x00, 0x01, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x08, 0x00};
      pc.insert(pc.end(), eth, eth + 14);
      uint8_t ip[20] = {0x45, 0, uint8_t(ip_len >> 8), uint8_t(ip_len), 0, 0, 0x40, 0, 64, 17, 0, 0, 10, 0, 0, 1, 233, 54, 12, 111};
      pc.insert(pc.end(), ip, ip + 20);
      uint8_t udp[8] = {0x6f, 0x8a, 0x6f, 0x8a, uint8_t(udp_len >> 8), uint8_t(udp_len), 0, 0};  // port 28554
      pc.insert(pc.end(), udp, udp + 8);
      const char session[10] = {'0', '0', '0', '0', '0', '6', '9', '4', '2', '0'};
      pc.insert(pc.end(), session, session + 10);
      uint8_t hdr[10];
      put_be64(hdr, first_seq);
      put_be16(hdr + 8, uint16_t(count));
      pc.insert(pc.end(), hdr, hdr + 10);
      pc.insert(pc.end(), payload.begin(), payload.end());
    }
  }
  if (dropped_messages) *dropped_messages = dropped;
  return pc;
}

}  // namespace tickmap
