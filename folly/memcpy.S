/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * __folly_memcpy
 *
 * This implementation of memcpy acts as a memmove: while overlapping copies
 * are undefined in memcpy, in some implementations they're the same function and
 * legacy programs rely on this behavior.
 *
 * For sizes up to 256 all source data is first read into registers and then written:
 * - n <=  16: overlapping movs
 * - n <=  32: overlapping unaligned 16-byte SSE XMM load/stores
 * - n <= 256: overlapping unaligned 32-byte AVX YMM load/stores
 *
 * For larger n:
 * - if dst is 0..n-1 bytes after src, copy backward in 128 byte batches
 * - n >= rep_min: rep movsb, except
 *   - n >= nt_min and the buffers do not overlap: non-temporal stores
 *   - n < loop_max, or dst is 1..avoid_win bytes ahead of src modulo 4096:
 *     the loop below
 *   nt_min and loop_max are only checked above 64 KiB; the constructor never
 *   sets nt_min below 1 MiB.
 * - otherwise a forward loop:
 *   - zmm_lo <= n < zmm_lo + zmm_len and the buffers do not overlap:
 *     64-byte ZMM vectors, 256 bytes per iteration
 *   - n >= align_min and the buffers do not overlap: 32-byte aligned stores,
 *     or the backward loop when n >= 2048 and dst is 1..alias_win bytes
 *     ahead of src modulo 4096 (no CPU enables these today; the code stays
 *     where it is so the measured layout of the other paths does not move)
 *   - else 32-byte YMM vectors, 128 bytes per iteration
 *
 * __folly_memcpy_init picks the parameters for the CPU before main (see the
 * values there). Until it runs (dynamic loading, earlier constructors), and
 * on CPUs without tuned parameters, copies use YMM and rep movsb from 1 KiB;
 * on AMD CPUs without tuned parameters rep movsb starts at 2 KiB and
 * avoid_win is 32.
 */

#if defined(__AVX2__)

#define P_REP_MIN   .L_params+0(%rip)
#define P_LOOP_MAX  .L_params+8(%rip)
#define P_NT_MIN    .L_params+24(%rip)
#define P_ZMM_LO    .L_params+32(%rip)
#define P_ZMM_LEN   .L_params+40(%rip)
#define P_ALIGN_MIN .L_params+48(%rip)
#define P_AVOID_WIN .L_params+56(%rip)
#define P_ALIAS_WIN .L_params+64(%rip)
#define P_FLAGS     .L_params+72(%rip)

// Flags. The ZMM loop uses only zmm16-zmm31, so it needs no vzeroupper.
#define F_PREFETCH_BIT 8  // the non-temporal loop prefetches 2 KiB ahead
#define F_PREFETCH  $F_PREFETCH_BIT

// A build that must not run AVX-512 code sets FOLLY_DISABLE_AVX512 to 1 or
// defines DISABLE_AVX512, as in folly/Portability.h; it gets no ZMM loop.
#if defined(FOLLY_DISABLE_AVX512)
#define FOLLY_MEMCPY_ZMM !FOLLY_DISABLE_AVX512
#elif defined(DISABLE_AVX512)
#define FOLLY_MEMCPY_ZMM 0
#else
#define FOLLY_MEMCPY_ZMM 1
#endif

        .file       "memcpy.S"
        .section    .text,"ax"

        .type       __folly_memcpy_short, @function
__folly_memcpy_short:
        .cfi_startproc

.L_GE1_LE7:
        cmp         $1, %rdx
        je          .L_EQ1

        cmp         $4, %rdx
        jae         .L_GE4_LE7

.L_GE2_LE3:
        movw        (%rsi), %r8w
        movw        -2(%rsi,%rdx), %r9w
        movw        %r8w, (%rdi)
        movw        %r9w, -2(%rdi,%rdx)
        ret

        .align      2
.L_EQ1:
        movb        (%rsi), %r8b
        movb        %r8b, (%rdi)
        ret

        // Aligning the target of a jump to an even address has a measurable
        // speedup in microbenchmarks.
        .align      2
