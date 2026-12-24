// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_snapshot.c - libFuzzer harness for the snapshot loader
 * (src/core/vslop_snap.c, src/core/vslop_snap_dev.c: snap_apply()) on the machine
 * model with no hypervisor (tests/control_stub.h): every device the
 * loader knows is in the machine (AHCI, USB, virtio-gpu; two network
 * cards, the first a running virtio-net; two extra drives, one an
 * extra virtio-blk device; -hda on NVMe, 0.6).
 *
 * A snapshot file is untrusted input once it sits on disk. Two shapes of
 * input, by the first byte:
 *   even: the bytes after a valid header and RAM section - raw sections
 *   odd:  edits to a valid snapshot of this machine: repeated
 *         (u32 offset into the part after RAM, u8 xor), and a final u16
 *         that cuts that many bytes off the end when non-zero
 * Checked besides ASan/UBSan: a refused file leaves RAM as it was (the
 * checking pass runs first and changes nothing).
 */
#include "../control_stub.h"

static SnapBuf good;
static size_t ram_end;   /* where the sections after RAM start */

static void setup(void)
{
    ram_size = 1u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    g_ahci = 1;
    g_usb = 1;
    g_vga_virtio = 1;
    legacy_devices_register();
    static Disk xd, yd;   /* -drive extras: an AHCI disk, a virtio-blk disk of its own */
    xd.present = yd.present = 1; xd.nsec = 2048; yd.nsec = 4096; xd.ssz = yd.ssz = 512;
    g_drives[0].file = "x"; g_drives[0].bus = HD_BUS_AHCI; g_drives[0].disk = &xd; g_drives[0].extra = 1; g_drives[0].unit = 3;
    g_drives[1].file = "y"; g_drives[1].bus = HD_BUS_VIRTIO; g_drives[1].disk = &yd; g_drives[1].extra = 1; g_drives[1].unit = 0;
    g_ndrives = 2;
    virtio_blk_register();
    hd.present = 1; hd.nsec = 8192; hd.ssz = 512; g_hd_bus = HD_BUS_NVME;   /* NVM0 */
    nvme_register();
    pci_reset();
    pci_bios_place();
    static PciFn vnet_fn;   /* card 0: a virtio-net card with its driver running; card 1 (-nic) another */
    g_net = 1; g_net_virtio = 1; net_nextra = 1; net_cards[1].virtio = 1;
    vn.v.pci = &vnet_fn; vn.v.nq = 2; vn.v.q[0].max_size = vn.v.q[1].max_size = 256;
    vn.v.status = 0x0F; vn.v.q[0].size = vn.v.q[1].size = 256; vn.v.q[0].enabled = vn.v.q[1].enabled = 1;
    g_ncpu = 2;
    stub_cpu[0].lapic_n = 1024; stub_cpu[0].xsave_n = 4096; stub_cpu[0].nmsr = 3;
    stub_cpu[0].msr_idx[0] = 0x10; stub_cpu[0].msr_idx[1] = 0x1B; stub_cpu[0].msr_idx[2] = 0xC0000080u;
    for (int i = 0; i < 18; i++) snap_ev_put(&stub_cpu[0], (uint64_t)i);
    if (!snap_build(&good)) die("fuzz_snapshot: cannot build the seed snapshot: %s", snap_err);
    ram_end = 4 + 4 + 4 + 8 + 4 + 8 + (size_t)gpa_total();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) { setup(); inited = 1; }
    if (!size) return 0;
    uint8_t *f;
    size_t n;
    if (!(data[0] & 1)) {
        n = ram_end + size - 1;
        f = (uint8_t *)malloc(n);
        memcpy(f, good.p, ram_end);
        memcpy(f + ram_end, data + 1, size - 1);
    } else {
        n = good.n;
        f = (uint8_t *)malloc(n);
        memcpy(f, good.p, n);
        size_t i = 1;
        while (i + 5 <= size) {
            uint32_t off; memcpy(&off, data + i, 4);
            f[ram_end + off % (good.n - ram_end)] ^= data[i + 4];
            i += 5;
        }
        if (i + 2 <= size) {
            uint16_t cut; memcpy(&cut, data + i, 2);
            if (cut && cut < n - ram_end) n -= cut;
        }
    }
    ram[4096] = 0xA5;
    int ok = snap_apply(f, n);
    if (!ok && ram[4096] != 0xA5) die("fuzz_snapshot: a refused snapshot changed RAM");
    free(f);
    stub_now += 1000000;
    return 0;
}
