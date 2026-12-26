/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * work.S - vslbench64's CPU and memory workloads, hand-written so the
 * compiler cannot change what is measured. The same file is assembled into
 * the benchmark OS (kernel.bin, System V ABI) and into vslbench-host (Linux:
 * System V; Windows: the Microsoft x64 ABI), so guest and host run exactly
 * the same instructions.
 *
 * Every function takes at most three integer arguments, read through the
 * ENTRY macro into %rdi, %rsi, %rdx whatever the ABI, and returns a value
 * the caller keeps (so nothing can be skipped). Registers used: the System V
 * volatile ones, plus %rbx/%rbp/%r12-%r15 saved here, plus xmm0-15 (xmm6-15
 * saved on Windows, where they are callee-saved).
 */
#if defined(_WIN32)
#define FUNC(n)  .globl n; .def n; .scl 2; .type 32; .endef; .p2align 5; n:
#define ENTRY    push %rdi; push %rsi; mov %rcx, %rdi; mov %rdx, %rsi; mov %r8, %rdx
#define LEAVE    pop %rsi; pop %rdi; ret
/* xmm6-15 are callee-saved in the Microsoft ABI */
#define XSAVE    sub $168, %rsp; movdqu %xmm6, 0(%rsp); movdqu %xmm7, 16(%rsp); \
                 movdqu %xmm8, 32(%rsp); movdqu %xmm9, 48(%rsp); movdqu %xmm10, 64(%rsp); \
                 movdqu %xmm11, 80(%rsp); movdqu %xmm12, 96(%rsp); movdqu %xmm13, 112(%rsp); \
                 movdqu %xmm14, 128(%rsp); movdqu %xmm15, 144(%rsp)
#define XREST    movdqu 0(%rsp), %xmm6; movdqu 16(%rsp), %xmm7; movdqu 32(%rsp), %xmm8; \
                 movdqu 48(%rsp), %xmm9; movdqu 64(%rsp), %xmm10; movdqu 80(%rsp), %xmm11; \
                 movdqu 96(%rsp), %xmm12; movdqu 112(%rsp), %xmm13; movdqu 128(%rsp), %xmm14; \
                 movdqu 144(%rsp), %xmm15; add $168, %rsp
#else
#define FUNC(n)  .globl n; .type n, @function; .p2align 5; n:
#define ENTRY
#define LEAVE    ret
#define XSAVE
#define XREST
#endif
#define SAVE     push %rbx; push %rbp; push %r12; push %r13; push %r14; push %r15
#define REST     pop %r15; pop %r14; pop %r13; pop %r12; pop %rbp; pop %rbx

        .text

/* uint64_t w_alu(uint64_t n): n iterations of 24 integer ALU operations in
 * 8 independent chains (add/xor/rotate/sub), so a modern core retires
 * several per cycle. Returns a mix of the chains. */
FUNC(w_alu)
        ENTRY
        SAVE
        mov $1, %rax; mov $2, %rbx; mov $3, %rcx; mov $4, %rdx
        mov $5, %r8; mov $6, %r9; mov $7, %r10; mov $8, %r11
        mov $0x9E3779B97F4A7C15, %r12
        test %rdi, %rdi
        jz 2f
1:      add %r12, %rax;  add %r12, %rbx;  add %r12, %rcx;  add %r12, %rdx
        add %r12, %r8;   add %r12, %r9;   add %r12, %r10;  add %r12, %r11
        xor %rbx, %rax;  xor %rcx, %rbx;  xor %rdx, %rcx;  xor %r8, %rdx
        xor %r9, %r8;    xor %r10, %r9;   xor %r11, %r10;  xor %rax, %r11
        rol $7, %rax;    rol $11, %rbx;   rol $13, %rcx;   rol $17, %rdx
        sub %r8, %r9;    sub %r10, %r11;  sub %rax, %r12;  add %rdi, %r12
        dec %rdi
        jnz 1b
2:      add %rbx, %rax; add %rcx, %rax; add %rdx, %rax; add %r8, %rax
        add %r9, %rax; add %r10, %rax; add %r11, %rax
        REST
        LEAVE

/* uint64_t w_muldiv(uint64_t n): n links of one dependency chain, each a
 * 64-bit multiply and a 64-bit divide (the divide is the slow part). */
FUNC(w_muldiv)
        ENTRY
        mov $0x123456789, %rax
        mov $0x9E3779B1, %rcx
        mov $0x10001, %r8
        test %rdi, %rdi
        jz 2f
1:      imul %rcx, %rax
        xor %edx, %edx
        div %r8
        lea 0x12345(%rax,%rdx), %rax
        dec %rdi
        jnz 1b
2:      LEAVE

/* uint64_t w_branch(uint64_t n): n iterations of a 64-bit LCG whose bits
 * decide three conditional branches the predictor cannot learn. */
FUNC(w_branch)
        ENTRY
        mov $0x5851F42D4C957F2D, %rcx
        mov $0x14057B7EF767814F, %rdx
        mov $88172645463325252, %rax
        xor %r9, %r9; xor %r10, %r10; xor %r11, %r11
        test %rdi, %rdi
        jz 5f
