/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_cpuhp.h - guest CPUs added and taken off while the guest runs
 * (-max-cpus N, vm.cfg "max-cpus"; the control port's `cpu count`): which
 * CPUs there are, and the ACPI device the guest learns it from.
 *
 * Without -max-cpus there is none of this: the CPUs are 0 to -smp less 1,
 * and the ACPI tables and CPUID are those of a vslop without it. With it,
 * g_ncpu is N, the most CPUs the machine can have, and -smp is how many it
 * starts with. An absent CPU is one the hypervisor may not even have been
 * told about and that has no thread: nothing the guest does (INIT and
 * startup IPIs to its APIC id included) makes it run. In CPUID every CPU
 * is then a package of its own (cpu_topo_cores()): Linux 6.9 to 6.19
 * ignores a CPU to be added to a package that is there already, unless it
 * knows the hypervisor. Windows 11 uses two packages at most (one in the Home
 * edition), so -max-cpus is for Linux guests.
 *
 * What the guest sees (dev_acpi.c, acpi_cpuhp_aml.h): MADT entries for all N, the
 * absent ones not enabled; processor devices \_SB.C000... with _STA, _MAT,
 * _EJ0 (not CPU 0) and _OST; general-purpose event 2, whose method _E02
 * notifies the devices with news. Their methods use 128 I/O ports at
 * CPUHP_IO, vslop's own layout (not QEMU's, whose ports a firmware looks
 * for elsewhere):
 *   +00h + cpu  read: bit 0 the CPU is there, bit 1 it was added (not yet
 *               acknowledged), bit 2 vslop asks for its removal (ditto).
 *               write: 1 in bit 1 or 2 acknowledges it; bit 3 ejects the CPU
 *   +40h + cpu  write: the low byte of _OST's status code
 *
 * Adding: the CPU and its thread are made, waiting for startup IPIs like
 * any other, then the event. Linux shows it as offline until something in
 * the guest switches it on. Removing is a request: Linux takes its work off
 * the CPU and ejects it, or does not (a guest without the driver, Windows);
 * the CPU then stays and the request stands: the guest may still eject,
 * and the next reset or start has the count that was asked for.
 *
 * The guest is not trusted: a CPU index is the port's low bits, bounded by
 * g_ncpu; CPU 0, an absent CPU and one nobody asked back cannot be
 * ejected; an eject only marks the CPU. All changes are made on CPU 0's
 * thread in cpuhp_poll(), the device lock held: so never by the ejected
 * CPU itself, never during a machine_reset(), and never while the CPUs are
 * parked for a snapshot or a pause (CPU 0 is parked then too) or while a
 * debugger is attached (they wait).
 *
 * Snapshots: section CPH0, only with -max-cpus; it says which CPUs there
 * are, and a load adds and removes CPUs to match (cpuhp_load_match()).
 * tests/test_cpuhp.c, tests/fuzz/fuzz_cpuhp.c, tests/test_cpu_hotplug_linux.sh.
 */
#ifndef VSLOP_DEV_DEV_CPUHP_H
#define VSLOP_DEV_DEV_CPUHP_H
#include "core/base.h"
#include "core/snap_fmt.h"
#include "dev/dev_ioapic.h"

#define CPUHP_IO     0xAD00u
#define CPUHP_IO_LEN 0x80u
#define CPUHP_GPE    2
enum { CPUHP_ON = 1, CPUHP_ADDED = 2, CPUHP_REMOVE = 4, CPUHP_EJECT = 8 };

extern int g_cpu_max;          /* -max-cpus; 0 = the CPU count is fixed */
int cpu_max_option(const char *v);
void cpuhp_options_done(void); /* every option read: -smp against -max-cpus; g_ncpu is the most from here on */
#define cpuhp_on() (g_cpu_max != 0)

/* Any thread. cpu_on(): CPU exists (and runs). The answer may change unless
 * the lock is held or every CPU is parked. */
int cpu_on(int cpu);
int cpu_on_count(void);
int cpu_wanted(void);          /* the count asked for: the next reset's */
int cpu_topo_cores(void);      /* CPUs per package in CPUID */
int cpu_on_gapless(void);      /* the CPUs are 0..count-1 */

/* Ask for n CPUs (1 to g_ncpu); the lock held. CPU 0 does it at its next
 * pass. */
void cpuhp_want(int n);
typedef struct {
    int on, want, max;
    int adding, removing;      /* CPUs still to be made; asked back and still there */
    int refused;               /* of those, how many the guest said no to (_OST) */
    int heard;                 /* 1: the guest took notice of every request so far */
    char fail[200];            /* why the host could not add a CPU, or "" */
} CpuhpInfo;
void cpuhp_info(CpuhpInfo *i); /* the lock held */

void cpuhp_register(void);
void cpuhp_reset(void);
void cpuhp_poll(void);
void snap_save_cpuhp(SnapBuf *out);
int  snap_load_cpuhp(SnapRd *r, int apply);
const char *snap_cpuhp_needed(void);
void cpuhp_load_begin(void);   /* before each pass over a snapshot */
int  cpuhp_load_has(int cpu);  /* the snapshot last looked at has this CPU */
int  cpuhp_load_match(char *why, size_t n);   /* every CPU parked, the lock held: add and remove CPUs to match it */

/* The platform's part, the lock held: CPU cpu (1..g_ncpu-1) made, with its
 * thread, waiting for startup IPIs in the state a new CPU has (0 = the
 * host refused: why); or stopped and gone. */
typedef struct {
    int  (*add)(int cpu, char *why, size_t n);
    void (*remove)(int cpu);
    int  (*held)(void);        /* 1: no changes now (a debugger is attached) */
} CpuhpOps;
extern const CpuhpOps *cpuhp_ops;   /* set before the first machine_reset(); NULL (tests): the count stays */

#endif /* VSLOP_DEV_DEV_CPUHP_H */
