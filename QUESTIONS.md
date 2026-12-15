# Open questions

Things that came up while continuing the project autonomously and need your
input or a judgment call, rather than something I could resolve or verify
myself from this sandbox (no Windows, no WHP SDK, no `/dev/kvm`).

## 1. Access to a real Windows + WHP machine (blocks everything past Stage 0)

Every roadmap stage after 0 depends on actually compiling and running
`vmmin.c` on Windows with Hyper-V Platform enabled. I can keep doing static
review, Linux-side test tooling, and docs indefinitely, but none of it
substitutes for that first real build-and-run. Do you have access to such a
machine, and if so, is there anything useful I can prep to make that session
faster (e.g. a short compile-error-triage checklist, which I've started in
WHP_VERIFY.md)?

## 2. Should Stage 2 work start before Stage 0 passes?

AGENTS.md rule 3 says "fix one thing at a time; re-run bootdemo.img after
each change," and ROADMAP.md says not to start a stage until the current one
passes on real Windows. I've been holding off on writing any Stage 2 device
modules (PIC/PIT/i8042/CMOS/VGA registers/ATA) for that reason - everything
I've done this pass is review and tooling, not new emulated hardware. Confirm
that's the right call, or tell me if you'd rather I draft Stage 2 modules now
(untested) so they're ready to try once Stage 0 lands.

## 3. Mouse callback calling convention (`int74` in vmmin.c)

Flagged in ARCHITECTURE.md: `int74()` pushes the mouse packet (status/X/Y)
onto the guest stack and jumps into the registered handler, but never sets
AX/BX/CX/DX. I don't have confident, verified recall of whether the real
BIOS INT 15h/AX=C207h "set mouse handler" convention expects the packet in
registers or on the stack (and in what order) - I found conflicting
possibilities in memory and didn't want to guess at something that would fail
silently (wrong mouse data, no crash) rather than loudly. Options:
- Leave it for the Windows-side session to check against Ralf Brown's
  Interrupt List or real CTMOUSE source once real hardware is available.
- I can look it up now if you'd rather - that needs a new URL approval
  (outbound network access is gated in this sandbox) since it's outside the
  current allowlist.
Not urgent either way: `bootdemo.img` doesn't exercise the mouse at all.

## 4. CI scope

I added `.github/workflows/linux-tests.yml` (compiles `vmmin_kvm.c`, runs
`vmmin_emu.py` against `bootdemo.img` on every push - both Linux-only, no
Windows involved). Do you want this to stay Linux-only as a baseline smoke
test, or would it be worth adding a self-hosted Windows runner later to
actually build `vmmin.c` and (eventually) run it headless, once Stage 0 is
further along?

## 5. Housekeeping: the orphaned `vmmin` GitHub repo

Already mentioned once, repeating since it's still unresolved: an empty
private repo named `vmmin` (from before the project was renamed to
`VirtualSlop`) still exists under c0nfund0 on GitHub. I have no delete
capability through the tools available to me - you'll need to remove it
manually if you don't want it lying around.