1:      imul %rcx, %rax
        add %rdx, %rax
        mov %rax, %r8
        shr $40, %r8
        test $1, %r8b
        jz 2f
        add $3, %r9
2:      test $2, %r8b
        jnz 3f
        xor %r8, %r10
3:      test $4, %r8b
        jz 4f
        inc %r11
4:      dec %rdi
        jnz 1b
5:      add %r9, %rax; add %r10, %rax; add %r11, %rax
        LEAVE

/* uint64_t w_sse2(uint64_t n): n iterations of 8 independent SSE2
 * mulpd+addpd pairs on packed doubles: 32 floating-point operations each. */
FUNC(w_sse2)
        ENTRY
        XSAVE
        mov $0x3FF0000000000000, %rax   /* 1.0 */
        movq %rax, %xmm8
        movddup %xmm8, %xmm8
        mov $0x3FEFFFFFFFFFFFFF, %rax   /* just below 1.0: values stay finite */
        movq %rax, %xmm9
        movddup %xmm9, %xmm9
        mov $0x3E80000000000000, %rax   /* a small addend */
        movq %rax, %xmm10
        movddup %xmm10, %xmm10
        movapd %xmm8, %xmm0; movapd %xmm8, %xmm1; movapd %xmm8, %xmm2; movapd %xmm8, %xmm3
        movapd %xmm8, %xmm4; movapd %xmm8, %xmm5; movapd %xmm8, %xmm6; movapd %xmm8, %xmm7
        test %rdi, %rdi
        jz 2f
1:      mulpd %xmm9, %xmm0;  mulpd %xmm9, %xmm1;  mulpd %xmm9, %xmm2;  mulpd %xmm9, %xmm3
        mulpd %xmm9, %xmm4;  mulpd %xmm9, %xmm5;  mulpd %xmm9, %xmm6;  mulpd %xmm9, %xmm7
        addpd %xmm10, %xmm0; addpd %xmm10, %xmm1; addpd %xmm10, %xmm2; addpd %xmm10, %xmm3
        addpd %xmm10, %xmm4; addpd %xmm10, %xmm5; addpd %xmm10, %xmm6; addpd %xmm10, %xmm7
        dec %rdi
        jnz 1b
2:      addpd %xmm1, %xmm0; addpd %xmm2, %xmm0; addpd %xmm3, %xmm0; addpd %xmm4, %xmm0
        addpd %xmm5, %xmm0; addpd %xmm6, %xmm0; addpd %xmm7, %xmm0
        movq %xmm0, %rax
        XREST
        LEAVE

/* uint64_t w_avx2(uint64_t n): n iterations of 10 independent 256-bit FMAs
 * (vfmadd231pd): 80 floating-point operations each. Needs AVX2 + FMA and an
 * OS that saves the ymm registers. */
FUNC(w_avx2)
        ENTRY
        XSAVE
        mov $0x3FF0000000000000, %rax
        vmovq %rax, %xmm12
        vbroadcastsd %xmm12, %ymm12
        mov $0x3FEFFFFFFFFFFFFF, %rax
        vmovq %rax, %xmm13
        vbroadcastsd %xmm13, %ymm13
        mov $0x3E80000000000000, %rax
        vmovq %rax, %xmm14
        vbroadcastsd %xmm14, %ymm14
        vmovapd %ymm12, %ymm0; vmovapd %ymm12, %ymm1; vmovapd %ymm12, %ymm2; vmovapd %ymm12, %ymm3
        vmovapd %ymm12, %ymm4; vmovapd %ymm12, %ymm5; vmovapd %ymm12, %ymm6; vmovapd %ymm12, %ymm7
        vmovapd %ymm12, %ymm8; vmovapd %ymm12, %ymm9
        test %rdi, %rdi
        jz 2f
        /* acc = acc * 0.99.. + small: stays near 1 */
1:      vfmadd132pd %ymm13, %ymm14, %ymm0; vfmadd132pd %ymm13, %ymm14, %ymm1
        vfmadd132pd %ymm13, %ymm14, %ymm2; vfmadd132pd %ymm13, %ymm14, %ymm3
        vfmadd132pd %ymm13, %ymm14, %ymm4; vfmadd132pd %ymm13, %ymm14, %ymm5
        vfmadd132pd %ymm13, %ymm14, %ymm6; vfmadd132pd %ymm13, %ymm14, %ymm7
        vfmadd132pd %ymm13, %ymm14, %ymm8; vfmadd132pd %ymm13, %ymm14, %ymm9
        dec %rdi
        jnz 1b
2:      vaddpd %ymm1, %ymm0, %ymm0; vaddpd %ymm2, %ymm0, %ymm0; vaddpd %ymm3, %ymm0, %ymm0
        vaddpd %ymm4, %ymm0, %ymm0; vaddpd %ymm5, %ymm0, %ymm0; vaddpd %ymm6, %ymm0, %ymm0
        vaddpd %ymm7, %ymm0, %ymm0; vaddpd %ymm8, %ymm0, %ymm0; vaddpd %ymm9, %ymm0, %ymm0
        vmovq %xmm0, %rax
        vzeroupper
        XREST
        LEAVE

