/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop_snap.h - device-state snapshots (Stage V, docs/ROADMAP.md).
 *
 * Included by vslop_core.h, after every Stage 2 module it touches (PIC, PIT,
 * port 61h, CMOS/RTC, i8042, UART) and after `ram`/`ram_size`/`ram_high`.
 *
 * Scope: guest RAM, the Stage 2 legacy device modules, and (since the
 * second increment) per-vCPU state - GPRs, RIP, RFLAGS, control registers,
 * EFER, every segment and table register with its full hidden state, the
 * guest's own debug registers, and whether each CPU is halted
 * (cpu_state_get()/cpu_state_set(), struct CpuState below). NOT covered
 * yet, and this matters for correctness, not just completeness: the local
 * APIC's own internal state and any pending interrupt/exception event the
 * hypervisor is holding (a separate API on both platforms - KVM_GET_LAPIC/
 * WHvGetVirtualProcessorInterruptControllerState2, not plain register
 * get/set - struct CpuState's own comment says more), x87/SSE state, and
 * every later device module (VGA/CRTC, PCI config space, AHCI/IDE, xHCI and
 * USB HID, e1000e, the I/O APIC and local APIC's device-level state, the
 * TPM). Disk *contents* and open network connections are out of scope by
 * design (see docs/ROADMAP.md's Stage V section).
 *
 * Because of those gaps, `snap_load()` is still a tested primitive only:
 * it round-trips the sections below correctly (tests/test_snapshot.c,
 * known register values, no hypervisor needed - cpu_state_get()/set()'s
 * real ioctl/WHP-call marshaling is compile-checked, not behaviourally
 * tested, same as everything else in this codebase that needs real
 * hardware), but nothing in this codebase calls it on a live guest yet.
 * Doing so today could still resume a guest that was about to take an
 * interrupt as if it had vanished, or lose the local APIC's own counters -
 * exactly the "resumes subtly wrong rather than visibly broken" failure
 * the design doc warns about, just narrowed from "the whole machine" to
 * "APIC and pending events" now that the rest of the CPU state is covered.
 * `snap_save()` has no such problem (dumping the current state to a file
 * is harmless at any point) and is wired into the control port as
 * "snapshot save NAME".
 *
 * Format: a small header, then length-prefixed, tagged sections, one per
 * module, so a future vslop with new or changed modules can skip sections it
 * does not recognise, and a snapshot from an old vslop fails to load with a
 * clear error instead of silently misreading new-format data as old. Every
 * field is written and read at an explicit width (never a raw struct
 * memcpy), so the byte layout does not depend on this build's struct padding.
 *
 * Clocks (the design's "one non-obvious correctness trap"): the PIT
 * counters and the CMOS periodic/update-ended timers do not store wall-clock
 * time, they store a host_ns() instant (t0, or the next-due instant) that
 * every read measures elapsed real time against. Saved as an absolute
 * instant, that instant is in the past by however long the snapshot sat on
 * disk, and the first read after loading would see a huge elapsed time and
 * either report nonsense or fire a storm of "missed" timer interrupts
 * catching up. Fixed by saving every such field as its *offset* from "now"
 * (snap_t_save) and re-anchoring it to the restore instant's "now" on load
 * (snap_t_load) - the offset, not the instant, is what is actually saved.
 * A zero instant means "nothing scheduled" in every one of these fields
 * (checked against each field's own code before relying on it here) and
 * is passed through unchanged, never offset.
 *
 * Size limit (2026-12-17, bench report 18:13): the whole snapshot is built
 * in one in-memory buffer and written/read with a single host_save_file()/
 * host_pread() call, both of which take a 32-bit length. A snapshot whose
 * total size (dominated by RAM) would reach 4 GiB is refused outright by
 * snap_save()/snap_load() rather than silently truncated, which is what a
 * version-1 build of this file did. Lifting this needs a streaming
 * file-write primitive (write the header, then RAM, then the device
 * sections, in bounded chunks at increasing file offsets) that the host
 * contract does not have yet - not attempted this round.
 */

/* Where "snapshot save NAME" (src/control.h) writes, and the only thing
 * that bounds it: by default the directory vslop was started in, or
 * wherever `-snapdir DIR` says. Fixes bench report 2026-12-17 18:13
 * (security): NAME used to be passed straight to host_save_file() as a
 * path, so a token holder could write to any file vslop's process can
 * reach - overwriting another instance's disk, for one. snap_name_ok()
 * below requires a bare file name (no `/`, `\`, `:`, not "." or "..", not
 * empty) and snap_path() joins it to this fixed directory, the same
 * "only the folder named at start, never a path from the client" rule
 * tools/vslop_mgr.py already relies on for disk images.
 * Fixes bench report 2026-12-17 18:33 (Windows): a name Windows treats
 * specially must be refused too, the same rule tools/vslop_mgr.py's
 * WIN_DEVICES already applies to disk image names, ported here so it is
 * enforced (and tested) on both builds rather than only where it would
 * actually bite: a trailing `.` or ` ` (Windows silently drops both, so
 * "snap.bin." would be read back as "snap.bin", not what was asked for),
 * and the part before the first `.`, case-insensitively, being a device
 * name (CON, PRN, AUX, NUL, CONIN$, CONOUT$, CLOCK$, COM0-9, LPT0-9) -
 * `snapshot save COM9` on a Windows host does not create an ordinary file
 * at all. */
static const char *g_snapdir = ".";
static int snap_name_ok(const char *s, size_t n)
{
    if (!n || n > 200) return 0;
    if (n == 1 && s[0] == '.') return 0;
    if (n == 2 && s[0] == '.' && s[1] == '.') return 0;
    if (s[n - 1] == '.' || s[n - 1] == ' ') return 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] == '/' || s[i] == '\\' || s[i] == ':' || s[i] == 0) return 0;
    size_t base_n = 0;
    while (base_n < n && s[base_n] != '.') base_n++;
    while (base_n > 0 && s[base_n - 1] == ' ') base_n--;   /* trailing spaces before the dot (or the end) */
    if (base_n > 0 && base_n <= 7) {
        char up[8];
        for (size_t i = 0; i < base_n; i++) {
            char c = s[i];
            up[i] = (char)(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
        }
        up[base_n] = 0;
        static const char *const win_dev[] = {
            "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$",
            "COM0", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
            "LPT0", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
        };
        for (size_t i = 0; i < sizeof win_dev / sizeof win_dev[0]; i++)
            if (!strcmp(up, win_dev[i])) return 0;
    }
    return 1;
}
/* 1 = ok, *out holds the joined path; 0 = name rejected or too long. */
static int snap_path(const char *name, size_t n, char *out, size_t outn)
{
    if (!snap_name_ok(name, n)) return 0;
    size_t dn = strlen(g_snapdir);
    if (dn + 1 + n + 1 > outn) return 0;
    memcpy(out, g_snapdir, dn);
    out[dn] = '/';
    memcpy(out + dn + 1, name, n);
    out[dn + 1 + n] = 0;
    return 1;
}

#define SNAP_MAGIC 0x504E5356u   /* "VSNP" little-endian */
/* Version 2 (2026-12-17, bench report 18:13): section lengths widened from
 * u32 to u64 - a RAM section at exactly 4 GiB wrote a u32 length of 0 under
 * version 1, truncating the file to a few hundred bytes while still
 * replying "OK snapshot saved". No version-1 file has ever been produced
 * outside a small (16 MB) bench test, so this is a clean break, not a
 * migration.
 * Version 3 (2026-12-17): added SNAP_T_CPU, one section per vCPU. Loading a
 * version-2 file now fails the version check instead of silently treating
 * it as having zero CPU sections (which snap_apply()'s own required-section
 * check would also now catch, since cpu_required is never 0 - g_ncpu is at
 * least 1 - but failing at the header is the clearer error). No version-2
 * file has been produced outside this repository's own tests either. */
#define SNAP_VERSION 3u

typedef struct { uint8_t *p; size_t n, cap; } SnapBuf;

/* Grows b by n bytes and returns a pointer to the new space (uninitialised,
 * for the caller to fill in-place) - lets a large block (RAM) land directly
 * in the output buffer with no separate scratch copy. NULL on allocation
 * failure; b is then safe to free() (left in a consistent, possibly
 * smaller-than-requested state) but must not be used further. */
static uint8_t *snap_reserve(SnapBuf *b, size_t n)
{
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        while (c < b->n + n) c *= 2;
        uint8_t *q = (uint8_t *)realloc(b->p, c);
        if (!q) return NULL;
        b->p = q; b->cap = c;
    }
    uint8_t *at = b->p + b->n;
    b->n += n;
    return at;
}
static void snap_put(SnapBuf *b, const void *d, size_t n)
{
    uint8_t *at = snap_reserve(b, n);
    if (!at) { free(b->p); b->p = NULL; b->cap = b->n = 0; return; }   /* caller checks b->p */
    memcpy(at, d, n);
}
static void snap_pu8(SnapBuf *b, uint8_t v) { snap_put(b, &v, 1); }
static void snap_pu16(SnapBuf *b, uint16_t v) { uint8_t t[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; snap_put(b, t, 2); }
static void snap_pu32(SnapBuf *b, uint32_t v)
{ uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }; snap_put(b, t, 4); }
static void snap_pu64(SnapBuf *b, uint64_t v) { snap_pu32(b, (uint32_t)v); snap_pu32(b, (uint32_t)(v >> 32)); }

/* A section: 4-byte tag, 8-byte length, then that many bytes - written by
 * building the section body into its own SnapBuf first, so its length is
 * known before the header goes out. (RAM is the one section big enough to
 * matter; snap_build() below writes it directly into the output buffer
 * with this same tag+length framing instead of through here, to avoid a
 * redundant copy - see its comment.) */
static void snap_section(SnapBuf *out, uint32_t tag, SnapBuf *body)
{
    snap_pu32(out, tag);
    snap_pu64(out, (uint64_t)body->n);
    snap_put(out, body->p, body->n);
    free(body->p);
}

typedef struct { const uint8_t *p; size_t n, i; int bad; } SnapRd;
static int snap_gu8(SnapRd *r, uint8_t *v) { if (r->bad || r->i + 1 > r->n) { r->bad = 1; return 0; } *v = r->p[r->i++]; return 1; }
static int snap_gu16(SnapRd *r, uint16_t *v)
{
    uint8_t a, b;
    if (!snap_gu8(r, &a) || !snap_gu8(r, &b)) return 0;
    *v = (uint16_t)(a | (b << 8)); return 1;
}
static int snap_gu32(SnapRd *r, uint32_t *v)
{
    if (r->bad || r->i + 4 > r->n) { r->bad = 1; return 0; }
    *v = (uint32_t)r->p[r->i] | ((uint32_t)r->p[r->i + 1] << 8) | ((uint32_t)r->p[r->i + 2] << 16) | ((uint32_t)r->p[r->i + 3] << 24);
    r->i += 4; return 1;
}
static int snap_gu64(SnapRd *r, uint64_t *v)
{
    uint32_t lo, hi;
    if (!snap_gu32(r, &lo) || !snap_gu32(r, &hi)) return 0;
    *v = (uint64_t)lo | ((uint64_t)hi << 32); return 1;
}
static int snap_get(SnapRd *r, void *d, size_t n)
{
    if (r->bad || r->i + n > r->n) { r->bad = 1; return 0; }
    memcpy(d, r->p + r->i, n); r->i += n; return 1;
}

/* host_ns()-relative field <-> save-time-independent offset: see the file
 * comment's "Clocks" paragraph. 0 ("nothing scheduled"/"never touched") is
 * never offset, in either direction. */
static uint64_t snap_t_save(uint64_t now, uint64_t t) { return t ? now - t : 0; }
static uint64_t snap_t_load(uint64_t now, uint64_t off) { return off ? now - off : 0; }

#define SNAP_TAG4(a, b, c, d) ((uint32_t)(uint8_t)(a) | ((uint32_t)(uint8_t)(b) << 8) | \
                                ((uint32_t)(uint8_t)(c) << 16) | ((uint32_t)(uint8_t)(d) << 24))
#define SNAP_T_RAM  SNAP_TAG4('R', 'A', 'M', '0')
#define SNAP_T_PIC  SNAP_TAG4('P', 'I', 'C', '0')
#define SNAP_T_PIT  SNAP_TAG4('P', 'I', 'T', '0')
#define SNAP_T_P61  SNAP_TAG4('P', '6', '1', '0')
#define SNAP_T_CMOS SNAP_TAG4('C', 'M', 'S', '0')
#define SNAP_T_KBD  SNAP_TAG4('K', 'B', 'D', '0')
#define SNAP_T_UART SNAP_TAG4('U', 'R', 'T', '0')
#define SNAP_T_CPU  SNAP_TAG4('C', 'P', 'U', '0')   /* one section per vCPU; the index is its first field */

/* Per-vCPU state (Stage V design's own checklist). A segment or table
 * register's `attrib` is the standard hardware "access rights" encoding
 * (Intel SDM Vol 3C 24.4.1, also what VMX/VMCB and - recalled, not checked
 * against the real header here - WHV_X64_SEGMENT_REGISTER.Attributes use):
 * bits 3:0 type, 4 S, 6:5 DPL, 7 present, 12 AVL, 13 L, 14 D/B, 15 G. Both
 * platforms' cpu_state_get()/cpu_state_set() convert their own register
 * shape into and out of this one, so the section format does not depend on
 * either platform's struct layout.
 * Deliberately NOT included, and this is a correctness gap for actually
 * restoring a guest (same reasoning as every other gap in this file):
 * the local APIC's own internal state (ID, TPR, ICR, timer, IRR/ISR/TMR -
 * a separate hypervisor API on both platforms, KVM_GET_LAPIC /
 * WHvGetVirtualProcessorInterruptControllerState2, not plain register
 * get/set) and any pending interrupt or exception event the hypervisor is
 * holding for next entry. Until both exist, a restore could resume a
 * guest that was about to take an interrupt as if that interrupt had
 * vanished - silently wrong, not visibly broken - so `snap_load()` stays
 * a tested-primitive-only exactly as before this increment, now for one
 * more reason on top of RAM/devices already being incomplete elsewhere. */
typedef struct { uint16_t selector, attrib; uint32_t limit; uint64_t base; } SegState;
typedef struct CpuState {
    uint64_t gpr[16];       /* rax rcx rdx rbx rsp rbp rsi rdi r8-r15 */
    uint64_t rip, rflags;
    uint64_t cr0, cr2, cr3, cr4, cr8, efer;
    SegState seg[6];        /* cs ss ds es fs gs, in that order */
    SegState ldtr, tr;
    uint64_t gdtr_base, idtr_base;
    uint16_t gdtr_limit, idtr_limit;
    uint64_t dr[4], dr6, dr7;   /* the guest's own, if it uses them - not gdb's (src/gdbstub.h keeps those separately) */
    int halted;              /* parked in HLT: KVM_MP_STATE_HALTED / WHP's HaltSuspend */
} CpuState;

static void snap_put_seg(SnapBuf *b, const SegState *s)
{ snap_pu16(b, s->selector); snap_pu16(b, s->attrib); snap_pu32(b, s->limit); snap_pu64(b, s->base); }
static int snap_get_seg(SnapRd *r, SegState *s)
{ return snap_gu16(r, &s->selector) && snap_gu16(r, &s->attrib) && snap_gu32(r, &s->limit) && snap_gu64(r, &s->base); }

static void snap_save_cpu(SnapBuf *out, int cpu)
{
    CpuState s;
    memset(&s, 0, sizeof s);
    if (!cpu_state_get(cpu, &s)) return;
    SnapBuf b = { 0 };
    snap_pu32(&b, (uint32_t)cpu);
    for (int i = 0; i < 16; i++) snap_pu64(&b, s.gpr[i]);
    snap_pu64(&b, s.rip); snap_pu64(&b, s.rflags);
    snap_pu64(&b, s.cr0); snap_pu64(&b, s.cr2); snap_pu64(&b, s.cr3);
    snap_pu64(&b, s.cr4); snap_pu64(&b, s.cr8); snap_pu64(&b, s.efer);
    for (int i = 0; i < 6; i++) snap_put_seg(&b, &s.seg[i]);
    snap_put_seg(&b, &s.ldtr); snap_put_seg(&b, &s.tr);
    snap_pu64(&b, s.gdtr_base); snap_pu64(&b, s.idtr_base);
    snap_pu16(&b, s.gdtr_limit); snap_pu16(&b, s.idtr_limit);
    for (int i = 0; i < 4; i++) snap_pu64(&b, s.dr[i]);
    snap_pu64(&b, s.dr6); snap_pu64(&b, s.dr7);
    snap_pu8(&b, (uint8_t)s.halted);
    snap_section(out, SNAP_T_CPU, &b);
}
static int snap_load_cpu(SnapRd *r, uint32_t *cpu_out)
{
    CpuState s;
    memset(&s, 0, sizeof s);
    uint32_t cpu;
    uint8_t halted;
    if (!snap_gu32(r, &cpu)) return 0;
    for (int i = 0; i < 16; i++) if (!snap_gu64(r, &s.gpr[i])) return 0;
    if (!snap_gu64(r, &s.rip) || !snap_gu64(r, &s.rflags)) return 0;
    if (!snap_gu64(r, &s.cr0) || !snap_gu64(r, &s.cr2) || !snap_gu64(r, &s.cr3) ||
        !snap_gu64(r, &s.cr4) || !snap_gu64(r, &s.cr8) || !snap_gu64(r, &s.efer)) return 0;
    for (int i = 0; i < 6; i++) if (!snap_get_seg(r, &s.seg[i])) return 0;
    if (!snap_get_seg(r, &s.ldtr) || !snap_get_seg(r, &s.tr)) return 0;
    if (!snap_gu64(r, &s.gdtr_base) || !snap_gu64(r, &s.idtr_base)) return 0;
    if (!snap_gu16(r, &s.gdtr_limit) || !snap_gu16(r, &s.idtr_limit)) return 0;
    for (int i = 0; i < 4; i++) if (!snap_gu64(r, &s.dr[i])) return 0;
    if (!snap_gu64(r, &s.dr6) || !snap_gu64(r, &s.dr7) || !snap_gu8(r, &halted)) return 0;
    s.halted = halted;
    if (cpu >= (uint32_t)g_ncpu) return 0;
    *cpu_out = cpu;
    return cpu_state_set((int)cpu, &s);
}

static void snap_save_pic(SnapBuf *out)
{
    SnapBuf b = { 0 };
    const Pic *ps[2] = { &pic_m, &pic_s };
    for (int i = 0; i < 2; i++) {
        const Pic *p = ps[i];
        snap_pu8(&b, p->irr); snap_pu8(&b, p->isr); snap_pu8(&b, p->imr);
        snap_pu32(&b, (uint32_t)p->init); snap_pu32(&b, (uint32_t)p->icw_idx); snap_pu32(&b, (uint32_t)p->icw_n);
        snap_pu8(&b, p->vector_base); snap_pu8(&b, (uint8_t)p->read_isr); snap_pu8(&b, p->line);
    }
    snap_section(out, SNAP_T_PIC, &b);
}
static int snap_load_pic(SnapRd *r)
{
    Pic loaded[2];
    for (int i = 0; i < 2; i++) {
        Pic *p = &loaded[i];
        uint32_t init, icw_idx, icw_n;
        uint8_t read_isr;
        if (!snap_gu8(r, &p->irr) || !snap_gu8(r, &p->isr) || !snap_gu8(r, &p->imr) ||
            !snap_gu32(r, &init) || !snap_gu32(r, &icw_idx) || !snap_gu32(r, &icw_n) ||
            !snap_gu8(r, &p->vector_base) || !snap_gu8(r, &read_isr) || !snap_gu8(r, &p->line)) return 0;
        p->init = (int)init; p->icw_idx = (int)icw_idx; p->icw_n = (int)icw_n; p->read_isr = read_isr;
    }
    pic_m = loaded[0]; pic_s = loaded[1];
    return 1;
}

static void snap_save_pit(SnapBuf *out, uint64_t now)
{
    SnapBuf b = { 0 };
    for (int i = 0; i < 3; i++) {
        const Counter *c = &pit_ctr[i];
        snap_pu16(&b, c->reload); snap_pu8(&b, c->rl); snap_pu8(&b, c->mode);
        snap_pu8(&b, c->write_phase); snap_pu8(&b, c->write_lo); snap_pu8(&b, c->read_phase);
        snap_pu8(&b, (uint8_t)c->latched); snap_pu16(&b, c->latch_val);
        snap_pu64(&b, snap_t_save(now, c->t0));
    }
    snap_pu64(&b, snap_t_save(now, pit_irq_at));
    snap_section(out, SNAP_T_PIT, &b);
}
static int snap_load_pit(SnapRd *r, uint64_t now)
{
    Counter loaded[3];
    for (int i = 0; i < 3; i++) {
        Counter *c = &loaded[i];
        uint8_t latched;
        uint64_t t0off;
        if (!snap_gu16(r, &c->reload) || !snap_gu8(r, &c->rl) || !snap_gu8(r, &c->mode) ||
            !snap_gu8(r, &c->write_phase) || !snap_gu8(r, &c->write_lo) || !snap_gu8(r, &c->read_phase) ||
            !snap_gu8(r, &latched) || !snap_gu16(r, &c->latch_val) || !snap_gu64(r, &t0off)) return 0;
        c->latched = latched; c->t0 = snap_t_load(now, t0off);
    }
    uint64_t irqoff;
    if (!snap_gu64(r, &irqoff)) return 0;
    memcpy(pit_ctr, loaded, sizeof pit_ctr);
    pit_irq_at = snap_t_load(now, irqoff);
    return 1;
}

static void snap_save_port61(SnapBuf *out, uint64_t now)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, port61);
    snap_pu64(&b, snap_t_save(now, port61_t0));
    snap_pu64(&b, snap_t_save(now, port61_read_at));
    snap_section(out, SNAP_T_P61, &b);
}
static int snap_load_port61(SnapRd *r, uint64_t now)
{
    uint8_t v; uint64_t t0off, raoff;
    if (!snap_gu8(r, &v) || !snap_gu64(r, &t0off) || !snap_gu64(r, &raoff)) return 0;
    port61 = v; port61_t0 = snap_t_load(now, t0off); port61_read_at = snap_t_load(now, raoff);
    return 1;
}

