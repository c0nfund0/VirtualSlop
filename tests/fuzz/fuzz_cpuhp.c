// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_cpuhp.c - libFuzzer harness for CPU hot-plug (src/dev/dev_cpuhp.c)
 * on the machine model with no hypervisor (tests/control_stub.h), 4 CPUs
 * at most. Two bytes an operation: the guest's port writes and reads, the
 * owner's wishes, CPU 0's poll, resets, a refusing host, the snapshot
 * section saved, damaged and loaded.
 *
 * What it checks beyond the sanitizers: CPU 0 always there, 1 to 4 CPUs,
 * the platform's CPUs are the ones the device says, a CPU is made and
 * taken down once, and taken down only by a guest that was asked for it
 * (or by a load).
 */
#include "../control_stub.h"

static uint64_t made;
static int refuse, asked[4], loading;
static int f_add(int cpu, char *why, size_t n)
{
    if (refuse) return snprintf(why, n, "no"), 0;
    if (cpu < 1 || cpu >= g_ncpu || (made >> cpu & 1)) abort();
    made |= 1ull << cpu;
    return 1;
}
static void f_remove(int cpu)
{
    if (cpu < 1 || cpu >= g_ncpu || !(made >> cpu & 1) || (!loading && !asked[cpu])) abort();
    made &= ~(1ull << cpu);
}
static int f_held(void) { return 0; }
static const CpuhpOps f_ops = { f_add, f_remove, f_held };
static void check(void)
{
    if (!cpu_on(0) || cpu_on_count() < 1 || cpu_on_count() > 4 || cpu_wanted() < 1 || cpu_wanted() > 4) abort();
    for (int i = 0; i < 4; i++) if (!!(made >> i & 1) != cpu_on(i)) abort();
}
static void reset(void)
{
    cpuhp_reset();
    made = 0;
    memset(asked, 0, sizeof asked);
    for (int i = 0; i < g_ncpu; i++) if (cpu_on(i)) made |= 1ull << i;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        g_ahci = 0;
        g_ncpu = 2;
        cpu_max_option("4");
        cpuhp_options_done();
        cpuhp_ops = &f_ops;
        legacy_devices_register();
        pci_reset();
        inited = 1;
    }
    refuse = loading = 0;
    cpuhp_want(2);
    reset();
    for (size_t i = 0; i + 1 < size && i < 4096; i += 2) {
        uint8_t op = data[i], v = data[i + 1];
        uint16_t port = (uint16_t)(CPUHP_IO + (op >> 3 & 7) + (v & 0x80 ? 0x40 : 0));
        switch (op & 7) {
        case 0: case 1: bus_out(port, 1, v & 0x7F); break;
        case 2: bus_out((uint16_t)(CPUHP_IO + v % CPUHP_IO_LEN), 1 << (op >> 3 & 3) % 3, v * 0x01010101u); break;
        case 3: bus_in((uint16_t)(CPUHP_IO + v % CPUHP_IO_LEN), 1 << (op >> 3 & 3) % 3); break;
        case 4:
            cpuhp_want((int8_t)v % 6);
            for (int k = 1; k < 4; k++) if (bus_in((uint16_t)(CPUHP_IO + k), 1) & CPUHP_REMOVE) asked[k] = 1;
            break;
        case 5: cpuhp_poll(); check(); break;
        case 6: if (v & 1) refuse = v >> 1 & 1; else if (v & 2) stub_now += (uint64_t)v * 50000000u; else reset(); break;
        case 7: {
            SnapBuf b = { 0 };
            char why[100];
            snap_save_cpuhp(&b);
            if (b.n > 12) {
                if (v) b.p[12 + v % (b.n - 12)] ^= (uint8_t)(op >> 3 | 1);
                SnapRd r = { b.p + 12, b.n - 12, 0, 0 }, r2 = r;
                cpuhp_load_begin();
                loading = 1;
                if (snap_load_cpuhp(&r, 0) && cpuhp_load_match(why, sizeof why)) {
                    snap_load_cpuhp(&r2, 1);
                    for (int k = 1; k < 4; k++) asked[k] = 1;   /* its requests are the file's */
                    check();
                }
                loading = 0;
            }
            free(b.p);
            break; }
        default: break;
        }
    }
    refuse = 0;
    cpuhp_poll();
    check();
    return 0;
}
