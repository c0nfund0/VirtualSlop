#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""gpup-wsl-probe.py - read-only probe of a REAL GPU-PV host, run inside WSL2.

WSL2's Linux kernel (dxgkrnl) speaks the same GPU-PV protocol to the
Windows host as vslop's vGPU device (docs/GPUP_PLAN.md). This script dumps
what a WSL2 guest can see of it, to compare with what vslop sends:

  * the VMBus channels (/sys/bus/vmbus/devices): the global DXGK channel,
    the vGPU channel and the vPCI bus, their instance GUIDs;
  * the vPCI render function's configuration space (/sys/bus/pci), the
    DXGK fields at 192..223: vGPU channel instance, interface version,
    vGPU LUID, host capabilities (all 256 bytes need root: run with sudo);
  * /dev/dxg: the adapters (LX_DXENUMADAPTERS2: the host adapter LUID that
    GETINTERNALADAPTERINFO returned) and D3DKMTQueryAdapterInfo answers from
    the host for a range of KMTQAITYPE values (each forwarded to the host
    as a QUERYADAPTERINFO message);
  * the dxg lines of the kernel log; /usr/lib/wsl/drivers and lib.

Read-only: it opens adapters, queries and closes them; it creates no
device and writes nothing but its output. Usage:

    sudo python3 gpup-wsl-probe.py > gpup-wsl-probe.txt