.L_GE4_LE7:
        movl        (%rsi), %r8d
        movl        -4(%rsi,%rdx), %r9d
        movl        %r8d, (%rdi)
        movl        %r9d, -4(%rdi,%rdx)
        ret

        .cfi_endproc
        .size       __folly_memcpy_short, .-__folly_memcpy_short

// memcpy is an alternative entrypoint into the function named __folly_memcpy.
// The compiler is able to call memcpy since the name is global while
// stacktraces will show __folly_memcpy since that is the name of the function.
// This is intended to aid in debugging by making it obvious which version of
// memcpy is being used.
        .align      64
        .globl      __folly_memcpy
        .type       __folly_memcpy, @function

__folly_memcpy:
        .cfi_startproc

        mov         %rdi, %rax    # return: $rdi

        test        %rdx, %rdx
        je          .L_EQ0

        cmp         $8, %rdx
        jb          .L_GE1_LE7

.L_GE8:
        cmp         $32, %rdx
        ja          .L_GE33

.L_GE8_LE32:
        cmp         $16, %rdx
        ja          .L_GE17_LE32

.L_GE8_LE16:
        mov         (%rsi), %r8
        mov         -8(%rsi,%rdx), %r9
        mov         %r8, (%rdi)
        mov         %r9, -8(%rdi,%rdx)
.L_EQ0:
        ret

        .align      2
.L_GE17_LE32:
        movdqu      (%rsi), %xmm0
        movdqu      -16(%rsi,%rdx), %xmm1
        movdqu      %xmm0, (%rdi)
        movdqu      %xmm1, -16(%rdi,%rdx)
        ret

        .align      2
.L_GE193_LE256:
        vmovdqu     %ymm3, 96(%rdi)
        vmovdqu     %ymm4, -128(%rdi,%rdx)

.L_GE129_LE192:
        vmovdqu     %ymm2, 64(%rdi)
        vmovdqu     %ymm5, -96(%rdi,%rdx)

.L_GE65_LE128:
        vmovdqu     %ymm1, 32(%rdi)
        vmovdqu     %ymm6, -64(%rdi,%rdx)

.L_GE33_LE64:
        vmovdqu     %ymm0, (%rdi)
        vmovdqu     %ymm7, -32(%rdi,%rdx)

        vzeroupper
        ret

        .align      2
.L_GE33:
        cmp         $256, %rdx
        ja          .L_GT256

.L_GT32:
        vmovdqu     (%rsi), %ymm0
        vmovdqu     -32(%rsi,%rdx), %ymm7

        cmp         $64, %rdx
        jbe         .L_GE33_LE64

        vmovdqu     32(%rsi), %ymm1
        vmovdqu     -64(%rsi,%rdx), %ymm6

        cmp         $128, %rdx
        jbe         .L_GE65_LE128

        vmovdqu     64(%rsi), %ymm2
        vmovdqu     -96(%rsi,%rdx), %ymm5

        cmp         $192, %rdx
        jbe         .L_GE129_LE192

        vmovdqu     96(%rsi), %ymm3
        vmovdqu     -128(%rsi,%rdx), %ymm4

        cmp         $256, %rdx
        jbe         .L_GE193_LE256

        .align      16
.L_GT256:
        // rep_min first: on Zen 5 (EPYC 9D25), rep movsb from L2 ran up to
        // 35% slower when the overlap check came before this compare, and on
        // Intel (Xeon 8339HC) rep movsb was 1-3% slower from L1 with one
        // more branch before it.
        cmp         P_REP_MIN, %rdx
        jae         .L_GE_REP_MIN
        cmp         $1024, %rdx
        jae         .L_GE1024

        // 256 < n < 1024: the same instructions as before the CPU-specific
        // parameters, for every CPU.
        cmp         %rdi, %rsi
        jae         .L_LOOP_YMM         # src >= dst: copy forward
        lea         (%rsi,%rdx), %r10
        cmp         %rdi, %r10
        ja          .L_OVERLAP_BWD      # dst is 1..n-1 bytes after src

        // Forward copy, 128 bytes per iteration; the remaining 0..127 bytes
        // are copied by the code for short copies.