static void snap_save_cmos(SnapBuf *out, uint64_t now)
{
    SnapBuf b = { 0 };
    snap_put(&b, cmos, sizeof cmos);
    snap_pu8(&b, cmos_idx);
    snap_pu64(&b, snap_t_save(now, rtc_per_next));
    snap_pu64(&b, snap_t_save(now, rtc_upd_next));
    snap_pu64(&b, snap_t_save(now, rtc_irq_at));
    snap_section(out, SNAP_T_CMOS, &b);
}
static int snap_load_cmos(SnapRd *r, uint64_t now)
{
    uint8_t loaded[sizeof cmos], idx;
    uint64_t peroff, updoff, irqoff;
    if (!snap_get(r, loaded, sizeof loaded) || !snap_gu8(r, &idx) ||
        !snap_gu64(r, &peroff) || !snap_gu64(r, &updoff) || !snap_gu64(r, &irqoff)) return 0;
    memcpy(cmos, loaded, sizeof cmos); cmos_idx = idx;
    rtc_per_next = snap_t_load(now, peroff); rtc_upd_next = snap_t_load(now, updoff); rtc_irq_at = snap_t_load(now, irqoff);
    return 1;
}

static void snap_put_kbdbyte(SnapBuf *b, const KbdByte *k)
{ snap_pu8(b, k->b); snap_pu8(b, k->aux); snap_pu8(b, k->has_key); snap_pu16(b, k->key); }
static int snap_get_kbdbyte(SnapRd *r, KbdByte *k)
{ return snap_gu8(r, &k->b) && snap_gu8(r, &k->aux) && snap_gu8(r, &k->has_key) && snap_gu16(r, &k->key); }

