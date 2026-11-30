// Streaming framer: turns arbitrary byte chunks (a decompressor's output) into whole messages.
// A message split across two chunks is reassembled in a small carry buffer, so chunk
// boundaries can fall anywhere, including inside the 2-byte length prefix.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "itch.hpp"

namespace tickmap {

class Framer {
 public:
  // Calls on_msg(const uint8_t* msg, uint16_t len) for every complete message.
  // Returns the number of messages delivered from this chunk.
  template <class F>
  uint64_t feed(const uint8_t* p, size_t n, F&& on_msg) {
    uint64_t count = 0;
    size_t i = 0;
    bytes_ += n;
    if (carry_len_) {  // finish the message left over from the previous chunk
      while (carry_len_ < 2 && i < n) carry_[carry_len_++] = p[i++];
      if (carry_len_ < 2) return 0;
      const size_t need = size_t(2) + be16(carry_);
      const size_t take = need - carry_len_ <= n - i ? need - carry_len_ : n - i;
      std::memcpy(carry_ + carry_len_, p + i, take);
      carry_len_ += take;
      i += take;
      if (carry_len_ < need) return 0;
      on_msg(static_cast<const uint8_t*>(carry_ + 2), uint16_t(need - 2));
      ++count;
      carry_len_ = 0;
    }
    // Hot loop: every message is [u16 len][len bytes]; nothing is copied.
    while (i + 2 <= n) {
      const size_t len = be16(p + i);
      if (i + 2 + len > n) break;
      on_msg(p + i + 2, uint16_t(len));
      i += 2 + len;
      ++count;
    }
    carry_len_ = n - i;  // at most 2 + 65535 bytes, the carry buffer is sized for that
    std::memcpy(carry_, p + i, carry_len_);
    return count;
  }

  // Same framing, delivered in batches of up to kBatch message pointers:
  // on_batch(const uint8_t* const* msgs, uint32_t count). Enables apply_batch prefetching.
  static constexpr uint32_t kBatch = 16;
  template <class F>
  uint64_t feed_batched(const uint8_t* p, size_t n, F&& on_batch) {
    const uint8_t* batch[kBatch];
    uint32_t k = 0;
    const uint64_t count = feed(p, n, [&](const uint8_t* m, uint16_t) {
      if (m >= carry_ && m < carry_ + sizeof(carry_)) {  // the reassembled message lives in carry_: run it alone
        if (k) { on_batch(batch, k); k = 0; }
        on_batch(&m, 1);
        return;
      }
      batch[k++] = m;
      if (k == kBatch) { on_batch(batch, k); k = 0; }
    });
    if (k) on_batch(batch, k);
    return count;
  }

  size_t pending() const { return carry_len_; }
  uint64_t bytes() const { return bytes_; }
  void reset() { carry_len_ = 0; bytes_ = 0; }

 private:
  uint8_t carry_[2 + 65536];
  size_t carry_len_ = 0;
  uint64_t bytes_ = 0;
};

}  // namespace tickmap