.L_LOOP_YMM:
        mov         %rdx, %rcx
        vmovdqu     -32(%rsi,%rdx), %ymm4
        xor         %r8, %r8            # r8 is the length that has been copied
        shr         $7, %rcx            # rcx = n/128
        shl         $7, %rcx            # rcx is the length that should be copied by the loop

        .p2align    6                   # as before the CPU-specific parameters
.L_LOOP_YMM_BODY:
        vmovdqu     (%rsi,%r8), %ymm0
        vmovdqu     32(%rsi,%r8), %ymm1
        vmovdqu     64(%rsi,%r8), %ymm2
        vmovdqu     96(%rsi,%r8), %ymm3
        vmovdqu     %ymm0, (%rdi,%r8)
        vmovdqu     %ymm1, 32(%rdi,%r8)
        vmovdqu     %ymm2, 64(%rdi,%r8)
        vmovdqu     %ymm3, 96(%rdi,%r8)
        add         $128, %r8
        cmp         %rcx, %r8
        jb          .L_LOOP_YMM_BODY

        mov         %rdx, %rcx          # rcx is the original length n
        sub         %r8, %rdx           # rdx is the tail length
        cmp         $32, %rdx
        jbe         .L_TAIL_LE32
        add         %r8, %rsi           # rsi is the tail of src
        add         %r8, %rdi           # rdi is the tail of dst
        jmp         .L_GT32

.L_TAIL_LE32:
        vmovdqu     %ymm4, -32(%rdi,%rcx)
        vzeroupper
        ret

.L_GE1024:
        mov         %rdi, %rcx
        sub         %rsi, %rcx          # rcx = dst - src
        cmp         %rdx, %rcx
        jb          .L_OVERLAP_BWD      # dst is 0..n-1 bytes after src

        // Forward copy of n > 256 bytes; rcx = dst - src.
.L_LOOP:
        mov         %rdx, %r8
        sub         P_ZMM_LO, %r8
        cmp         P_ZMM_LEN, %r8
        jb          .L_ZMM              # n is in [zmm_lo, zmm_lo + zmm_len)
        cmp         P_ALIGN_MIN, %rdx
        jae         .L_LOOP_ALIGNED
        jmp         .L_LOOP_YMM


.L_GE_REP_MIN:
        mov         %rdi, %rcx
        sub         %rsi, %rcx          # rcx = dst - src
        cmp         %rdx, %rcx
        jb          .L_OVERLAP_BWD      # dst is 0..n-1 bytes after src
        // Few parameter loads on the way to rep movsb: on Zen 5 (EPYC 9D25)
        // rep movsb from L2 ran up to 35% slower with four or more of them.
        // loop_max and nt_min are only checked above 64 KiB.
        cmp         $65536, %rdx
        ja          .L_GT64K

        // On AMD rep movsb is slow when dst is 1..32 bytes ahead of src
        // modulo 4096: up to 17x on Zen 4c (EPYC 9D64), about 2x on Zen 4
        // (Genoa) and 1.4-1.9x on Zen 5 (EPYC 9D25). No Zen generation
        // through Zen 5 fixes it; glibc avoids rep movsb on all of Zen 3 and
        // later partly for this reason (glibc BZ #30994). On Intel (Xeon
        // 8339HC, Cooper Lake) the loop is slower than rep movsb for these
        // copies, so the window is 32 on AMD and 0 elsewhere.
.L_REP_AVOID:
        lea         -1(%rcx), %r8
        and         $4095, %r8d         # r8 = (dst - src - 1) mod 4096
        cmp         P_AVOID_WIN, %r8
        jb          .L_LOOP

.L_REP_MOVSB:
        mov         %rdx, %rcx
        rep movsb
        ret

.L_GT64K:
        cmp         P_NT_MIN, %rdx
        jae         .L_NT
        cmp         P_LOOP_MAX, %rdx
        jb          .L_LOOP
        jmp         .L_REP_AVOID

        // Forward copy with 32-byte aligned stores, 128 bytes per iteration,
        // when the buffers do not overlap. Unaligned 32-byte stores that cross
        // a cache line cost two stores on Intel, which halves the loop's speed
        // from L1. The first 32 and the last 128 bytes are loaded first and
        // stored last with unaligned stores.
