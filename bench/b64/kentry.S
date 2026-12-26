/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * kentry.S - the benchmark OS's assembly: the kernel header both loaders
 * read, the 64-bit entry point, the interrupt stubs, setjmp/longjmp for
 * the per-test fault and timeout recovery, the application processors'
 * real-mode trampoline, and the test loops that need labels (a page fault
 * whose handler skips the faulting instruction, INT3).
 *
 * Both loaders (boot16.S for BIOS, efi.c for UEFI) copy the image to
 * KERNEL_BASE, enter at _start in 64-bit mode with interrupts off, paging
 * on with low memory identity-mapped, and %rdi = the boot information
 * (kernel.c "struct bootinfo").
 */
        .section .khdr, "a"
        .globl khdr
khdr:   .ascii "VB64KRNL"
        .quad 0x200000                  /* load address */
        .quad _start                    /* entry */
        .quad _image_end                /* end of what the file holds */
        .quad _kernel_end               /* end of the image with its BSS */

        .text
        .code64
        .globl _start
_start: cli
        cld
        mov %rdi, %r15
        mov %cr0, %rax                  /* SSE on before any C runs */
        and $~4, %rax                   /* EM off */
        or $2, %rax                     /* MP */
        mov %rax, %cr0
        mov %cr4, %rax
        or $0x600, %rax                 /* OSFXSR, OSXMMEXCPT */
        mov %rax, %cr4
        lea _bss_start(%rip), %rdi      /* clear the BSS (stack included) */
        lea _kernel_end(%rip), %rcx
        sub %rdi, %rcx
        xor %eax, %eax
        rep stosb
        lea bsp_stack_top(%rip), %rsp
        mov %r15, %rdi
        call kmain
1:      cli
        hlt
        jmp 1b

/* void gdt_load(void *gdtr): load the GDT and reload every segment */
        .globl gdt_load
gdt_load:
        lgdt (%rdi)
        mov $0x10, %ax
        mov %ax, %ds
        mov %ax, %es
        mov %ax, %ss
        xor %eax, %eax
        mov %ax, %fs
        mov %ax, %gs
        pop %rax                        /* far return into the new CS */
        push $0x08
        push %rax
        lretq

/* ------------------------------------------------------------ interrupts
 * One stub per vector: push a dummy error code where the CPU pushes none,
 * then the vector, then every general register, and call
 * isr_dispatch(struct frame *). */
        .macro STUB v
        .p2align 3
isr_\v:
        .if (\v == 8) || (\v == 10) || (\v == 11) || (\v == 12) || (\v == 13) || (\v == 14) || (\v == 17) || (\v == 21) || (\v == 29) || (\v == 30)
        .else
        push $0
        .endif
        push $\v
        jmp isr_common
        .endm

        .p2align 4
isr_stubs:
        .altmacro
        .set v, 0
        .rept 256
        STUB %v
        .set v, v + 1
        .endr

isr_common:
        push %rax; push %rbx; push %rcx; push %rdx; push %rsi; push %rdi; push %rbp
        push %r8; push %r9; push %r10; push %r11; push %r12; push %r13; push %r14; push %r15
        mov %rsp, %rdi
        cld
        call isr_dispatch
        pop %r15; pop %r14; pop %r13; pop %r12; pop %r11; pop %r10; pop %r9; pop %r8
        pop %rbp; pop %rdi; pop %rsi; pop %rdx; pop %rcx; pop %rbx; pop %rax
        add $16, %rsp
        iretq

        .section .rodata
        .globl isr_table
        .p2align 3
isr_table:
        .macro ENT v
        .quad isr_\v
        .endm
        .set v, 0
        .rept 256
        ENT %v
        .set v, v + 1
        .endr
        .text

/* ------------------------------------------------------------ setjmp */
/* int k_setjmp(uint64_t ctx[8]) / void k_longjmp(uint64_t ctx[8], int v) */
        .globl k_setjmp
k_setjmp:
        mov %rbx, 0(%rdi)
        mov %rbp, 8(%rdi)
        mov %r12, 16(%rdi)
        mov %r13, 24(%rdi)
        mov %r14, 32(%rdi)
        mov %r15, 40(%rdi)
        lea 8(%rsp), %rax
        mov %rax, 48(%rdi)
        mov (%rsp), %rax
        mov %rax, 56(%rdi)
        xor %eax, %eax
        ret

        .globl k_longjmp
k_longjmp:
        mov %esi, %eax
        test %eax, %eax
        jnz 1f
        inc %eax