/* uint64_t w_crc32(const void *buf, uint64_t bytes, uint64_t passes): CRC32C
 * (SSE4.2 crc32q) over buf, bytes a multiple of 32, passes times. Four
 * interleaved streams so the 3-cycle latency is hidden. */
FUNC(w_crc32)
        ENTRY
        mov $0xFFFFFFFF, %eax
        mov %eax, %ecx; mov %eax, %r8d; mov %eax, %r9d
        test %rdx, %rdx
        jz 3f
        shr $5, %rsi
        jz 3f
1:      mov %rdi, %r10
        mov %rsi, %r11
2:      crc32q 0(%r10), %rax
        crc32q 8(%r10), %rcx
        crc32q 16(%r10), %r8
        crc32q 24(%r10), %r9
        add $32, %r10
        dec %r11
        jnz 2b
        dec %rdx
        jnz 1b
3:      xor %rcx, %rax; xor %r8, %rax; xor %r9, %rax
        LEAVE

/* uint64_t w_read(const void *buf, uint64_t bytes): one pass of 16-byte
 * aligned loads over buf (bytes a multiple of 128, buf 16-byte aligned). */
FUNC(w_read)
        ENTRY
        pxor %xmm0, %xmm0; pxor %xmm1, %xmm1; pxor %xmm2, %xmm2; pxor %xmm3, %xmm3
        shr $7, %rsi
        jz 2f
1:      por 0(%rdi), %xmm0
        por 16(%rdi), %xmm1
        por 32(%rdi), %xmm2
        por 48(%rdi), %xmm3
        por 64(%rdi), %xmm0
        por 80(%rdi), %xmm1
        por 96(%rdi), %xmm2
        por 112(%rdi), %xmm3
        add $128, %rdi
        dec %rsi
        jnz 1b
2:      por %xmm1, %xmm0; por %xmm2, %xmm0; por %xmm3, %xmm0
        movq %xmm0, %rax
        LEAVE

/* uint64_t w_write(void *buf, uint64_t bytes): one pass of 16-byte aligned
 * stores (ordinary write-back stores, not streaming). */
FUNC(w_write)
        ENTRY
        mov %rsi, %rax
        movq %rsi, %xmm0
        punpcklqdq %xmm0, %xmm0
        shr $7, %rsi
        jz 2f
1:      movdqa %xmm0, 0(%rdi)
        movdqa %xmm0, 16(%rdi)
        movdqa %xmm0, 32(%rdi)
        movdqa %xmm0, 48(%rdi)
        movdqa %xmm0, 64(%rdi)
        movdqa %xmm0, 80(%rdi)
        movdqa %xmm0, 96(%rdi)
        movdqa %xmm0, 112(%rdi)
        add $128, %rdi
        dec %rsi
        jnz 1b
2:      LEAVE

/* uint64_t w_copy(void *dst, const void *src, uint64_t bytes): rep movsb
 * (the fast-string copy every modern memcpy uses for large blocks). */
FUNC(w_copy)
        ENTRY
        mov %rdx, %rcx
        mov %rdx, %rax
        cld
        rep movsb
        LEAVE

/* void *w_chase(void *p, uint64_t n): follow n pointers (n a multiple of
 * 8) starting at p, each load's address being the previous load's value;
 * returns where it ended. */
FUNC(w_chase)
        ENTRY
        mov %rdi, %rax
        shr $3, %rsi
        jz 2f
1:      mov (%rax), %rax
        mov (%rax), %rax
        mov (%rax), %rax
        mov (%rax), %rax
        mov (%rax), %rax
        mov (%rax), %rax
        mov (%rax), %rax
        mov (%rax), %rax
        dec %rsi
        jnz 1b
2:      LEAVE

/* uint64_t w_cpuid(uint64_t n): n CPUID leaf 0 instructions. */
FUNC(w_cpuid)
        ENTRY
        push %rbx
        mov %rdi, %r8
        xor %r9, %r9
        test %r8, %r8
        jz 2f
1:      xor %eax, %eax
        xor %ecx, %ecx
        cpuid
        add %rax, %r9
        dec %r8
        jnz 1b
2:      mov %r9, %rax
        pop %rbx
        LEAVE

/* uint64_t w_rdtsc(uint64_t n): n RDTSC instructions. */
FUNC(w_rdtsc)
        ENTRY
        xor %r9, %r9
        test %rdi, %rdi
        jz 2f
1:      rdtsc
        add %rax, %r9
        dec %rdi
        jnz 1b
2:      mov %r9, %rax
        LEAVE

/* uint64_t w_touch(void *buf, uint64_t pages): write one byte into each of
 * `pages` 4 KB pages (the host tool's first-touch page fault test). */
FUNC(w_touch)
        ENTRY
        mov %rsi, %rax
        test %rsi, %rsi
        jz 2f
1:      movb $1, (%rdi)
        add $4096, %rdi
        dec %rsi
        jnz 1b
2:      LEAVE

#if !defined(_WIN32)
        .section .note.GNU-stack, "", @progbits
#endif
