// SPDX-License-Identifier: GPL-3.0-or-later
//! The UEFI variable store as a CFI flash chip (-bios-vars): the Rust
//! version of src/dev/dev_pflash.c. The behaviour, the command set and the
//! reasons are in src/dev/dev_pflash.h; this file follows it line for line
//! so that both pass the same tests (tests/test_rust_pflash.sh compares
//! them operation by operation).
//!
//! Split in two: the chip itself is safe Rust over `&mut PFlash` (the
//! registers) and `&mut [u8]` (the store), so every byte access is
//! bounds-checked by the language; the five `extern "C"` functions at the
//! end are the only `unsafe` code: they turn the C caller's pointers into
//! those references. Their contract is the C header's: `f` points to a
//! `PFlash`, and `f->mem` to `f->len` bytes that nothing else touches
//! during the call (the caller holds the device lock; the store is host
//! memory, not guest RAM, so no vCPU writes it behind our back).

pub const PFLASH_BLOCK: u32 = 4096; // OVMF's PcdOvmfFirmwareBlockSize; erase unit

/// The C struct from dev_pflash.h, field for field. C code (dev_fw.c's
/// snapshot section, the fuzz harness) reads and writes cmd/wcycle/status
/// directly, so the layout is part of the interface: checked below at
/// compile time and in tests/test_rust_pflash.c against C's offsetof().
#[repr(C)]
pub struct PFlash {
    pub mem: *mut u8, // the varstore bytes, len of them
    pub len: u32,     // a multiple of PFLASH_BLOCK
    pub cmd: u8,      // last command: decides what reads return
    pub wcycle: u8,   // 1 = the command waits for its second write
    pub status: u8,   // status register: 80h ready, 10h/20h errors
    pub writes: u32,  // bytes programmed or erased since take_dirty()
}

const _: () = {
    use core::mem::{offset_of, size_of};
    assert!(size_of::<PFlash>() == 24);
    assert!(offset_of!(PFlash, len) == 8);
    assert!(offset_of!(PFlash, cmd) == 12);
    assert!(offset_of!(PFlash, wcycle) == 13);
    assert!(offset_of!(PFlash, status) == 14);
    assert!(offset_of!(PFlash, writes) == 16);
};

// ---- the chip, safe Rust ----

fn to_array(f: &mut PFlash) {
    f.cmd = 0xFF;
    f.wcycle = 0;
}

/// A machine reset puts the chip back into read-array mode; the bytes stay.
pub fn reset(f: &mut PFlash) {
    to_array(f);
    f.status = 0x80;
}

/// The CFI query table (98h), byte-wide device: index = offset.
fn cfi(len: u32, off: u32) -> u8 {
    let blocks = len / PFLASH_BLOCK;
    let mut sizebits = 0u32;
    while sizebits < 31 && (1u32 << sizebits) < len {
        sizebits += 1;
    }
    match off {
        0x10 => b'Q',
        0x11 => b'R',
        0x12 => b'Y',
        0x13 => 0x01, // Intel/Sharp extended command set
        0x15 => 0x31, // its extended table
        0x1B => 0x45, // Vcc min/max, Vpp none
        0x1C => 0x55,
        0x1F => 0x07, // typical byte program 2^7 us
        0x21 => 0x0A, // typical block erase 2^10 ms
        0x23 => 0x04, // maximum timeouts, x2^n
        0x25 => 0x04,
        0x27 => sizebits as u8, // device size 2^n bytes
        0x2C => 0x01,           // one erase block region
        // blocks - 1: a store of 0 bytes (never made by dev_fw.c) gives FFFFh as C does
        0x2D => blocks.wrapping_sub(1) as u8,
        0x2E => (blocks.wrapping_sub(1) >> 8) as u8,
        0x2F => (PFLASH_BLOCK >> 8) as u8,
        0x30 => (PFLASH_BLOCK >> 16) as u8,
        0x31 => b'P',
        0x32 => b'R',
        0x33 => b'I',
        0x34 => b'1',
        0x35 => b'0',
        _ => 0,
    }
}

fn clamp_size(size: i32) -> u32 {
    if (1..=8).contains(&size) {
        size as u32
    } else {
        1
    }
}

