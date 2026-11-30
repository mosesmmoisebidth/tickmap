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

}  // namespace tickmap
