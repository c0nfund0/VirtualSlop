/* SPDX-License-Identifier: GPL-3.0-or-later */
/* efi_blob.S - kernel.bin inside BOOTX64.EFI (efi.c copies it to 2 MB).
 * KERNEL_BIN: its path, from the Makefile. */
        .section .rdata, "dr"
        .globl kernel_blob, kernel_blob_end
        .p2align 4
kernel_blob:
        .incbin KERNEL_BIN
kernel_blob_end:
