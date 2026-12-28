/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The guest of tools/probe/whp_gpu_map.c: 32-bit flat protected mode,
 * paging off, loaded at 0x1000 in guest RAM, entered with ESI = the guest
 * physical address of the 2 MB probe region. Each OUT to port 0x510 is a
 * checkpoint the host answers before it resumes the guest:
 *   1  region[0,4K) copied to RAM 0x2000; pattern 0x5A000000+i written
 *      to region[4K,8K) (dword i)
 *   2  region[0,4K) copied again, to RAM 0x3000 (the host changed it
 *      between 1 and 2)
 *   3, 4  1 MB written to region[1M,2M) with rep stosd (cold, then warm)
 *   5, 6  1 MB read from region[1M,2M) by a dword loop (cold, then warm);
 *      the sums at RAM 0x4000 and 0x4004
 *   7  done: the host stops here and does not resume
 * The bytes are embedded in whp_gpu_map.c as GUEST_CODE[];
 * regenerate them with:
 *   as --32 -o g.o tools/probe/whp_gpu_map_guest.S && objcopy -O binary -j .text g.o g.bin && xxd -i g.bin
 */
    .code32
    .text
    cld
    mov   %esi, %ebx              /* EBX = region base for the whole run */
    mov   $0x510, %dx
    /* 1: read what the host wrote, write our own pattern */
    mov   $0x2000, %edi
    mov   $1024, %ecx
    rep movsl
    lea   0x1000(%ebx), %edi
    xor   %ecx, %ecx
1:  lea   0x5A000000(%ecx), %eax
    mov   %eax, (%edi,%ecx,4)
    inc   %ecx
    cmp   $1024, %ecx
    jb    1b
    mov   $1, %al
    out   %al, %dx
    /* 2: read again after the host (CPU or GPU) changed it */
    mov   %ebx, %esi
    mov   $0x3000, %edi
    mov   $1024, %ecx
    rep movsl
    mov   $2, %al
    out   %al, %dx
    /* 3, 4: 1 MB of writes, twice */
    mov   $3, %ah
2:  lea   0x100000(%ebx), %edi
    mov   %eax, %ebp
    mov   $0xC3D2E1F0, %eax
    mov   $0x40000, %ecx
    rep stosl
    mov   %ebp, %eax
    mov   %ah, %al
    out   %al, %dx
    inc   %ah
    cmp   $5, %ah
    jb    2b
    /* 5, 6: 1 MB of reads, twice; sums to 0x4000, 0x4004 */
    mov   $0x4000, %edi
3:  lea   0x100000(%ebx), %esi
    mov   $0x40000, %ecx
    xor   %ebp, %ebp
4:  add   (%esi), %ebp
    add   $4, %esi
    dec   %ecx
    jnz   4b
    mov   %ebp, (%edi)
    add   $4, %edi
    mov   %ah, %al
    out   %al, %dx
    inc   %ah
    cmp   $7, %ah
    jb    3b
    /* 7: done; the host never resumes after it (no HLT state to undo
     * before the next run on the same vCPU) */
    mov   %ah, %al
    out   %al, %dx
    hlt
    jmp   .-1