static void snap_save_kbd(SnapBuf *out)
{
    SnapBuf b = { 0 };
    for (int i = 0; i < 16; i++) snap_put_kbdbyte(&b, &i8042_q[i]);
    snap_pu8(&b, (uint8_t)i8042_qn);
    snap_put_kbdbyte(&b, &i8042_out);
    snap_pu8(&b, (uint8_t)i8042_obf); snap_pu8(&b, (uint8_t)i8042_last_cmd);
    snap_pu8(&b, (uint8_t)i8042_pending); snap_pu8(&b, (uint8_t)i8042_dev_arg);
    snap_pu8(&b, i8042_cmdbyte); snap_pu8(&b, i8042_outport);
    snap_pu16(&b, kbd_last_key); snap_pu8(&b, (uint8_t)kbd_last_valid); snap_pu8(&b, (uint8_t)kbd_e0_pending);
    LOCK();
    unsigned qn = kq_w - kq_r; if (qn > 128) qn = 128;   /* quiesced before a save; LOCK() is just consistency */
    snap_pu8(&b, (uint8_t)(qn & 0xFF)); snap_pu8(&b, (uint8_t)(qn >> 8));
    for (unsigned i = 0; i < qn; i++) snap_put_kbdbyte(&b, &kq[(kq_r + i) % 128]);
    UNLOCK();
    snap_section(out, SNAP_T_KBD, &b);
}
static int snap_load_kbd(SnapRd *r)
{
    KbdByte q[16], out_b;
    uint8_t qn8, obf, last_cmd, pending, dev_arg, cmdbyte, outport, last_valid, e0, qlo, qhi;
    uint16_t last_key;
    for (int i = 0; i < 16; i++) if (!snap_get_kbdbyte(r, &q[i])) return 0;
    if (!snap_gu8(r, &qn8) || !snap_get_kbdbyte(r, &out_b) ||
        !snap_gu8(r, &obf) || !snap_gu8(r, &last_cmd) || !snap_gu8(r, &pending) || !snap_gu8(r, &dev_arg) ||
        !snap_gu8(r, &cmdbyte) || !snap_gu8(r, &outport) ||
        !snap_gu16(r, &last_key) || !snap_gu8(r, &last_valid) || !snap_gu8(r, &e0) ||
        !snap_gu8(r, &qlo) || !snap_gu8(r, &qhi)) return 0;
    unsigned qn = (unsigned)qlo | ((unsigned)qhi << 8);
    if (qn > 128) return 0;
    KbdByte kqtmp[128];
    for (unsigned i = 0; i < qn; i++) if (!snap_get_kbdbyte(r, &kqtmp[i])) return 0;
    memcpy(i8042_q, q, sizeof i8042_q); i8042_qn = qn8; i8042_out = out_b;
    i8042_obf = obf; i8042_last_cmd = last_cmd; i8042_pending = pending; i8042_dev_arg = dev_arg;
    i8042_cmdbyte = cmdbyte; i8042_outport = outport;
    kbd_last_key = last_key; kbd_last_valid = last_valid; kbd_e0_pending = e0;
    LOCK();
    kq_r = 0; kq_w = qn;
    for (unsigned i = 0; i < qn; i++) kq[i] = kqtmp[i];
    UNLOCK();
    return 1;
}

