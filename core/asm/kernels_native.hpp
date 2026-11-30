// Runtime dispatch to the hand-written x86-64 kernels (core/asm/*.S) when the CPU has AVX2.
#pragma once
#include <cstdint>

#include "../simd.hpp"

#if defined(TICKMAP_HAVE_ASM)
extern "C" void tm_halve_u32_avx2(uint32_t* dst, const uint32_t* src, uint64_t n);
#endif

namespace tickmap::native {

inline bool has_avx2() {
#if defined(TICKMAP_HAVE_ASM)
  static const bool v = __builtin_cpu_supports("avx2");
  return v;
#else
  return false;
#endif
}

inline void halve_u32(uint32_t* dst, const uint32_t* src, uint32_t n) {
#if defined(TICKMAP_HAVE_ASM)
  if (has_avx2()) { tm_halve_u32_avx2(dst, src, n); return; }
#endif
  simd::halve_u32(dst, src, n);
}

}  // namespace tickmap::native