.L_LOOP_ALIGNED:
        mov         %rcx, %r8
        neg         %r8                 # r8 = src - dst
        cmp         %rdx, %r8
        jb          .L_LOOP_YMM         # src is less than n bytes after dst
        cmp         $2048, %rdx
        jb          .L_LOOP_ALIGNED_FWD

        // A forward loop stalls on 4 KiB aliasing when dst is a little ahead
        // of src modulo 4096 (Intel; the window is 0 elsewhere), so copy
        // backward instead. Below 2 KiB the backward loop is slower.
        lea         -1(%rcx), %r8
        and         $4095, %r8d         # r8 = (dst - src - 1) mod 4096
        cmp         P_ALIAS_WIN, %r8
        jb          .L_OVERLAP_BWD

.L_LOOP_ALIGNED_FWD:
        lea         (%rdi,%rdx), %r9    # r9 = end of dst
        vmovdqu     (%rsi), %ymm4
        vmovdqu     -128(%rsi,%rdx), %ymm5
        vmovdqu     -96(%rsi,%rdx), %ymm6
        vmovdqu     -64(%rsi,%rdx), %ymm7
        vmovdqu     -32(%rsi,%rdx), %ymm8
        mov         %rdi, %rcx
        or          $31, %rcx
        inc         %rcx                # rcx = dst rounded up to 32
        sub         %rdi, %rcx          # rcx = 1..32
        add         %rcx, %rsi
        add         %rcx, %rdi
        lea         -128(%r9), %r10     # the loop stores below r10 + 128

        .align      32
.L_LOOP_ALIGNED_BODY:
        vmovdqu     (%rsi), %ymm0
        vmovdqu     32(%rsi), %ymm1
        vmovdqu     64(%rsi), %ymm2
        vmovdqu     96(%rsi), %ymm3
        sub         $-128, %rsi
        vmovdqa     %ymm0, (%rdi)
        vmovdqa     %ymm1, 32(%rdi)
        vmovdqa     %ymm2, 64(%rdi)
        vmovdqa     %ymm3, 96(%rdi)
        sub         $-128, %rdi
        cmp         %r10, %rdi
        jb          .L_LOOP_ALIGNED_BODY

        vmovdqu     %ymm4, (%rax)       # rax = the original dst
        vmovdqu     %ymm5, -128(%r9)
        vmovdqu     %ymm6, -96(%r9)
        vmovdqu     %ymm7, -64(%r9)
        vmovdqu     %ymm8, -32(%r9)
        vzeroupper
        ret

        // 64-byte vectors, n > 256.
.L_ZMM:
        mov         %rcx, %r8
        neg         %r8                 # r8 = src - dst
        cmp         %rdx, %r8
        jb          .L_LOOP_YMM         # src is less than n bytes after dst
#if FOLLY_MEMCPY_ZMM
        jmp         .L_ZMM_LOOP
#else
        jmp         .L_LOOP_YMM
#endif
        // Keeps the code below at the address it was measured at, from when
        // the ZMM loop was here.
        .skip       148, 0xcc

        // Forward copy with non-temporal stores to a 64-byte aligned
        // destination, 256 bytes per iteration, when the buffers do not
        // overlap. The first 64 and the last 256 bytes use ordinary stores.
.L_NT:
        mov         %rcx, %r8
        neg         %r8                 # r8 = src - dst
        cmp         %rdx, %r8
        jb          .L_REP_AVOID        # src is less than n bytes after dst
        lea         (%rsi,%rdx), %r10   # r10 = end of src
        lea         (%rdi,%rdx), %r11   # r11 = end of dst
        lea         64(%rdi), %rcx
        and         $-64, %rcx
        sub         %rdi, %rcx          # rcx = 1..64 bytes to the aligned dst

        vmovdqu     (%rsi), %ymm0
        vmovdqu     32(%rsi), %ymm1
        vmovdqu     %ymm0, (%rdi)
        vmovdqu     %ymm1, 32(%rdi)
        add         %rcx, %rsi
        add         %rcx, %rdi
        sub         %rcx, %rdx
        testb       F_PREFETCH, P_FLAGS
        jnz         .L_NT_YMM_PF_BODY

        .align      16