"""
import ctypes
import fcntl
import os
import struct
import subprocess
import sys


def out(*a):
    print(*a)
    sys.stdout.flush()


def hexdump(b, maxlen=512):
    b = bytes(b[:maxlen])
    for i in range(0, len(b), 16):
        row = b[i:i + 16]
        out("      %04x: %s  %s" % (i, " ".join("%02x" % x for x in row),
                                    "".join(chr(x) if 32 <= x < 127 else "." for x in row)))


def read(path, n=None, binary=False):
    try:
        with open(path, "rb") as f:
            d = f.read() if n is None else f.read(n)
        return d if binary else d.decode("ascii", "replace").strip()
    except OSError as e:
        return None if binary else "(%s)" % e.strerror


def guid_str(b):
    a, b1, c = struct.unpack_from("<IHH", b, 0)
    return "%08x-%04x-%04x-%s-%s" % (a, b1, c, b[8:10].hex(), b[10:16].hex())


# ---------------------------------------------------------------- VMBus
DXGK = {"dde9cbc0-5060-4436-9448-ea1254a5d177": "DXGK global channel",
        "6e382d18-3336-4f4b-acc4-2b7703d4df4a": "DXGK vGPU channel",
        "44c4f61d-4444-4400-9d52-802e27ede19f": "vPCI bus"}


def vmbus():
    out("== VMBus channels (/sys/bus/vmbus/devices)")
    base = "/sys/bus/vmbus/devices"
    try:
        devs = sorted(os.listdir(base))
    except OSError as e:
        out("  (%s)" % e.strerror)
        return
    for d in devs:
        cls = read(os.path.join(base, d, "class_id")).strip("{}").lower()
        if cls not in DXGK:
            continue
        out("  %s: %s" % (DXGK[cls], d))
        for f in ("class_id", "device_id", "id", "monitor_id", "channel_vp_mapping", "driver_override", "numa_node"):
            p = os.path.join(base, d, f)
            if os.path.exists(p):
                out("    %s: %s" % (f, read(p).replace("\n", " ")))
        inst = d.strip("{}").replace("-", "")
        if len(inst) == 32:
            raw = bytes.fromhex(inst)
            # the GUID's text form; its first 8 bytes in memory order are what dxgkrnl reads as the host adapter LUID
            le = struct.pack("<IHH", int(inst[0:8], 16), int(inst[8:12], 16), int(inst[12:16], 16)) + raw[8:]
            lo, hi = struct.unpack_from("<II", le, 0)
            out("    instance as a LUID (guid_to_luid): %08X:%08X" % (hi, lo))


# ---------------------------------------------------------------- PCI
def pci():
    out("== vPCI functions of vendor 1414 (/sys/bus/pci/devices)")
    base = "/sys/bus/pci/devices"
    try:
        devs = sorted(os.listdir(base))
    except OSError as e:
        out("  (%s)" % e.strerror)
        return
    for d in devs:
        if read(os.path.join(base, d, "vendor")) != "0x1414":
            continue
        out("  %s: device %s class %s subsystem %s:%s" % (d, read(os.path.join(base, d, "device")),
            read(os.path.join(base, d, "class")), read(os.path.join(base, d, "subsystem_vendor")),
            read(os.path.join(base, d, "subsystem_device"))))
        cfg = read(os.path.join(base, d, "config"), 4096, binary=True)
        if not cfg:
            out("    config: unreadable")
            continue
        out("    config: %d bytes readable%s" % (len(cfg), "" if len(cfg) >= 256 else " (run with sudo for all 256)"))
        hexdump(cfg, 256)
        if len(cfg) >= 224:
            out("    192 vGPU channel instance: {%s}" % guid_str(cfg[192:208]))
            lo, hi = struct.unpack_from("<II", cfg, 192)
            out("        its first 8 bytes as a LUID: %08X:%08X" % (hi, lo))
            out("    208 interface version: %d" % struct.unpack_from("<I", cfg, 208))
            lo, hi = struct.unpack_from("<II", cfg, 212)
            out("    212 vGPU LUID: %08X:%08X" % (hi, lo))
            out("    220 host caps: 0x%X" % struct.unpack_from("<I", cfg, 220))
        drv = os.path.join(base, d, "driver")
        out("    driver: %s" % (os.path.basename(os.readlink(drv)) if os.path.islink(drv) else "none"))


# ---------------------------------------------------------------- /dev/dxg
def iowr(nr, size):
    return (3 << 30) | (size << 16) | (0x47 << 8) | nr


LX_DXENUMADAPTERS2 = iowr(0x14, 16)
LX_DXQUERYADAPTERINFO = iowr(0x09, 24)
LX_DXCLOSEADAPTER = iowr(0x15, 4)

KMTQAI = {0: "UMDRIVERPRIVATE", 1: "UMDRIVERNAME", 2: "UMOPENGLINFO", 3: "GETSEGMENTSIZE", 4: "ADAPTERGUID",
          5: "FLIPQUEUEINFO", 6: "ADAPTERADDRESS", 8: "ADAPTERREGISTRYINFO", 9: "CURRENTDISPLAYMODE",
          12: "VIRTUALADDRESSINFO", 13: "DRIVERVERSION", 15: "ADAPTERTYPE", 16: "OUTPUTDUPLCONTEXTSCOUNT",
          17: "WDDM_1_2_CAPS", 18: "UMD_DRIVER_VERSION", 19: "DIRECTFLIP_SUPPORT", 20: "MULTIPLANEOVERLAY_SUPPORT",
          21: "DLIST_DRIVER_NAME", 22: "WDDM_1_3_CAPS", 23: "MULTIPLANEOVERLAY_HUD_SUPPORT", 24: "WDDM_2_0_CAPS",
          25: "NODEMETADATA", 26: "CPDRIVERNAME", 27: "XBOX", 28: "INDEPENDENTFLIP_SUPPORT",
          29: "MIRACASTCOMPANIONDRIVERNAME", 30: "PHYSICALADAPTERCOUNT", 31: "PHYSICALADAPTERDEVICEIDS",
          32: "DRIVERCAPS_EXT", 33: "QUERY_MIRACAST_DRIVER_TYPE", 34: "QUERY_GPUMMU_CAPS",
          35: "QUERY_MULTIPLANEOVERLAY_DECODE_SUPPORT", 36: "QUERY_HW_PROTECTION_TEARDOWN_COUNT",
          37: "QUERY_ISBADDRIVERFORHWPROTECTIONDISABLED", 38: "MULTIPLANEOVERLAY_SECONDARY_SUPPORT",
          39: "INDEPENDENTFLIP_SECONDARY_SUPPORT", 40: "PANELFITTER_SUPPORT", 41: "PHYSICALADAPTERPNPKEY",
          42: "GETSEGMENTGROUPSIZE", 43: "MPO3DDI_SUPPORT", 44: "HWDRM_SUPPORT", 45: "MPOKERNELCAPS_SUPPORT",
          46: "MULTIPLANEOVERLAY_STRETCH_SUPPORT", 47: "GET_DEVICE_VIDPN_OWNERSHIP_INFO", 48: "QUERYREGISTRY",
          49: "KMD_DRIVER_VERSION", 50: "BLOCKLIST_KERNEL", 51: "BLOCKLIST_RUNTIME", 52: "ADAPTERGUID_RENDER",
          53: "ADAPTERADDRESS_RENDER", 54: "ADAPTERREGISTRYINFO_RENDER", 55: "CHECKDRIVERUPDATESTATUS_RENDER",
          56: "DRIVERVERSION_RENDER", 57: "ADAPTERTYPE_RENDER", 58: "WDDM_2_7_CAPS?", 59: "WDDM_2_9_CAPS?",
          60: "CROSSADAPTERRESOURCE_SUPPORT?", 61: "WDDM_3_0_CAPS?", 62: "WSAUMDIMAGENAME?", 63: "VGPUINTERFACEID?",
          64: "WDDM_3_1_CAPS?"}
# 15 and 57 as Linux's d3dkmthk.h; the rest as the Windows SDK's KMTQUERYADAPTERINFOTYPE
# (names with "?" not checked against a header: the number is queried either way)
# not queried: 7 SETWORKINGSETINFO and 11 CHECKDRIVERUPDATESTATUS (not plain queries), 10 MODELIST (a list),
# 0 UMDRIVERPRIVATE is the driver's own blob (queried: it is what a guest UMD would read)
SKIP = {7, 10, 11}
SIZES = (4, 8, 12, 16, 20, 24, 32, 40, 48, 64, 96, 128, 256, 520, 1024, 2080, 4096)


def dxg():
    out("== /dev/dxg")
    try:
        fd = os.open("/dev/dxg", os.O_RDWR)
    except OSError as e:
        out("  open: %s" % e.strerror)
        return
    try:
        info = ctypes.create_string_buffer(20 * 16)
        arg = bytearray(struct.pack("<IIQ", 16, 0, ctypes.addressof(info)))
        try:
            fcntl.ioctl(fd, LX_DXENUMADAPTERS2, arg)
        except OSError as e:
            out("  LX_DXENUMADAPTERS2: %s" % e.strerror)
            return
        n = struct.unpack_from("<I", arg, 0)[0]
        out("  %d adapter(s)" % n)
        for i in range(min(n, 16)):
            h, lo, hi, src, pm = struct.unpack_from("<IIiII", info.raw, 20 * i)
            out("  adapter %d: handle 0x%X, LUID %08X:%08X (the host adapter LUID from GETINTERNALADAPTERINFO), "
                "sources %d, present move regions %d" % (i, h, hi & 0xFFFFFFFF, lo, src, pm))
            for t in sorted(KMTQAI):
                if t in SKIP:
                    continue
                got, last = None, ""
                for sz in SIZES:
                    buf = ctypes.create_string_buffer(sz)
                    if t == 1:   # UMDRIVERNAME: KMTUMDVERSION in, D3D12 = 3
                        struct.pack_into("<I", buf, 0, 3)
                    q = bytearray(struct.pack("<IIQI4x", h, t, ctypes.addressof(buf), sz))
                    try:
                        fcntl.ioctl(fd, LX_DXQUERYADAPTERINFO, q)
                    except OSError as e:
                        last = e.strerror
                        continue
                    got = (sz, buf.raw)
                    break
                if got:
                    out("    QAI %2d %s: %d bytes" % (t, KMTQAI[t], got[0]))
                    hexdump(got[1], 2080)
                else:
                    out("    QAI %2d %s: refused at every size (%s)" % (t, KMTQAI[t], last))
            try:
                fcntl.ioctl(fd, LX_DXCLOSEADAPTER, bytearray(struct.pack("<I", h)))
            except OSError:
                pass
    finally:
        os.close(fd)


def kernel_log():
    out("== kernel log, dxg / hv_pci / vmbus lines")
    try:
        r = subprocess.run(["dmesg"], capture_output=True, text=True, timeout=20)
        lines = [l for l in r.stdout.splitlines() if any(k in l.lower() for k in ("dxg", "hv_pci", "vmbus", "pci 1414", "gpu"))]
        for l in lines[-200:]:
            out("  " + l)
        if r.returncode:
            out("  (dmesg: %s)" % r.stderr.strip())
    except (OSError, subprocess.TimeoutExpired) as e:
        out("  (%s)" % e)


def listing():
    for top in ("/usr/lib/wsl/drivers", "/usr/lib/wsl/lib"):
        out("== %s" % top)
        if not os.path.isdir(top):
            out("  (missing)")
            continue
        r = subprocess.run(["mount"], capture_output=True, text=True)
        for l in r.stdout.splitlines():
            if "/usr/lib/wsl" in l:
                out("  mount: " + l)
        for root, dirs, files in os.walk(top):
            depth = root[len(top):].count(os.sep)
            if depth > 1:
                dirs[:] = []
            out("  %s/" % root)
            for f in sorted(files)[:200]:
                try:
                    out("    %10d %s" % (os.path.getsize(os.path.join(root, f)), f))
                except OSError:
                    out("    %10s %s" % ("?", f))


def main():
    out("gpup-wsl-probe: kernel %s, uid %d" % (os.uname().release, os.getuid()))
    vmbus()
    pci()
    dxg()
    kernel_log()
    listing()


if __name__ == "__main__":
    main()