static void snap_save_uart(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, com1.ier); snap_pu8(&b, com1.lcr); snap_pu8(&b, com1.mcr); snap_pu8(&b, com1.scr);
    snap_pu8(&b, com1.dll); snap_pu8(&b, com1.dlm); snap_pu8(&b, com1.fcr);
    snap_pu8(&b, (uint8_t)com1.thr_ipending); snap_pu8(&b, (uint8_t)com1.tx_held);
    LOCK();
    unsigned n = com1.rx_w - com1.rx_r; if (n > sizeof com1.rx) n = sizeof com1.rx;
    snap_pu16(&b, (uint16_t)n);
    for (unsigned i = 0; i < n; i++) snap_pu8(&b, com1.rx[(com1.rx_r + i) % sizeof com1.rx]);
    UNLOCK();
    snap_section(out, SNAP_T_UART, &b);
}
static int snap_load_uart(SnapRd *r)
{
    uint8_t ier, lcr, mcr, scr, dll, dlm, fcr, thr_ip, tx_held;
    uint16_t n;
    if (!snap_gu8(r, &ier) || !snap_gu8(r, &lcr) || !snap_gu8(r, &mcr) || !snap_gu8(r, &scr) ||
        !snap_gu8(r, &dll) || !snap_gu8(r, &dlm) || !snap_gu8(r, &fcr) ||
        !snap_gu8(r, &thr_ip) || !snap_gu8(r, &tx_held) || !snap_gu16(r, &n)) return 0;
    if (n > sizeof com1.rx) return 0;
    uint8_t rx[sizeof com1.rx];
    for (unsigned i = 0; i < n; i++) if (!snap_gu8(r, &rx[i])) return 0;
    com1.ier = ier; com1.lcr = lcr; com1.mcr = mcr; com1.scr = scr;
    com1.dll = dll; com1.dlm = dlm; com1.fcr = fcr;
    com1.thr_ipending = thr_ip; com1.tx_held = tx_held;
    LOCK();
    com1.rx_r = 0; com1.rx_w = n;
    for (unsigned i = 0; i < n; i++) com1.rx[i] = rx[i];
    UNLOCK();
    return 1;
}

