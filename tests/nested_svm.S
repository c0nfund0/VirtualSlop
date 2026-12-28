/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * nested_svm.S - a boot floppy that is a tiny AMD-V hypervisor (the boot
 * sector loads the rest, two more sectors, with INT 13h), for
 * tests/test_nested_snap_linux.sh: snapshots (format 7) of a guest whose
 * own hypervisor is idle and of one that runs a nested guest, loaded into
 * a fresh vslop, must go on as if nothing happened (src/core/vslop_snap.c).
 *
 *  1. Real mode: CPUID 80000001h ECX bit 2 (SVM), else "nested test:
 *     none" and halt. EFER.SVME on, VM_HSAVE_PA = 11000h; prints
 *     "nested test: SVM idle, waiting" and waits 6 ticks of the RTC's
 *     seconds, interrupts off (polling ports 70h/71h: no keyboard - on
 *     this nested KVM host neither the PIC's interrupts nor typed keys
 *     reached a real-mode guest with EFER.SVME on): the guest hypervisor
 *     is idle - only EFER and VM_HSAVE_PA to carry.
 *  2. Then: EFER.SVME and VM_HSAVE_PA still as set, else "nested test:
 *     state lost". A VMCB at 10000h for a nested guest in 32-bit
 *     protected mode (flat, no paging, no nested paging, ASID 1;
 *     intercepts VMRUN, VMMCALL, shutdown), into protected mode with
 *     paging (identity-mapped 4 MB pages: KVM refuses VMRUN without
 *     paging, nested_svm_check_permissions()), VMRUN:
 *     the nested guest at once does VMMCALL (#VMEXIT 81h).
 *  3. VMRUN again; this time the nested guest itself waits 6 RTC ticks
 *     (ports 70h/71h, not intercepted: they reach vslop's CMOS), then
 *     VMMCALL. Before it, "nested test: L2 waits" on row 12 - a snapshot
 *     now holds a running nested guest.
 *  4. Back in the guest hypervisor: "nested test: done ok" on row 13 if
 *     both exits were VMMCALL with GIF handled, else "nested test: bad
 *     exit"; halt.
 *
 *   gcc -m16 -c tests/nested_svm.S -o s.o
 *   ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o s.img s.o
 *   truncate -s 1474560 s.img
 */
#define VMCB  0x10000
#define HSAVE 0x11000
#define PGDIR 0x12000
#define WAIT_S 6
    .code16
    .globl _start
_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %ss
    movw $0x7C00, %sp
    movw %ax, %es               /* the rest of this program: 2 sectors after this one, to 7E00h */
    movw $0x0202, %ax
    movw $0x7E00, %bx
    movw $0x0002, %cx
    xorb %dh, %dh
    int $0x13
    jmp stage2

    .org 510
    .word 0xAA55
stage2:
    movl $0x80000001, %eax
    cpuid
    movw $msg_none, %si
    testl $(1 << 2), %ecx
    jz rprint_halt
    movl $0xC0000080, %ecx      /* EFER.SVME on */
    rdmsr
    orl $(1 << 12), %eax
    wrmsr
    movl $0xC0010117, %ecx      /* VM_HSAVE_PA */
    movl $HSAVE, %eax
    xorl %edx, %edx
    wrmsr
    movw $msg_idle, %si
    call rprint
    call rwait                  /* the idle snapshot */
    movl $0xC0000080, %ecx
    rdmsr
    movw $msg_lost, %si
    testl $(1 << 12), %eax
    jz rprint_halt
    movl $0xC0010117, %ecx
    rdmsr
    cmpl $HSAVE, %eax
    jne rprint_halt
    movw $(VMCB >> 4), %ax      /* the VMCB: 4 KB of zeros, then the table */
    movw %ax, %es
    xorw %di, %di
    xorl %eax, %eax
    movw $1024, %cx
    rep stosl
    movw $vmcb_tab, %si
2:  lodsw
    cmpw $0xFFFF, %ax
    je 3f
    movw %ax, %di
    lodsl
    movl %eax, %es:(%di)
    jmp 2b
3:  lgdt gdtr
    movl %cr0, %eax
    orb $1, %al
    movl %eax, %cr0
    ljmpl $8, $pm32

/* Waits WAIT_S changes of the RTC's seconds (port 70h/71h, interrupts
 * off): long enough for a snapshot to be taken meanwhile, and the wait
 * goes on in the vslop that loads it. */
rwait:
    movb $WAIT_S, %cl
1:  movb $0, %al
    outb %al, $0x70
    inb $0x71, %al
    movb %al, %ch
2:  movb $0, %al
    outb %al, $0x70
    inb $0x71, %al
    cmpb %al, %ch
    je 2b
    decb %cl
    jnz 1b
    ret

rprint_halt:
    call rprint
5:  hlt
    jmp 5b
rprint:
    lodsb
    testb %al, %al
    jz 4f
    movb $0x0E, %ah
    movw $0x0007, %bx
    int $0x10
    jmp rprint
4:  ret

    .code32
pm32:
    movw $16, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl $0x7C00, %esp
    movl $PGDIR, %edi           /* paging, identity-mapped 4 MB pages: KVM wants it for VMRUN */
    xorl %eax, %eax
    movl $1024, %ecx
    rep stosl
    movl $0x83, PGDIR           /* 0-4 MB: present, writable, 4 MB */
    movl $PGDIR, %eax
    movl %eax, %cr3
    movl %cr4, %eax
    orl $0x10, %eax             /* PSE */
    movl %eax, %cr4
    movl %cr0, %eax
    orl $0x80000000, %eax
    movl %eax, %cr0
    movb $0, 0x600              /* L2: VMMCALL at once */
    call run_l2
    jne bad
    movb $1, 0x600              /* L2: wait for a key first */
    movl $msg_l2, %esi
    movl $0xB8000 + 12 * 160, %edi
    call pprint
    call run_l2
    jne bad
    movl $msg_ok, %esi
    jmp 4f
bad:
    movl $msg_bad, %esi
4:  movl $0xB8000 + 13 * 160, %edi
    call pprint
6:  hlt
    jmp 6b

/* VMRUN the nested guest from its entry point; ZF set = it left by VMMCALL. */
run_l2:
    movl $l2, VMCB + 0x578      /* RIP */
    movl $0x14000, VMCB + 0x5D8 /* RSP */
    movl $VMCB, %eax
    vmrun %eax
    stgi                        /* #VMEXIT cleared GIF */
    cmpl $0x81, VMCB + 0x70     /* EXITCODE: VMMCALL */
    ret
pprint:
    lodsb
    testb %al, %al
    jz 7f
    movb $0x07, %ah
    stosw
    jmp pprint
7:  ret

/* the nested guest */
l2:
    cmpb $0, 0x600
    je 9f
    movb $WAIT_S, %cl           /* as rwait, in 32-bit code: the RTC through ports L1 does not intercept */
1:  movb $0, %al
    outb %al, $0x70
    inb $0x71, %al
    movb %al, %ch
2:  movb $0, %al
    outb %al, $0x70
    inb $0x71, %al
    cmpb %al, %ch
    je 2b
    decb %cl
    jnz 1b
9:  vmmcall
    jmp 9b

    .p2align 3
gdt:
    .quad 0
    .quad 0x00CF9A000000FFFF    /* 08h: code, flat */
    .quad 0x00CF92000000FFFF    /* 10h: data, flat */
gdtr:
    .word 23
    .long gdt
/* VMCB fields: offset, 32-bit value (AMD APM vol. 2, appendix B) */
vmcb_tab:
    .word 0x00C
    .long 0x80000000            /* intercept shutdown */
    .word 0x010
    .long 3                     /* intercept VMRUN, VMMCALL */
    .word 0x058
    .long 1                     /* ASID */
    .word 0x400
    .long 0x0C930010            /* ES: selector 10h, attributes C93h */
    .word 0x404
    .long 0xFFFFFFFF
    .word 0x410
    .long 0x0C9B0008            /* CS */
    .word 0x414
    .long 0xFFFFFFFF
    .word 0x420
    .long 0x0C930010            /* SS */
    .word 0x424
    .long 0xFFFFFFFF
    .word 0x430
    .long 0x0C930010            /* DS */
    .word 0x434
    .long 0xFFFFFFFF
    .word 0x490
    .long 0x008B0000            /* TR: a busy 32-bit TSS */
    .word 0x494
    .long 0x67
    .word 0x4D0
    .long 0x1000                /* EFER: SVME (required) */
    .word 0x558
    .long 0x11                  /* CR0: PE, ET */
    .word 0x560
    .long 0x400                 /* DR7 */
    .word 0x568
    .long 0xFFFF0FF0            /* DR6 */
    .word 0x570
    .long 2                     /* RFLAGS */
    .word 0x668
    .long 0x00070406            /* G_PAT */
    .word 0x66C
    .long 0x00070406
    .word 0xFFFF

msg_none: .asciz "nested test: none\r\n"
msg_idle: .asciz "nested test: SVM idle, waiting\r\n"
msg_lost: .asciz "nested test: state lost\r\n"
msg_l2:   .asciz "nested test: L2 waits"
msg_ok:   .asciz "nested test: done ok"
msg_bad:  .asciz "nested test: bad exit"

    .org 1536
