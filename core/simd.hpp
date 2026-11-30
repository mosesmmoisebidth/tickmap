// SIMD kernels for the time pyramids: WebAssembly SIMD128 in the browser, SSE2 natively,
// scalar otherwise. (core/asm/ has hand-written versions: WebAssembly text and x86-64.)
#pragma once
#include <cstdint>

#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace tickmap::simd {

#if defined(__wasm_simd128__)
constexpr uint32_t kVector = 1;  // wasm simd128

inline void add_u32(uint32_t* d, const uint32_t* s, uint32_t n) {
  uint32_t i = 0;
  for (; i + 4 <= n; i += 4) wasm_v128_store(d + i, wasm_i32x4_add(wasm_v128_load(d + i), wasm_v128_load(s + i)));
  for (; i < n; ++i) d[i] += s[i];
}
// d[i] = s[2i] + s[2i+1]: two loads, deinterleave the even and odd lanes, one add.
inline void halve_u32(uint32_t* d, const uint32_t* s, uint32_t n) {
  uint32_t i = 0;
  for (; i + 4 <= n; i += 4) {
    const v128_t a = wasm_v128_load(s + 2 * i), b = wasm_v128_load(s + 2 * i + 4);
    wasm_v128_store(d + i, wasm_i32x4_add(wasm_i32x4_shuffle(a, b, 0, 2, 4, 6), wasm_i32x4_shuffle(a, b, 1, 3, 5, 7)));
  }
  for (; i < n; ++i) d[i] = s[2 * i] + s[2 * i + 1];
}

#elif defined(__SSE2__) || defined(_M_X64)
constexpr uint32_t kVector = 2;  // sse2

inline void add_u32(uint32_t* d, const uint32_t* s, uint32_t n) {
  uint32_t i = 0;
  for (; i + 4 <= n; i += 4) {
    const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(d + i));
    const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i), _mm_add_epi32(a, b));
  }
  for (; i < n; ++i) d[i] += s[i];
}
inline void halve_u32(uint32_t* d, const uint32_t* s, uint32_t n) {
  uint32_t i = 0;
  for (; i + 4 <= n; i += 4) {
    const __m128 a = _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 2 * i)));
    const __m128 b = _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 2 * i + 4)));
    const __m128i even = _mm_castps_si128(_mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0)));
    const __m128i odd = _mm_castps_si128(_mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i), _mm_add_epi32(even, odd));
  }
  for (; i < n; ++i) d[i] = s[2 * i] + s[2 * i + 1];
}

#else
constexpr uint32_t kVector = 0;
inline void add_u32(uint32_t* d, const uint32_t* s, uint32_t n) { for (uint32_t i = 0; i < n; ++i) d[i] += s[i]; }
inline void halve_u32(uint32_t* d, const uint32_t* s, uint32_t n) { for (uint32_t i = 0; i < n; ++i) d[i] = s[2 * i] + s[2 * i + 1]; }
#endif

// Interleaved bins (c categories per bin): rows 2i and 2i+1 summed into row i.
inline void halve_strided_u32(uint32_t* d, const uint32_t* s, uint32_t n, uint32_t c) {
  for (uint32_t i = 0; i < n; ++i)
    for (uint32_t k = 0; k < c; ++k) d[i * c + k] = s[2 * i * c + k] + s[(2 * i + 1) * c + k];
}

}  // namespace tickmap::simd
