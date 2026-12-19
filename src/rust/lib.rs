// SPDX-License-Identifier: GPL-3.0-or-later
//! vslop's Rust pilot (docs/RUST_PILOT.md): device modules in Rust behind the
//! C interface of the module they replace. Built only with `make RUST=1`;
//! the default build never compiles this file.
//!
//! One static library, `libvslop_rust.a`, compiled with rustc alone (no
//! cargo, no crates: core only, `no_std`), for Linux and for MinGW
//! (x86_64-pc-windows-gnu). What is in it:
//!   pflash - src/dev/dev_pflash.c in Rust: the same five functions, the
//!            same `PFlash` struct (C code reads its fields directly), so
//!            dev_fw.c, the snapshot code, tests/test_fw_vars.c and
//!            tests/fuzz/fuzz_pflash.c link against either.
//!
//! Panics: a panic aborts the process (`panic = abort`, the handler below
//! calls C's abort()), the same outcome as C's die(); CODING.md 2.6 applies
//! to Rust too: no guest input may reach one. overflow-checks are on in
//! every build, so an unintended wrap is an abort the fuzzer finds rather
//! than a silent wrong value; wraps that are meant are written as such.
#![cfg_attr(not(test), no_std)]

pub mod pflash;

#[cfg(not(test))]
extern "C" {
    fn abort() -> !;
}

#[cfg(not(test))]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    // SAFETY: abort() takes no arguments and never returns.
    unsafe { abort() }
}
