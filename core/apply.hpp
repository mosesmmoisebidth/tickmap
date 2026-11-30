// Applies one raw ITCH message to the books and reports top-of-book changes.
#pragma once
#include "book.hpp"
#include "itch.hpp"

namespace tickmap {

// Returns the stock locate whose book changed, or -1 if no book changed. For executes,
// cancels, deletes and replaces the locate stored with the order wins over the header.
inline int apply_message(Books& books, const uint8_t* m) {
  uint16_t loc = be16(m + off::kLocate);
  switch (m[0]) {
    case 'A':
      return books.add(loc, be64(m + add::kRef), m[add::kSide], be32(m + add::kShares), be32(m + add::kPrice)) ? loc : -1;
    case 'F': {
      uint32_t mpid;
      std::memcpy(&mpid, m + add::kMpid, 4);
      return books.add(loc, be64(m + add::kRef), m[add::kSide], be32(m + add::kShares), be32(m + add::kPrice), mpid)
                 ? loc : -1;
    }
    case 'E':
    case 'C':
      return books.reduce(be64(m + exe::kRef), be32(m + exe::kShares), true, &loc) ? loc : -1;
    case 'X':
      return books.reduce(be64(m + cxl::kRef), be32(m + cxl::kShares), false, &loc) ? loc : -1;
    case 'D':
      return books.erase(be64(m + del::kRef), &loc) ? loc : -1;
    case 'U':
      return books.replace(be64(m + rep::kOld), be64(m + rep::kNew), be32(m + rep::kShares), be32(m + rep::kPrice), &loc)
                 ? loc : -1;
    default:
      return -1;
  }
}

// Applies a batch of messages with software prefetching: first every order-index slot and
// stock book the batch will touch is requested, then every order record, and only then are
// the messages applied, in order. The misses of a whole batch overlap instead of being paid
// one after another. on_applied(i, locate) runs after each message.
template <class F>
inline void apply_batch(Books& books, const uint8_t* const* msgs, uint32_t n, F&& on_applied) {
  for (uint32_t i = 0; i < n; ++i) {
    const uint8_t* m = msgs[i];
    const uint8_t t = m[0];
    if (t == 'A' || t == 'F' || t == 'E' || t == 'C' || t == 'X' || t == 'D' || t == 'U') books.prefetch_index(be64(m + 11), be16(m + off::kLocate));
  }
  for (uint32_t i = 0; i < n; ++i) {
    const uint8_t t = msgs[i][0];
    if (t == 'E' || t == 'C' || t == 'X' || t == 'D' || t == 'U') books.prefetch_order(be64(msgs[i] + 11));
  }
  for (uint32_t i = 0; i < n; ++i) on_applied(i, apply_message(books, msgs[i]));
}

}  // namespace tickmap