.L_NT_YMM_BODY:
        vmovdqu     (%rsi), %ymm0
        vmovdqu     32(%rsi), %ymm1
        vmovdqu     64(%rsi), %ymm2
        vmovdqu     96(%rsi), %ymm3
        vmovdqu     128(%rsi), %ymm4
        vmovdqu     160(%rsi), %ymm5
        vmovdqu     192(%rsi), %ymm6
        vmovdqu     224(%rsi), %ymm7
        vmovntdq    %ymm0, (%rdi)
        vmovntdq    %ymm1, 32(%rdi)
        vmovntdq    %ymm2, 64(%rdi)
        vmovntdq    %ymm3, 96(%rdi)
        vmovntdq    %ymm4, 128(%rdi)
        vmovntdq    %ymm5, 160(%rdi)
        vmovntdq    %ymm6, 192(%rdi)
        vmovntdq    %ymm7, 224(%rdi)
        add         $256, %rsi
        add         $256, %rdi
        sub         $256, %rdx
        cmp         $256, %rdx
        ja          .L_NT_YMM_BODY

        jmp         .L_NT_TAIL

        .align      16
.L_NT_YMM_PF_BODY:
        prefetcht0  2048(%rsi)
        prefetcht0  2112(%rsi)
        prefetcht0  2176(%rsi)
        prefetcht0  2240(%rsi)
        vmovdqu     (%rsi), %ymm0
        vmovdqu     32(%rsi), %ymm1
        vmovdqu     64(%rsi), %ymm2
        vmovdqu     96(%rsi), %ymm3
        vmovdqu     128(%rsi), %ymm4
        vmovdqu     160(%rsi), %ymm5
        vmovdqu     192(%rsi), %ymm6
        vmovdqu     224(%rsi), %ymm7
        vmovntdq    %ymm0, (%rdi)
        vmovntdq    %ymm1, 32(%rdi)
        vmovntdq    %ymm2, 64(%rdi)
        vmovntdq    %ymm3, 96(%rdi)
        vmovntdq    %ymm4, 128(%rdi)
        vmovntdq    %ymm5, 160(%rdi)
        vmovntdq    %ymm6, 192(%rdi)
        vmovntdq    %ymm7, 224(%rdi)
        add         $256, %rsi
        add         $256, %rdi
        sub         $256, %rdx
        cmp         $256, %rdx
        ja          .L_NT_YMM_PF_BODY

.L_NT_TAIL:
        sfence
        vmovdqu     -256(%r10), %ymm0
        vmovdqu     -224(%r10), %ymm1
        vmovdqu     -192(%r10), %ymm2
        vmovdqu     -160(%r10), %ymm3
        vmovdqu     -128(%r10), %ymm4
        vmovdqu     -96(%r10), %ymm5
        vmovdqu     -64(%r10), %ymm6
        vmovdqu     -32(%r10), %ymm7
        vmovdqu     %ymm0, -256(%r11)
        vmovdqu     %ymm1, -224(%r11)
        vmovdqu     %ymm2, -192(%r11)
        vmovdqu     %ymm3, -160(%r11)
        vmovdqu     %ymm4, -128(%r11)
        vmovdqu     %ymm5, -96(%r11)
        vmovdqu     %ymm6, -64(%r11)
        vmovdqu     %ymm7, -32(%r11)
        vzeroupper
        ret

        // Keeps the backward loop below at the address it was measured at.
        .skip       16, 0xcc
.L_OVERLAP_BWD:
        # Save last 32 bytes.
        vmovdqu     -32(%rsi, %rdx), %ymm8
        lea         -32(%rdi, %rdx), %r9
        vmovdqu     (%rsi),   %ymm0     # save the first 128 bytes to ymm0/1/2/3
        vmovdqu     32(%rsi), %ymm1
        vmovdqu     64(%rsi), %ymm2
        vmovdqu     96(%rsi), %ymm3
        // %r8 is the end condition for the loop.
        lea         128(%rsi), %r8

        // Align %rdi+%rdx (destination end) to a 32 byte boundary.
        // %rcx = (%rdi + %rdx - 32) & 31
        mov         %r9, %rcx
        and         $31, %rcx
        // Set %rsi & %rdi to the end of the 32 byte aligned range.
        sub         %rcx, %rdx
        add         %rdx, %rsi
        add         %rdx, %rdi

        .align 16