/// Read size (1..8) bytes at off, little-endian.
pub fn read(f: &PFlash, mem: &[u8], off: u32, size: i32) -> u64 {
    let size = clamp_size(size);
    match f.cmd {
        0x00 | 0xFF => (0..size).rev().fold(0u64, |v, i| {
            // past the end (or past 4 GB): reads as erased flash
            let b = usize::try_from(u64::from(off) + u64::from(i))
                .ok()
                .and_then(|o| mem.get(o).copied())
                .unwrap_or(0xFF);
            (v << 8) | u64::from(b)
        }),
        0x90 => match off & 0xFF {
            0 => 0x89, // manufacturer
            1 => 0x18, // device
            _ => 0,
        },
        0x98 => (0..size).rev().fold(0u64, |v, i| {
            (v << 8) | u64::from(cfi(f.len, off.wrapping_add(i) & 0xFF))
        }),
        _ => u64::from(f.status), // program, erase, lock, status
    }
}

/// A write of size (1..8) bytes at off: a command, or a command's data.
pub fn write(f: &mut PFlash, mem: &mut [u8], off: u32, size: i32, val: u64) {
    let size = clamp_size(size);
    let c = val as u8;
    if f.wcycle != 0 {
        f.wcycle = 0;
        match f.cmd {
            0x10 | 0x40 => {
                // program: this write is the data
                for i in 0..size {
                    let slot = usize::try_from(u64::from(off) + u64::from(i))
                        .ok()
                        .and_then(|o| mem.get_mut(o));
                    match slot {
                        Some(b) => {
                            *b = (val >> (8 * i)) as u8;
                            f.writes = f.writes.wrapping_add(1);
                        }
                        None => f.status |= 0x10, // programming error
                    }
                }
                f.status |= 0x80;
                // reads now return status, until FFh
            }
            0x20 | 0x28 => {
                // erase: needs the confirm
                if c == 0xD0 && off < f.len {
                    let b = (off & !(PFLASH_BLOCK - 1)) as usize;
                    let end = mem.len().min(b + PFLASH_BLOCK as usize);
                    if let Some(block) = mem.get_mut(b..end) {
                        block.fill(0xFF);
                    }
                    f.writes = f.writes.wrapping_add(PFLASH_BLOCK);
                    f.status |= 0x80;
                    return;
                }
                if c != 0xFF {
                    f.status |= 0x30; // command sequence error
                }
                to_array(f);
            }
            0x60 => {
                // lock bits: accepted, nothing is locked
                if c == 0x01 || c == 0xD0 || c == 0x2F {
                    f.status |= 0x80;
                    f.cmd = 0x70;
                } else {
                    to_array(f);
                }
            }
            _ => to_array(f),
        }
        return;
    }
    match c {
        0x00 | 0xFF | 0xF0 => to_array(f),
        0x10 | 0x40 | 0x20 | 0x28 | 0x60 => {
            f.cmd = c;
            f.wcycle = 1;
        }
        0x50 => {
            // clear status, back to the array (QEMU does)
            f.status = 0;
            to_array(f);
        }
        0x70 | 0x90 | 0x98 => f.cmd = c,
        _ => to_array(f), // E8h write-to-buffer and the rest: not here
    }
}

// ---- the C interface (dev_pflash.h); the only unsafe code ----

/// The store as a slice. SAFETY: the caller's contract (module comment):
/// `mem` is valid for `len` bytes and not used by anyone else meanwhile.
unsafe fn store<'a>(mem: *mut u8, len: u32) -> &'a mut [u8] {
    if mem.is_null() {
        return &mut [];
    }
    // SAFETY: see the function comment; len fits usize on 64-bit hosts.
    unsafe { core::slice::from_raw_parts_mut(mem, len as usize) }
}

#[no_mangle]
pub unsafe extern "C" fn pflash_init(f: *mut PFlash, mem: *mut u8, len: u32) {
    // SAFETY: f is the caller's PFlash (it may be uninitialised: write, not read).
    if f.is_null() {
        return;
    }
    unsafe {
        f.write(PFlash { mem, len, cmd: 0xFF, wcycle: 0, status: 0x80, writes: 0 });
    }
}