/* Builds the whole snapshot in memory and writes it with one host_save_file()
 * call (the same "replace atomically" primitive -tpm's state uses) - simple
 * and correct, not yet the "write only the changed pages" optimisation the
 * design's "Fast restore" section describes for later.
 * RAM is written straight into `b` with snap_reserve() (bench report
 * 18:13: building it into a separate `ramb` first, as every other section
 * does through snap_section(), held it three times over at the peak -
 * `ram` itself, `ramb`'s copy, and `b` growing to include a second copy -
 * which for a multi-GB guest is a multi-GB extra. This still leaves two
 * copies (`ram`, and the RAM-sized part of `b`): the zero-extra-copy
 * version would write straight to the host file in chunks instead of
 * building `b` in memory at all, which needs a streaming file-write
 * primitive this host contract does not have yet (see snap_save()).
 * Split from the file I/O (snap_save() below) so tests/test_snapshot.c can
 * build and parse a snapshot entirely in memory. 1 = ok, *out is the caller's
 * to free(); 0 leaves *out untouched. */
static int snap_build(SnapBuf *out)
{
    uint64_t now = host_ns();
    SnapBuf b = { 0 };
    snap_pu32(&b, SNAP_MAGIC);
    snap_pu32(&b, SNAP_VERSION);
    snap_pu32(&b, ram_size);
    snap_pu64(&b, ram_high);
    uint64_t total = gpa_total();
    snap_pu32(&b, SNAP_T_RAM);
    snap_pu64(&b, total);
    if (total) {
        uint8_t *at = snap_reserve(&b, (size_t)total);
        if (!at) { free(b.p); return 0; }
        gpa_save_all(at);
    }
    snap_save_pic(&b);
    snap_save_pit(&b, now);
    snap_save_port61(&b, now);
    snap_save_cmos(&b, now);
    snap_save_kbd(&b);
    snap_save_uart(&b);
    for (int i = 0; i < g_ncpu && i < 64; i++) snap_save_cpu(&b, i);
    if (!b.p) return 0;
    *out = b;
    return 1;
}
/* 1 = a file is already at path. Bench report 2026-12-17 18:33 (data
 * loss): host_save_file() replaces whatever is there - fine for -tpm
 * FILE, whose whole point is updating the same file every time, wrong
 * for a snapshot, since the working folder its relative NAME resolves
 * into is also where the running VM's own disk, TPM state and config live
 * (tools/vslop_mgr.py starts each instance in its own folder next to
 * them): "snapshot save dos.img" must not silently turn the VM's disk
 * into a RAM dump. No "overwrite anyway" option yet - deliberately, to
 * keep refusing this a safe default rather than something a client can be
 * tricked into bypassing; add one later if it turns out to be missed. */
