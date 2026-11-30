// NASDAQ TotalView-ITCH 5.0 wire format: big-endian loads, message sizes and field offsets.
//
// Day files ("BinaryFILE") are a sequence of [u16 big-endian length][message]. Every message
// starts with an 11-byte header: type (1), stock locate (2), tracking number (2), timestamp
// (6, nanoseconds since midnight). Offsets below are from the first byte of the message
// (the type byte), straight from the 5.0 specification.
#pragma once
#include <cstdint>
#include <cstring>

namespace tickmap {

inline uint16_t be16(const uint8_t* p) { return uint16_t(uint16_t(p[0]) << 8 | p[1]); }
inline uint32_t be32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline uint64_t be64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, 8);
  return __builtin_bswap64(v);
}
inline uint64_t be48(const uint8_t* p) { return uint64_t(be16(p)) << 32 | be32(p + 2); }

inline void put_be16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline void put_be32(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
inline void put_be64(uint8_t* p, uint64_t v) { v = __builtin_bswap64(v); std::memcpy(p, &v, 8); }
inline void put_be48(uint8_t* p, uint64_t v) { put_be16(p, uint16_t(v >> 32)); put_be32(p + 2, uint32_t(v)); }

namespace off {
constexpr int kType = 0, kLocate = 1, kTrack = 3, kTs = 5, kBody = 11;
}

// Size of each message (type byte included), 0 = not a 5.0 message type.
struct MsgSizes {
  uint8_t v[256] = {};
  constexpr MsgSizes() {
    v['S'] = 12; v['R'] = 39; v['H'] = 25; v['Y'] = 20; v['L'] = 26; v['V'] = 35; v['W'] = 12;
    v['K'] = 28; v['J'] = 35; v['h'] = 21; v['A'] = 36; v['F'] = 40; v['E'] = 31; v['C'] = 36;
    v['X'] = 23; v['D'] = 19; v['U'] = 35; v['P'] = 44; v['Q'] = 40; v['B'] = 19; v['I'] = 50;
    v['N'] = 20; v['O'] = 48;
  }
};
inline constexpr MsgSizes kMsgSize{};

inline const char* msg_name(char t) {
  switch (t) {
    case 'S': return "System Event";
    case 'R': return "Stock Directory";
    case 'H': return "Stock Trading Action";
    case 'Y': return "Reg SHO Restriction";
    case 'L': return "Market Participant Position";
    case 'V': return "MWCB Decline Level";
    case 'W': return "MWCB Status";
    case 'K': return "IPO Quoting Period Update";
    case 'J': return "LULD Auction Collar";
    case 'h': return "Operational Halt";
    case 'A': return "Add Order";
    case 'F': return "Add Order (MPID)";
    case 'E': return "Order Executed";
    case 'C': return "Order Executed With Price";
    case 'X': return "Order Cancel";
    case 'D': return "Order Delete";
    case 'U': return "Order Replace";
    case 'P': return "Trade (Non-Cross)";
    case 'Q': return "Cross Trade";
    case 'B': return "Broken Trade";
    case 'I': return "NOII";
    case 'N': return "Retail Price Improvement";
    case 'O': return "Direct Listing Price Discovery";
    default: return "Unknown";
  }
}

struct Header {
  char type;
  uint16_t locate;
  uint16_t track;
  uint64_t ts;
};
inline Header header(const uint8_t* m) {
  return {char(m[0]), be16(m + off::kLocate), be16(m + off::kTrack), be48(m + off::kTs)};
}

// Field offsets of the messages the order book and the statistics read.
namespace add { constexpr int kRef = 11, kSide = 19, kShares = 20, kStock = 24, kPrice = 32, kMpid = 36; }
namespace exe { constexpr int kRef = 11, kShares = 19, kMatch = 23, kPrintable = 31, kPrice = 32; }
namespace cxl { constexpr int kRef = 11, kShares = 19; }
namespace del { constexpr int kRef = 11; }
namespace rep { constexpr int kOld = 11, kNew = 19, kShares = 27, kPrice = 31; }
namespace trd { constexpr int kRef = 11, kSide = 19, kShares = 20, kStock = 24, kPrice = 32, kMatch = 36; }
namespace crs { constexpr int kShares = 11, kStock = 19, kPrice = 27, kMatch = 31, kType = 39; }
namespace brk { constexpr int kMatch = 11; }
namespace dir {  // R: stock directory
constexpr int kStock = 11, kMarketCat = 19, kFinStatus = 20, kRoundLot = 21, kRoundLotsOnly = 25,
              kIssueClass = 26, kIssueSub = 27, kAuth = 29, kShortSale = 30, kIpo = 31, kLuldTier = 32,
              kEtp = 33, kEtpLev = 34, kInverse = 38;
}

// Prices are Price(4): unsigned 32-bit, 4 implied decimals.
constexpr double kPriceScale = 1e-4;
constexpr uint64_t kNsPerSec = 1'000'000'000ull;

// Copies the 8-byte space-padded symbol into out (null-terminated, trailing spaces dropped).
inline void symbol(const uint8_t* p, char out[9]) {
  int n = 8;
  while (n > 0 && p[n - 1] == ' ') --n;
  std::memcpy(out, p, size_t(n));
  out[n] = 0;
}

}  // namespace tickmap