.L_OVERLAP_BWD_ALIGNED_DST_LOOP:
        vmovdqu      -32(%rsi), %ymm4
        vmovdqu      -64(%rsi), %ymm5
        vmovdqu      -96(%rsi), %ymm6
        vmovdqu     -128(%rsi), %ymm7
        sub         $128, %rsi

        vmovdqa     %ymm4,  -32(%rdi)
        vmovdqa     %ymm5,  -64(%rdi)
        vmovdqa     %ymm6,  -96(%rdi)
        vmovdqa     %ymm7, -128(%rdi)
        sub         $128, %rdi

        cmp         %r8, %rsi
        ja          .L_OVERLAP_BWD_ALIGNED_DST_LOOP

        vmovdqu     %ymm0,   (%rax)  // %rax == the original unaligned %rdi
        vmovdqu     %ymm1, 32(%rax)
        vmovdqu     %ymm2, 64(%rax)
        vmovdqu     %ymm3, 96(%rax)
        vmovdqu     %ymm8, (%r9)

        vzeroupper
        ret

        .cfi_endproc
        .size       __folly_memcpy, .-__folly_memcpy

#if FOLLY_MEMCPY_ZMM
// Forward copy of n > 256 bytes with 64-byte vectors, 256 bytes per iteration,
// when the buffers do not overlap. The last 256 bytes are loaded first and
// stored last.
//
// A function of its own so that no other copy runs an AVX-512 instruction:
// BOLT's -trap-avx512 (HHVM's build) writes ud2 over the entry of every
// function it rewrites that contains one, and __folly_memcpy_init then leaves
// this loop off. Global so that tests can check it.
        .align      64
        .globl      __folly_memcpy_zmm
        .type       __folly_memcpy_zmm, @function
__folly_memcpy_zmm:
.L_ZMM_LOOP:
        .cfi_startproc
        vmovdqu64   -256(%rsi,%rdx), %zmm20
        vmovdqu64   -192(%rsi,%rdx), %zmm21
        vmovdqu64   -128(%rsi,%rdx), %zmm22
        vmovdqu64   -64(%rsi,%rdx), %zmm23
        lea         -256(%rdx), %rcx
        xor         %r8d, %r8d

        .align      16
.L_LOOP_ZMM_BODY:
        vmovdqu64   (%rsi,%r8), %zmm16
        vmovdqu64   64(%rsi,%r8), %zmm17
        vmovdqu64   128(%rsi,%r8), %zmm18
        vmovdqu64   192(%rsi,%r8), %zmm19
        vmovdqu64   %zmm16, (%rdi,%r8)
        vmovdqu64   %zmm17, 64(%rdi,%r8)
        vmovdqu64   %zmm18, 128(%rdi,%r8)
        vmovdqu64   %zmm19, 192(%rdi,%r8)
        add         $256, %r8
        cmp         %rcx, %r8
        jb          .L_LOOP_ZMM_BODY

        vmovdqu64   %zmm20, -256(%rdi,%rdx)
        vmovdqu64   %zmm21, -192(%rdi,%rdx)
        vmovdqu64   %zmm22, -128(%rdi,%rdx)
        vmovdqu64   %zmm23, -64(%rdi,%rdx)
        ret
        .cfi_endproc
        .size       __folly_memcpy_zmm, .-__folly_memcpy_zmm
#endif