static int snap_exists(const char *path)
{
    HostFile f; int ro;
    if (!host_open(&f, path, 0, &ro)) return 0;
    host_close(f);
    return 1;
}
/* host_save_file()'s length is a single uint32_t, same limit as
 * snap_load()'s host_pread() above: refuse cleanly past it rather than
 * repeat the truncate-and-say-"OK" bug (bench report 18:13) the other way. */
static int snap_save(const char *path)
{
    if (gpa_total() > 0xFFF00000u) return 0;   /* RAM alone would already not fit; don't even build it */
    if (snap_exists(path)) return 0;
    SnapBuf out;
    if (!snap_build(&out)) return 0;
    int ok = out.n <= 0xFFFFFFFFu && host_save_file(path, out.p, (uint32_t)out.n);
    free(out.p);
    return ok;
}

/* Parses and applies every section in buf to the running machine. A tested
 * primitive, not a safe runtime action (see the file comment): nothing in
 * this codebase calls it on a live guest yet. 1 = ok; 0 on a
 * truncated/corrupt buffer, a version mismatch, a RAM size that does not
 * match this machine's current -m / configuration (loading into a
 * different-sized RAM buffer would corrupt it, not "mostly work"), or a
 * required section missing - including one truncated clean off the end,
 * which otherwise looks like a shorter-but-well-formed file instead of a
 * damaged one, since an unrecognised tag is deliberately not an error (the
 * forward-compat an old vslop needs to skip a newer one's extra sections). */
