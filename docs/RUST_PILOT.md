# Rust pilot: proposal and first result

Status (2026-12-19): **proposal + one ported module, opt-in only.** Nothing
here changes the default build: `make` (and `build.bat`) build and link
exactly what they did before (the link commands differ only in one
whitespace; checked with `make -n -B` against 92034e5). `make RUST=1` links
the Rust version of one module instead of its C version. Not to be merged
without the owner's OK. Background: docs/REVIEW_PLAN.md section 4 and
SECURITY.md "Patterns".

## 1. Why: what Rust would and would not have prevented

Every finding so far, by class (SECURITY.md; "safe Rust" = device code
without `unsafe`, guest memory behind a bounds-checked accessor, built
with `overflow-checks = on` as the pilot is):

| Findings | Bug | With safe Rust |
|---|---|---|
| SEC-001, SEC-002 (both Critical) | wrapped `a + n` check, then host memory read/write | **Prevented** as an escape: the slice index or `checked_add` fails. Becomes a crash (DoS) unless the code also handles the error. |
| SEC-003 | NULL pointer (empty IDE slot) | **Prevented**: `Option<&Disk>` must be matched. |
| SEC-005 | double fetch from guest RAM, then unbounded PRD walk | Out-of-bounds read **prevented**; the double fetch itself **not** (guest RAM shared with a running vCPU is outside Rust's model in any language: copy once, as CODING.md 2.2 says). |
| NEW-1, D17 | 8-byte `memcpy` into a `uint32_t`; 32-bit byte count -> 4 GB host write from a small buffer | **Prevented** (`copy_from_slice` length mismatch / slice bound). |
| SEC-007, NEW-2, NEW-4, SEC-008, SEC-012 | shift by >= width, integer wrap | UB is gone; with overflow checks a wrap is a panic (= crash) instead of a wrong value; still needs the explicit check to be correct. |
| SEC-004, SEC-006, D6, D8 | unbounded work, lock held | **Not** prevented. |
| SEC-009, R3-6 | process exit on guest events | **Not** prevented (`panic!` is `die()`). |
| SEC-010, SEC-011, R3-1..5, R3-7, R3-9, NEW-3, D12, D13, D16 | policy, tools, device-model logic | **Not** prevented. |

So: about a third of the findings, and both Criticals, are the class Rust
removes; the rest need the same fixes in either language. The C side has
already closed the most dangerous class by construction (one accessor,
`guest_mem.h`, enforced by `tests/test_guest_mem.sh`; fuzzing; ASan/UBSan
in `make test`). Rust's remaining value is for **new** guest-facing
parsers, where the next SEC-001 would otherwise be written.

The pilot shows the difference on a small scale: C's block erase,
`memset(f->mem + b, 0xFF, PFLASH_BLOCK)`, is safe only because
`fw_nv_len()` in another file (`dev_fw.c`) refuses stores that are not
whole blocks. The Rust version clips the erase to the slice; a broken
invariant elsewhere cannot turn into a host write.

## 2. How a Rust module plugs into the C machine

**One static library, C ABI only.** `src/rust/lib.rs` is the crate root;
each module (`src/rust/pflash.rs`) exports the **same functions and
struct** as the C module it replaces (`dev_pflash.h`), with
`#[no_mangle] extern "C"` and a `#[repr(C)]` struct whose layout is
asserted at compile time (and against C's `offsetof()` in the test), so
C code that reads fields (`dev_fw.c`'s snapshot section) keeps working.
The C header stays the interface; there is no generated binding.

**Inside: safe core, thin unsafe shell.** The device logic takes Rust
references (`&mut PFlash`, `&mut [u8]`) and has no `unsafe`; the five
exported functions are the only `unsafe` code, each a few lines that turn
the caller's pointers into references, with the contract written down.
Rule for later modules: `unsafe` only in the FFI shell and in the guest
memory accessor below, nowhere in device logic (`#![deny(unsafe_code)]`
per device module once there is more than one).

**The bus.** A device registers C callbacks with `bus_add_port()` /
`bus_add_mmio()` (`src/core/bus.h`): `uint64_t rd(void *ctx, uint64_t a,
int size)` and `void wr(void *ctx, uint64_t a, int size, uint64_t v)`.
For the pilot, `dev_fw.c` (C) still registers and forwards to
`pflash_read/write`; a fully Rust device would export `extern "C"`
callbacks itself with `ctx` pointing to its state (`Box::into_raw` at
init, never freed, as C's static state). The WP-K device table
(`init/reset/save/load`) is the natural registration point: a Rust device
fills one entry like any C device.

**Guest memory.** Never a `&[u8]` or `&mut [u8]` over guest RAM: another
vCPU can write it at any time, and Rust assumes it cannot (UB). The
equivalent of `guest_mem.h` is a small Rust type over its C functions:

```rust
extern "C" {
    fn gpa_read(a: u64, dst: *mut c_void, n: u64) -> c_int;   // core/guest_mem.h
    fn gpa_write(a: u64, src: *const c_void, n: u64) -> c_int;
}
pub struct GuestMem;          // no pointer into RAM is ever handed out
impl GuestMem {
    pub fn read<const N: usize>(&self, a: u64) -> Option<[u8; N]>;  // a copy (CODING.md 2.2)
    pub fn read_into(&self, a: u64, buf: &mut [u8]) -> bool;
    pub fn write(&self, a: u64, src: &[u8]) -> bool;
}
```

Every access is a copy through the one C accessor that is already bounds-
and overflow-checked and tested; the Rust side adds that the copy's length
is the slice's. Zero-copy paths (virtio-net's large frames) would need
`vm-memory`-style volatile slices: only when a measurement asks for it.

**The device lock.** Unchanged: the bus calls a device with the one
device lock held (`LOCK()`/`UNLOCK()` in `src/plat.h`); Rust device code
does not lock and may not block. A worker thread in Rust (as AHCI and the
TPM have in C) would call `plat_lock()`/`plat_unlock()` through FFI
wrapped in a guard type whose `Drop` unlocks. Rust's `Send`/`Sync` do not
see the C lock; the state type stays `!Sync` and is reached only through
the C callbacks.

**Panics.** `panic = abort`, and the `no_std` panic handler calls C's
`abort()`: same outcome as `die()`, so CODING.md 2.6 applies unchanged
(no guest input may reach a panic; the fuzzer treats one as a crash).
`overflow-checks = on` in every build: a wrap that was not meant is found
by tests and fuzzing instead of being silently wrong; meant wraps are
written `wrapping_*`.

## 3. Build integration

- **Linux and MinGW (`make RUST=1`, done).** rustc alone, no cargo, no
  crates: `rustc --crate-type staticlib -C panic=abort -C lto=fat
  -C opt-level=3 -C overflow-checks=on src/rust/lib.rs`, once for the host
  and once with `--target x86_64-pc-windows-gnu`, into
  `build/rust/{linux,win}/libvslop_rust.a`; the C modules named in
  `RUST_REPLACES` are left out of the link. The library is `no_std` (core
  only), so it needs nothing from the C side but `abort()`, `memset` and
  `memcpy`, and no extra link libraries. `-C lto=fat` is needed: without
  it the precompiled `core` drags in a reference to `rust_eh_personality`
  that a `no_std` + `panic=abort` library does not define. No network at
  build time. `RUSTC=` picks the compiler (default: `rustc` on PATH, else
  `~/.cargo/bin/rustc`).
- **MSVC / build.bat (not done).** The same file with
  `--target x86_64-pc-windows-msvc` gives `vslop_rust.lib` for `link.exe`;
  `-C control-flow-guard` gives CFG to match `/guard:cf`. build.bat would
  need an opt-in (`set RUST=1`) and `rustup target add
  x86_64-pc-windows-msvc` on the machine. Not written, since it could not
  be run here.
- **Cargo.** Not needed for one crate without dependencies. A
  `Cargo.toml` becomes useful with cargo-fuzz or clippy in CI; it must
  then be `--offline --locked` with any crate vendored under
  `third_party/` and pinned as `tools/third_party.lock` pins C
  dependencies.

## 4. Tests, CI and fuzzing

- **One test suite for both languages.** The C module's unit test and
  fuzz target are reused unchanged, linked against the Rust library:
  `tests/test_rust_pflash.sh` (in `make test`; skips without rustc) runs
  (1) the Rust unit tests (`rustc --test`), (2)
  `tests/test_rust_pflash.c`: C and Rust in one program (C renamed with
  `-D`), the fuzz corpus, the reproducers and 2000 seeded random sequences,
  compared after every operation (return values, registers, every byte of
  the store and its guard bytes), and the CFI table for every store size
  up to 4 MB, (3) `tests/test_fw_vars.c` on the Rust chip, (4)
  `tests/fuzz/fuzz_pflash.c`'s saved inputs on the Rust chip, (5) with
  MinGW + Wine, (2) again as a Windows program. Sanity check: two
  deliberate one-character mutations of pflash.rs were both caught.
- **Fuzzing through the existing libFuzzer harness, C ABI.** No
  cargo-fuzz: the C harness links the Rust library. For coverage feedback
  from the Rust code, rustc instruments it for the same libFuzzer runtime
  (`-C passes=sancov-module -C llvm-args=-sanitizer-coverage-inline-8bit-counters
  -C llvm-args=-sanitizer-coverage-pc-table -C llvm-args=-sanitizer-coverage-trace-compares`,
  plus `-C lto=fat`); this works with the repository's clang 14 libFuzzer.
  `test_rust_pflash.c -DDIFF_FUZZ` is then a differential fuzz target (C
  vs Rust): 2 min uninstrumented (460k runs) + 90 s instrumented (310k
  runs), no difference, no crash. ASan does not instrument the Rust code;
  it does not need to for bounds (the language checks them), and the C
  side keeps ASan.
- **CI.** GitHub's Ubuntu runner images normally include rustup, so `make test`
  runs parts 1-4 there as is; part 5 needs `rustup target add
  x86_64-pc-windows-gnu`. A later step: a `make RUST=1` build in the
  Linux and Windows jobs, and the differential fuzz target in fuzz.yml.

## 5. Licence

The pilot uses no crates. Rust's own `core` (linked into the binary) is
MIT OR Apache-2.0. Rule for any later crate: GPL-3.0-or-later compatible
only (MIT, BSD, Zlib, Apache-2.0, or a dual licence that includes one of
them; since vslop moved to GPL-3.0-or-later on 2026-12-19, Apache-2.0-only
crates are fine; GPL-2.0-only ones are not), vendored and hash-pinned,
noted next to the code as CODING.md 8 asks. rust-vmm crates (`vm-memory`,
`virtio-queue`) are Apache-2.0 OR BSD-3-Clause: usable either way.

## 6. Costs and risks (measured where possible)

- **Toolchain size.** Here (already installed with rustup, `minimal`
  profile, rustc 1.100.1): `~/.rustup` 739 MB, of which 179 MB is the
  Linux std and 139 MB the `x86_64-pc-windows-gnu` std; `~/.cargo/bin`
  is small (the 606 MB `~/.cargo/registry` is other projects' crates
  cache, not needed by the pilot). An MSVC-target toolchain on the owner's
  Windows machine is a similar ~0.7-1 GB on a drive that is nearly full.
- **Build time.** The Rust library builds in under a second per target.
- **Binary size.** vslop (Linux): 684,144 -> 681,536 bytes (text
  529,599 -> 527,602); vslop.exe (MinGW): 1,296,369 -> 1,298,489 (text
  +248 bytes; stripped, both 677,888). C's `dev_pflash.o` is 1,319
  bytes of text; the Rust code (LTO, `no_std`) is the same order, plus
  ~30 bytes of panic stubs.
- **Speed.** A micro-benchmark of 66 million chip calls (array reads,
  OVMF-style byte programs, erases): C 0.123-0.130 s, Rust at opt-level 3
  0.125-0.127 s (at opt-level 2 about 10% slower; overflow checks cost
  nothing measurable). Irrelevant next to the VM exit each access costs.
- **Hardening.** `make RUST=1`'s Linux vslop loses the CET marking
  (`tools/check_hardening.py`: cet=yes -> no): rustc's stable compiler
  cannot emit IBT/SHSTK property notes (`-Z cf-protection` is nightly
  only), and one object without them clears the marking for the whole
  binary. The other mitigations (PIE, RELRO, NX, canaries in C code,
  FORTIFY) are unchanged; MinGW's are unchanged. Must be solved (stable
  `cf-protection`, or a measured decision to accept it) before Rust goes
  into a default build.
- **Two languages, two agents.** Every Rust module needs the same review
  depth as C plus Rust knowledge; the bench agent needs the toolchain
  too. Mitigation: Rust only for self-contained guest-facing parsers, each
  behind an unchanged C header, with the C version kept until the Rust
  one has run on WHP.
- **Duplicate code during the transition.** C and Rust versions of a
  module side by side must be kept in step; the differential test makes
  drift visible but doubles the change cost for that module.

## 7. Recommendation

**Keep the default build C-only. Keep this pilot as an opt-in (`make
RUST=1`), and do not port anything else yet.** The C safety work
(REVIEW_PLAN sections 3, order 1-3) protects every device at once and is
cheaper. The pilot shows the mechanics work on this project's build paths
(Linux, MinGW cross; MSVC unwritten) at negligible size and speed cost,
with the existing tests and fuzz targets reused through the C ABI.

Go further (one real guest-facing parser, REVIEW_PLAN's choice:
virtio-gpu's command decoder, with the `GuestMem` accessor above) only if
all of these hold:

1. The owner approves, and accepts a Rust toolchain on the bench and on
   his Windows machine (space on D:).
2. `make RUST=1` vslop.exe has run on WHP (the bench: OVMF + `-bios-vars`
   setvar across a restart, as `tests/test_uefi_flash.sh` part 1 does on
   KVM).
3. The CET marking question is settled for Linux, and an MSVC build with
   CFG is written and passes `check_hardening.py --msvc`.
4. CI builds `RUST=1` on Linux and Windows and runs the differential fuzz
   target nightly.
5. The next module is a new or rewritten parser whose C version has had a
   memory-safety finding or is about to be written, not a stable, already
   fuzzed module (porting those buys little).

Stop (remove `src/rust/` and the Makefile block) if the toolchain cannot
be kept on the bench, or if a year passes with no second module.

## 8. What was ported and tested (2026-12-19)

`src/rust/pflash.rs`: the -bios-vars CFI flash chip, the C version
`src/dev/dev_pflash.c` (127 lines) line for line, 303 lines with comments
and its own unit tests. Chosen because it is the smallest guest-facing
device with a clear spec (QEMU pflash_cfi01 / OVMF's QemuFlash.c), a pure
state machine (no guest RAM, no lock, no host calls), and with a unit test,
a fuzz target and a real-firmware test already in place.

| Check | C build | `make RUST=1` |
|---|---|---|
| `tests/test_fw_vars.c` (64 checks) | pass | pass |
| fuzz_pflash corpus + reproducers (ASan/UBSan on the C side) | pass | pass |
| C vs Rust, 2000 random runs + corpus, 254,630 operations | - | identical |
| the same as a Windows program under Wine (300 runs) | - | identical |
| libFuzzer differential, 3.5 min, 770k runs | - | no difference |
| `tests/test_uefi_flash.sh` on KVM: real OVMF, setvar across restarts (one image and split CODE+VARS), Linux efivarfs, Secure Boot shim -> GRUB -> signed kernel | pass | pass |
| WHP | (bench, 2026-12-18) | **not run** |