#[no_mangle]
pub unsafe extern "C" fn pflash_reset(f: *mut PFlash) {
    // SAFETY: f is null or the caller's initialised PFlash.
    if let Some(f) = unsafe { f.as_mut() } {
        reset(f);
    }
}

#[no_mangle]
pub unsafe extern "C" fn pflash_read(f: *mut PFlash, off: u32, size: i32) -> u64 {
    // SAFETY: as pflash_reset; the store as in store().
    let Some(f) = (unsafe { f.as_mut() }) else { return !0 };
    let mem = unsafe { store(f.mem, f.len) };
    read(f, mem, off, size)
}

#[no_mangle]
pub unsafe extern "C" fn pflash_write(f: *mut PFlash, off: u32, size: i32, val: u64) {
    // SAFETY: as pflash_read.
    let Some(f) = (unsafe { f.as_mut() }) else { return };
    let mem = unsafe { store(f.mem, f.len) };
    write(f, mem, off, size, val);
}

/// Bytes changed since the last call; the caller saves when it is not 0.
#[no_mangle]
pub unsafe extern "C" fn pflash_take_dirty(f: *mut PFlash) -> u32 {
    // SAFETY: as pflash_reset.
    let Some(f) = (unsafe { f.as_mut() }) else { return 0 };
    core::mem::replace(&mut f.writes, 0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn chip(mem: &mut [u8]) -> PFlash {
        PFlash { mem: mem.as_mut_ptr(), len: mem.len() as u32, cmd: 0xFF, wcycle: 0, status: 0x80, writes: 0 }
    }

    #[test]
    fn ovmf_detect_program_erase() {
        let mut m = vec![0x11u8; 2 * PFLASH_BLOCK as usize];
        let mut f = chip(&mut m);
        // detection: 50h then read gives the array byte back, 70h gives status 0
        write(&mut f, &mut m, 0x10, 1, 0x50);
        assert_eq!(read(&f, &m, 0x10, 1), 0x11);
        write(&mut f, &mut m, 0x10, 1, 0x70);
        assert_eq!(read(&f, &m, 0x10, 1), 0);
        write(&mut f, &mut m, 0x10, 1, 0xFF);
        // program a byte
        write(&mut f, &mut m, 5, 1, 0x10);
        write(&mut f, &mut m, 5, 1, 0x42);
        assert_eq!(m[5], 0x42);
        assert_eq!(read(&f, &m, 5, 1), 0x80);
        write(&mut f, &mut m, 0, 1, 0xFF);
        assert_eq!(read(&f, &m, 4, 4), 0x1111_4211);
        // erase block 1
        write(&mut f, &mut m, 4097, 1, 0x20);
        write(&mut f, &mut m, 4097, 1, 0xD0);
        assert!(m[4096..].iter().all(|&b| b == 0xFF));
        assert_eq!(m[4095], 0x11);
        assert_eq!(core::mem::replace(&mut f.writes, 0), 1 + PFLASH_BLOCK);
    }

    #[test]
    fn far_outside_touches_nothing() {
        let mut m = vec![0u8; PFLASH_BLOCK as usize];
        let mut f = chip(&mut m);
        write(&mut f, &mut m, 0xFFFF_FFF0, 8, 0x20);
        write(&mut f, &mut m, 0xFFFF_FFF0, 8, 0xD0);
        write(&mut f, &mut m, 0xFFFF_FFFF, 8, 0x10);
        write(&mut f, &mut m, 0xFFFF_FFFF, 8, !0);
        write(&mut f, &mut m, 0, 1, 0xFF);
        assert_eq!(read(&f, &m, 0xFFFF_FFFF, 8), !0);
        assert!(m.iter().all(|&b| b == 0));
    }

    #[test]
    fn cfi_query() {
        let mut m = vec![0u8; 16 * PFLASH_BLOCK as usize];
        let mut f = chip(&mut m);
        write(&mut f, &mut m, 0x55, 1, 0x98);
        assert_eq!(read(&f, &m, 0x10, 4), u64::from_le_bytes([b'Q', b'R', b'Y', 1, 0, 0, 0, 0]));
        assert_eq!(read(&f, &m, 0x27, 1), 16); // 64 KB = 2^16
        assert_eq!(read(&f, &m, 0x2D, 2), 15);
    }
}