#define SNAP_REQUIRED (1u << 0 | 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6)
MAYBE_UNUSED static int snap_apply(const uint8_t *buf, size_t sz)
{
    SnapRd r = { buf, sz, 0, 0 };
    uint32_t magic, version, rsz; uint64_t rhigh;
    if (!snap_gu32(&r, &magic) || magic != SNAP_MAGIC || !snap_gu32(&r, &version) || version != SNAP_VERSION ||
        !snap_gu32(&r, &rsz) || !snap_gu64(&r, &rhigh) || rsz != ram_size || rhigh != ram_high)
        return 0;
    uint64_t now = host_ns();
    uint32_t seen = 0;
    uint64_t cpu_seen = 0;   /* bit i: a SNAP_T_CPU section for vCPU i was seen and applied */
    int ok = 1;
    while (ok && r.i < r.n) {
        uint32_t tag;
        uint64_t len;
        /* `len > r.n - r.i`, not `r.i + len > r.n`: r.i <= r.n always holds
         * here, so r.n - r.i cannot wrap, where r.i + len could if len is a
         * huge value from a corrupt or hostile file (guest_mem.h's rule). */
        if (!snap_gu32(&r, &tag) || !snap_gu64(&r, &len) || len > r.n - r.i) { ok = 0; break; }
        SnapRd body = { r.p + r.i, (size_t)len, 0, 0 };
        switch (tag) {
        case SNAP_T_RAM:
            ok = len == gpa_total();
            if (ok) { gpa_load_all(body.p); seen |= 1u << 0; }
            break;
        case SNAP_T_PIC:  if ((ok = snap_load_pic(&body))) seen |= 1u << 1; break;
        case SNAP_T_PIT:  if ((ok = snap_load_pit(&body, now))) seen |= 1u << 2; break;
        case SNAP_T_P61:  if ((ok = snap_load_port61(&body, now))) seen |= 1u << 3; break;
        case SNAP_T_CMOS: if ((ok = snap_load_cmos(&body, now))) seen |= 1u << 4; break;
        case SNAP_T_KBD:  if ((ok = snap_load_kbd(&body))) seen |= 1u << 5; break;
        case SNAP_T_UART: if ((ok = snap_load_uart(&body))) seen |= 1u << 6; break;
        case SNAP_T_CPU: {
            uint32_t which;
            if ((ok = snap_load_cpu(&body, &which))) cpu_seen |= 1ull << which;
            break; }
        default: break;   /* an unrecognised section from a newer vslop: skip it */
        }
        r.i += len;
    }
    uint64_t cpu_required = g_ncpu >= 64 ? ~0ull : (1ull << g_ncpu) - 1;
    return ok && (seen & SNAP_REQUIRED) == SNAP_REQUIRED && (cpu_seen & cpu_required) == cpu_required;
}
/* File-backed wrapper, for whoever (nothing yet - see above) loads a
 * snapshot file rather than an in-memory buffer. */
MAYBE_UNUSED static int snap_load(const char *path)
{
    HostFile f; int ro;
    if (!host_open(&f, path, 0, &ro)) return 0;
    uint64_t sz = host_size(f);
    /* host_pread()'s length is a single uint32_t: a file at or past 4 GiB
     * would need more than one read to land safely (bench report 18:13 -
     * the previous `(uint32_t)sz` cast silently truncated it instead).
     * Refusing it is the correctness-first behaviour for now; reading (and
     * on the save side, writing) it in chunks is the follow-up once a
     * guest with that much RAM needs snapshotting in practice. */
    if (sz < 8 || sz > 0xFFFFFFFFu) { host_close(f); return 0; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf || !host_pread(f, 0, buf, (uint32_t)sz)) { free(buf); host_close(f); return 0; }
    host_close(f);
    int ok = snap_apply(buf, (size_t)sz);
    free(buf);
    return ok;
}