// Runs before main and picks the copy parameters for the CPU from CPUID and
// XGETBV. Tuned parameters need AVX-512F and AVX-512VL with the OS saving the
// ZMM state, and ERMS; other CPUs keep the defaults above. nt_min is the size
// of one L3 cache (CPUID leaf 4 on Intel, 0x8000001d on AMD) shifted right:
// it scales with the L3 like glibc's non-temporal threshold. On Intel it is
// the whole L3: on a Xeon Gold 6138 (27.5 MiB L3) non-temporal stores at
// 16 MiB were 24% slower than rep movsb, from cache and from L3.
//
// Measured on Xeon 8339HC (Cooper Lake, family 6 model 0x55, which also covers
// Skylake-SP and Cascade Lake), EPYC 9D64 (Zen 4c, family 0x19, the same core
// as Zen 4) and EPYC 9D25 (Zen 5, family 0x1a).
#define INTEL_FLAGS       $F_PREFETCH_BIT
#define INTEL_REP_MIN     $1024
#define INTEL_NT_SHIFT    $0          // only copies that cannot stay in L3
#define ZEN4_FLAGS        $F_PREFETCH_BIT
#define ZEN4_REP_MIN      $16384
#define ZEN4_NT_SHIFT     $1
#define ZEN5_FLAGS        $0
#define ZEN5_REP_MIN      $2048
#define ZEN5_ZMM_LO       $1024
#define ZEN5_ZMM_LEN      $(32768 - 1024)
#define ZEN5_NT_SHIFT     $1

        .type       __folly_memcpy_init, @function
__folly_memcpy_init:
        .cfi_startproc
        push        %rbx
        .cfi_adjust_cfa_offset 8
        .cfi_offset %rbx, -16

        xor         %eax, %eax
        cpuid
        mov         %eax, %r8d          # r8d = highest standard leaf
        mov         $4, %r9d            # r9d = cache parameters leaf
        cmp         $0x68747541, %ebx   # "Auth"
        jne         .L_INIT_NOT_AMD
        cmp         $0x69746e65, %edx   # "enti"
        jne         .L_INIT_DONE
        cmp         $0x444d4163, %ecx   # "cAMD"
        jne         .L_INIT_DONE
        movq        $2048, P_REP_MIN
        movq        $32, P_AVOID_WIN
        mov         $0x8000001d, %r9d
        jmp         .L_INIT_FEATURES

.L_INIT_NOT_AMD:
        cmp         $0x756e6547, %ebx   # "Genu"
        jne         .L_INIT_DONE
        cmp         $0x49656e69, %edx   # "ineI"
        jne         .L_INIT_DONE
        cmp         $0x6c65746e, %ecx   # "ntel"
        jne         .L_INIT_DONE

.L_INIT_FEATURES:
        cmp         $7, %r8d
        jb          .L_INIT_DONE
        mov         $1, %eax
        cpuid
        bt          $27, %ecx           # OSXSAVE
        jnc         .L_INIT_DONE
        mov         %eax, %r10d         # r10d = family
        shr         $8, %r10d
        and         $0xf, %r10d
        mov         %eax, %r11d         # r11d = model
        shr         $4, %r11d
        and         $0xf, %r11d
        cmp         $6, %r10d
        je          .L_INIT_EXT_MODEL
        cmp         $0xf, %r10d
        jne         .L_INIT_FAMILY_DONE
        mov         %eax, %ecx
        shr         $20, %ecx
        and         $0xff, %ecx
        add         %ecx, %r10d
.L_INIT_EXT_MODEL:
        mov         %eax, %ecx
        shr         $12, %ecx
        and         $0xf0, %ecx
        or          %ecx, %r11d
.L_INIT_FAMILY_DONE:

        mov         $7, %eax
        xor         %ecx, %ecx
        cpuid
        and         $0x80010200, %ebx   # AVX-512VL, AVX-512F, ERMS
        cmp         $0x80010200, %ebx
        jne         .L_INIT_DONE
        xor         %ecx, %ecx
        xgetbv
        and         $0xe6, %eax         # SSE, AVX, opmask, ZMM_Hi256, Hi16_ZMM
        cmp         $0xe6, %eax
        jne         .L_INIT_DONE

        cmp         $6, %r10d
        je          .L_INIT_INTEL
        cmp         $0x19, %r10d
        je          .L_INIT_ZEN4
        cmp         $0x1a, %r10d
        jne         .L_INIT_DONE

        movq        ZEN5_REP_MIN, P_REP_MIN
        movq        ZEN5_FLAGS, P_FLAGS
        mov         ZEN5_NT_SHIFT, %r8d
#if FOLLY_MEMCPY_ZMM
        cmpw        $0x0b0f, .L_ZMM_LOOP(%rip)  # ud2: trapped by BOLT
        je          .L_INIT_NT
        movq        ZEN5_ZMM_LO, P_ZMM_LO
        movq        ZEN5_ZMM_LEN, P_ZMM_LEN
#endif
        jmp         .L_INIT_NT

.L_INIT_ZEN4:
        movq        ZEN4_REP_MIN, P_REP_MIN
        movq        ZEN4_FLAGS, P_FLAGS
        mov         ZEN4_NT_SHIFT, %r8d
        jmp         .L_INIT_NT

.L_INIT_INTEL:
        cmp         $0x55, %r11d
        jne         .L_INIT_DONE
        movq        INTEL_REP_MIN, P_REP_MIN
        movq        INTEL_FLAGS, P_FLAGS
        mov         INTEL_NT_SHIFT, %r8d

        // nt_min = (size of one L3 cache) >> r8d, from the deterministic
        // cache parameters leaf in r9d.
.L_INIT_NT:
        xor         %esi, %esi
.L_INIT_NT_NEXT_CACHE:
        mov         %r9d, %eax
        mov         %esi, %ecx
        cpuid
        test        $0x1f, %al          # cache type, 0 = no more caches
        jz          .L_INIT_DONE
        shr         $5, %eax
        and         $7, %eax            # cache level
        cmp         $3, %eax
        je          .L_INIT_NT_L3
        inc         %esi
        cmp         $16, %esi
        jb          .L_INIT_NT_NEXT_CACHE
        jmp         .L_INIT_DONE
.L_INIT_NT_L3:
        mov         %ecx, %ecx
        inc         %rcx                # sets
        mov         %ebx, %eax
        and         $0xfff, %eax
        inc         %eax                # line size
        imul        %rax, %rcx
        mov         %ebx, %eax
        shr         $12, %eax
        and         $0x3ff, %eax
        inc         %eax                # partitions
        imul        %rax, %rcx
        shr         $22, %ebx
        inc         %ebx                # ways
        imul        %rcx, %rbx
        mov         %r8d, %ecx
        shr         %cl, %rbx
        // At least 1 MiB, far above the 64 KiB below which nt_min is not
        // checked, for CPUs or VMs that report a small L3.
        mov         $(1 << 20), %eax
        cmp         %rax, %rbx
        cmovb       %rax, %rbx
        mov         %rbx, P_NT_MIN
        // The non-temporal check runs only for n >= rep_min.
        cmp         P_REP_MIN, %rbx
        jae         .L_INIT_DONE
        mov         %rbx, P_REP_MIN

.L_INIT_DONE:
        pop         %rbx
        .cfi_adjust_cfa_offset -8
        .cfi_restore %rbx
        ret
        .cfi_endproc
        .size       __folly_memcpy_init, .-__folly_memcpy_init

        .section    .init_array,"aw"
        .p2align    3
        .quad       __folly_memcpy_init

// Copy parameters, see the comment at the top. Global so that tests can force
// each parameter set; the code above only uses the local name.
        .data
        .p2align    6
        .globl      __folly_memcpy_params
        .type       __folly_memcpy_params, @object
        .size       __folly_memcpy_params, 80
__folly_memcpy_params:
.L_params:
        .quad       1024                # rep_min
        .quad       0                   # loop_max
        .quad       0                   # unused
        .quad       -1                  # nt_min
        .quad       0                   # zmm_lo
        .quad       0                   # zmm_len
        .quad       -1                  # align_min
        .quad       0                   # avoid_win
        .quad       0                   # alias_win
        .quad       0                   # flags

#ifdef FOLLY_MEMCPY_IS_MEMCPY
        .weak       memcpy
        memcpy = __folly_memcpy

        .weak       memmove
        memmove = __folly_memcpy
#endif

        .ident "GCC: (GNU) 4.8.2"

#endif
#ifdef __linux__
        .section .note.GNU-stack,"",@progbits
#endif