1:      mov 0(%rdi), %rbx
        mov 8(%rdi), %rbp
        mov 16(%rdi), %r12
        mov 24(%rdi), %r13
        mov 32(%rdi), %r14
        mov 40(%rdi), %r15
        mov 48(%rdi), %rsp
        jmp *56(%rdi)

/* ------------------------------------------------------------ test loops */
/* void k_pf_loop(void *unmapped, uint64_t n): n page faults; the #PF
 * handler sees RIP == k_pf_insn and resumes at k_pf_resume. */
        .globl k_pf_loop, k_pf_insn, k_pf_resume
k_pf_loop:
        test %rsi, %rsi
        jz 2f
1:
k_pf_insn:
        mov (%rdi), %rax
k_pf_resume:
        dec %rsi
        jnz 1b
2:      ret

/* void k_int3_loop(uint64_t n): n breakpoint exceptions (the handler
 * returns at once) */
        .globl k_int3_loop
k_int3_loop:
        test %rdi, %rdi
        jz 2f
1:      int3
        dec %rdi
        jnz 1b
2:      ret

/* void k_rdmsr_loop(uint32_t msr, uint64_t n) */
        .globl k_rdmsr_loop
k_rdmsr_loop:
        mov %edi, %ecx
        mov %rsi, %r8
        test %r8, %r8
        jz 2f
1:      rdmsr
        dec %r8
        jnz 1b
2:      ret

/* ------------------------------------------------------------ AP start
 * The application processors' trampoline, copied to a 4 KB page below
 * 1 MB (tramp_page); a startup IPI starts it in real mode at CS = page/16,
 * IP = 0. Position-independent: it finds its own linear address from CS.
 * The bootstrap CPU fills tramp_cr3, tramp_stack and tramp_entry in the
 * copy before each start. */
        .globl tramp_start, tramp_end, tramp_cr3, tramp_stack, tramp_entry
        .p2align 4
        .code16
tramp_start:
        cli
        cld
        mov %cs, %ax
        mov %ax, %ds
        xor %ebx, %ebx
        mov %cs, %bx
        shl $4, %ebx                    /* %ebx = linear address of this page */
        mov %ebx, %eax
        add $(tr_gdt - tramp_start), %eax
        mov %eax, (tr_gdtr + 2 - tramp_start)
        mov %ebx, %eax
        add $(tr_32 - tramp_start), %eax
        mov %eax, (tr_far32 - tramp_start)
        mov %ebx, %eax
        add $(tr_64 - tramp_start), %eax
        mov %eax, (tr_far64 - tramp_start)
        lgdtl (tr_gdtr - tramp_start)
        mov %cr0, %eax
        or $1, %eax
        mov %eax, %cr0
        ljmpl *(tr_far32 - tramp_start)

        .code32
tr_32:  mov $0x10, %ax
        mov %ax, %ds
        mov %ax, %es
        mov %ax, %ss
        mov %cr4, %eax
        or $((1 << 5) | (1 << 9) | (1 << 10)), %eax    /* PAE, OSFXSR, OSXMMEXCPT */
        mov %eax, %cr4
        mov (tramp_cr3 - tramp_start)(%ebx), %eax
        mov %eax, %cr3
        mov $0xC0000080, %ecx           /* EFER.LME */
        rdmsr
        or $(1 << 8), %eax
        wrmsr
        mov %cr0, %eax
        and $0x9FFFFFFF, %eax           /* caches on (CD, NW clear) */
        or $0x80000023, %eax            /* PG, NE, MP, PE */
        mov %eax, %cr0
        ljmp *(tr_far64 - tramp_start)(%ebx)

        .code64
tr_64:  mov (tramp_stack - tramp_start)(%rbx), %rsp
        mov (tramp_entry - tramp_start)(%rbx), %rax
        jmp *%rax

        .p2align 3
tr_gdt: .quad 0
        .quad 0x00CF9A000000FFFF        /* 08: 32-bit code */
        .quad 0x00CF92000000FFFF        /* 10: data */
        .quad 0x00AF9A000000FFFF        /* 18: 64-bit code */
tr_gdtr:
        .word 31
        .long 0
tr_far32:
        .long 0
        .word 0x08
tr_far64:
        .long 0
        .word 0x18
        .p2align 3
tramp_cr3:   .quad 0
tramp_stack: .quad 0
tramp_entry: .quad 0
tramp_end:

        .code64
/* where the trampoline lands: the kernel's GDT and stack, then ap_main() */
        .globl ap_entry64
ap_entry64:
        and $-16, %rsp
        call ap_main
1:      cli
        hlt
        jmp 1b

        .section .note.GNU-stack, "", @progbits
