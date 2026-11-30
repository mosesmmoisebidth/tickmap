// Hand-written x86-64 AVX2 kernel for the zoom pyramid (the native twin of kernels.wat).
//
//   void tm_halve_u32_avx2(uint32_t* dst, const uint32_t* src, uint64_t n)
//   dst[i] = src[2i] + src[2i+1] for i in [0, n)
//
// Per iteration: two 256-bit loads (16 inputs), vphaddd adds neighbour pairs inside each
// 128-bit lane, vpermq puts the four 64-bit halves back in order, one 256-bit store
// (8 outputs). Works with both calling conventions (Win64: rcx, rdx, r8; System V: rdi,
// rsi, rdx) and only touches volatile registers. Callers must check for AVX2 first.
        .intel_syntax noprefix
        .text
        .globl  tm_halve_u32_avx2
#if !defined(_WIN32) && !defined(__APPLE__)
        .type   tm_halve_u32_avx2, @function
#endif
tm_halve_u32_avx2:
#if defined(_WIN32)
        mov     r10, rcx                // dst
        mov     r11, rdx                // src
        mov     rax, r8                 // n
#else
        mov     r10, rdi
        mov     r11, rsi
        mov     rax, rdx
#endif
        xor     ecx, ecx                // i = 0
        mov     rdx, rax
        and     rdx, -8                 // n rounded down to a multiple of 8
        jz      .Ltail
.Lvec:
        vmovdqu ymm0, [r11 + rcx*8]       // src[2i .. 2i+7]
        vmovdqu ymm1, [r11 + rcx*8 + 32]  // src[2i+8 .. 2i+15]
        vphaddd ymm0, ymm0, ymm1          // [a01 a23 b01 b23 | a45 a67 b45 b67]
        vpermq  ymm0, ymm0, 0xD8          // [a01 a23 a45 a67 | b01 b23 b45 b67]
        vmovdqu [r10 + rcx*4], ymm0
        add     rcx, 8
        cmp     rcx, rdx
        jb      .Lvec
.Ltail:
        cmp     rcx, rax
        jae     .Ldone
        mov     r9d, [r11 + rcx*8]
        add     r9d, [r11 + rcx*8 + 4]
        mov     [r10 + rcx*4], r9d
        inc     rcx
        jmp     .Ltail
.Ldone:
        vzeroupper
        ret

#if defined(__ELF__)
        .section .note.GNU-stack,"",@progbits
#endif
