#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A USB/IP server with made-up devices, for testing vslop's client
(src/net/usbip.c, src/dev/usb_pass.c; docs/USB_PASSTHROUGH.md) without
USB hardware. Standard library only.

    python3 tests/usbip_fake.py PORT [--disk FILE] [--log FILE] [--fault MODE]
                                     [--close-after N] [--ready FILE]

Devices (bus IDs):
  1-1  mass storage, high speed: bulk-only transport, SCSI over --disk
       (default: 1 MB in memory, "VSLOP-USB-DISK-OK" at byte 0 of
       sector 0 and "VSLOP-USB-SECTOR-100" in sector 100)
  2-1  the same disk at SuperSpeed (BOS and endpoint companion descriptors)
  1-2  loopback, high speed, vendor class: bulk OUT 01h -> bulk IN 82h echo,
       interrupt IN 83h that never completes (for unlinks), vendor request
       01h IN answers "vslop", vendor request 02h stalls, vendor request
       04h makes the next bulk IN that has data stall, class SET_CUR
       (21h 01h, as UVC's VS_COMMIT_CONTROL) accepted
  3-1, 3-2  UVC cameras, high speed, shaped like a two-camera UVC scanner:
       MJPEG only, 640x480 / 1280x720 / 1280x1024 at 10 fps, a camera
       terminal (auto exposure mode, exposure time absolute 1..60), a
       processing unit (brightness, gain 16..255), a vendor extension unit
       (two 4-byte controls, passed through), streaming interface alt
       settings 1-3 with an isochronous IN endpoint 81h of 512, 1024 and
       3 x 1024 bytes per microframe. Streaming runs on the camera's own
       clock from SET_INTERFACE: a microframe with no URB queued is lost at
       the camera, as on real hardware. Each frame is JPEG-shaped: a COM
       segment "VSLOPCAM", then camera number, frame number, exposure,
       gain and AE mode (little-endian u32 each) at bytes 14..33; the rest
       is one byte, 0 ("black") unless the AE mode is manual (1), else
       min(255, exposure * gain / 60).

Faults (--fault), each once, on the first bulk IN transfer:
  bigreply   actual_length 100 bytes more than asked for (and the data)
  badseq     the reply names a seqnum that was never sent
  dropmid    half of the data, then the connection closes
  garbage    48 bytes of 0xEE instead of a reply header
  badversion the import reply has version 0x0106
  dribble    the IN data in 16-byte pieces, 4 ms apart (the client cancels
             meanwhile), then the same RET_SUBMIT again (AUD-01: a reply
             for a transfer that completed while its data came)
  slowimport the import reply comes after 0.5 s (attach in progress)
--close-after N: close the connection after N URBs (an unplug).
--log FILE: one line per event (import, submit, unlink, reset, close).
--ready FILE: written once the server listens.

Written from the protocol description (Linux usbip_protocol.rst), not from
any implementation.
"""
import socket, struct, sys, threading, time

SECTOR = 512
args = sys.argv[1:]
if not args:
    sys.exit(__doc__)
PORT = int(args[0])
opt = {}
i = 1
while i < len(args):
    opt[args[i]] = args[i + 1]
    i += 2
LOG = open(opt["--log"], "a", buffering=1) if "--log" in opt else None
FAULT = opt.get("--fault", "")
CLOSE_AFTER = int(opt.get("--close-after", "0"))
fault_used = [False]
glock = threading.Lock()


def log(*a):
    line = " ".join(str(x) for x in a)
    if LOG:
        LOG.write(line + "\n")


# ------------------------------------------------------------------ disk
if "--disk" in opt:
    with open(opt["--disk"], "rb") as f:
        DISK = bytearray(f.read())
else:
    DISK = bytearray(1 << 20)
    DISK[0:17] = b"VSLOP-USB-DISK-OK"
    DISK[100 * SECTOR:100 * SECTOR + 20] = b"VSLOP-USB-SECTOR-100"
DISK2 = bytearray(DISK)


def strdesc(s):
    b = s.encode("utf-16-le")
    return bytes([2 + len(b), 3]) + b


class Dev:
    """One device: descriptors, endpoint-0 requests, bulk/interrupt URBs."""
    def __init__(self, busid, speed, vid, pid, cls_if):
        self.busid, self.speed, self.vid, self.pid = busid, speed, vid, pid
        self.busnum, self.devnum = int(busid.split("-")[0]), int(busid.split("-")[1]) + 1
        self.cls_if = cls_if
        self.config = 0
        self.in_use = False
        self.strings = ["vslop test", "fake", "0123456789AB"]

    def record(self):
        path = ("/sys/devices/fake/usb%d/%s" % (self.busnum, self.busid)).encode()
        return (path.ljust(256, b"\0") + self.busid.encode().ljust(32, b"\0") +
                struct.pack(">III", self.busnum, self.devnum, self.speed) +
                struct.pack(">HHH", self.vid, self.pid, 0x0100) +
                bytes([0, 0, 0, 1, 1, len(self.cls_if)]))

    def device_desc(self):
        ss = self.speed >= 5
        return struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x0320 if ss else 0x0200, 0, 0, 0, 9 if ss else 64,
                           self.vid, self.pid, 0x0100, 1, 2, 3, 1)

    def control(self, setup, data):
        """(status, bytes): status 0 or -32 (stall)."""
        rt, req, val, idx, ln = struct.unpack("<BBHHH", setup)
        if rt == 0x80 and req == 6:                       # GET_DESCRIPTOR
            t, k = val >> 8, val & 255
            if t == 1:
                return 0, self.device_desc()[:ln]
            if t == 2:
                return 0, self.config_desc()[:ln]
            if t == 3:
                if k == 0:
                    return 0, bytes([4, 3, 9, 4])[:ln]
                if k <= len(self.strings):
                    return 0, strdesc(self.strings[k - 1])[:ln]
                return -32, b""
            if t == 15 and self.speed >= 5:               # BOS
                bos = (bytes([7, 0x10, 2, 2, 0, 0, 0]) +
                       bytes([10, 0x10, 3, 0, 0x0E, 0, 1, 10, 0, 1]))
                return 0, (struct.pack("<BBHB", 5, 15, 5 + len(bos), 2) + bos)[:ln]
            return -32, b""
        if rt == 0x80 and req == 0:                       # GET_STATUS
            return 0, b"\0\0"[:ln]
        if rt == 0x80 and req == 8:
            return 0, bytes([self.config])[:ln]
        if rt == 0 and req == 9:                          # SET_CONFIGURATION
            self.config = val & 255
            return 0, b""
        if rt == 1 and req == 11:                         # SET_INTERFACE
            return 0, b""
        if rt == 2 and req == 1:                          # CLEAR_FEATURE(ENDPOINT_HALT)
            return 0, b""
        if rt == 0x23 and req == 3 and val == 4:          # hub-class SET_FEATURE(PORT_RESET)
            log("reset", self.busid)
            self.reset()
            return 0, b""
        return self.klass(rt, req, val, idx, ln, data)

    def reset(self):
        self.config = 0

    def klass(self, rt, req, val, idx, ln, data):
        return -32, b""


class Storage(Dev):
    def __init__(self, busid, speed, disk):
        super().__init__(busid, speed, 0x1209, 0x0001 if speed < 5 else 0x0003, [(8, 6, 0x50)])
        self.disk = disk
        self.strings[1] = "USB/IP fake disk"
        self.reset()

    def reset(self):
        super().reset()
        self.state, self.tag, self.data, self.want, self.residue, self.status = "cbw", 0, b"", 0, 0, 0
        self.out = bytearray()
        self.sense = (0, 0, 0)
        self.write_at = 0

    def config_desc(self):
        ss = self.speed >= 5
        mps = 1024 if ss else 512
        comp = bytes([6, 0x30, 0, 0, 0, 0]) if ss else b""
        body = (bytes([9, 4, 0, 0, 2, 8, 6, 0x50, 0]) +
                struct.pack("<BBBBHB", 7, 5, 0x81, 2, mps, 0) + comp +
                struct.pack("<BBBBHB", 7, 5, 0x02, 2, mps, 0) + comp)
        return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body), 1, 1, 0, 0x80, 50) + body

    def klass(self, rt, req, val, idx, ln, data):
        if rt == 0xA1 and req == 0xFE:                    # GET MAX LUN
            return 0, b"\0"[:ln]
        if rt == 0x21 and req == 0xFF:                    # bulk-only mass storage reset
            self.reset()
            return 0, b""
        return -32, b""

    def scsi(self, cb, n):
        """data for a data-in command (bytes), or the length a data-out
        command takes (int); sets self.status / self.sense."""
        op = cb[0]
        self.status = 0
        blocks = len(self.disk) // SECTOR
        if op == 0x00 or op == 0x1E or op == 0x1B or op == 0x35:   # TUR, PREVENT, START STOP, SYNC
            return b""
        if op == 0x03:
            s = bytes([0x70, 0, self.sense[0], 0, 0, 0, 0, 10, 0, 0, 0, 0, self.sense[1], self.sense[2], 0, 0, 0, 0])
            self.sense = (0, 0, 0)
            return s
        if op == 0x12:
            return (bytes([0, 0x80, 4, 2, 31, 0, 0, 0]) + b"vslop   " + b"USB/IP fake disk" + b"1.00")
        if op == 0x1A:
            return bytes([3, 0, 0, 0])
        if op == 0x5A:
            return bytes([0, 6, 0, 0, 0, 0, 0, 0])
        if op == 0x25:
            return struct.pack(">II", blocks - 1, SECTOR)
        if op == 0x28 or op == 0x2A:
            lba, cnt = struct.unpack(">I", cb[2:6])[0], struct.unpack(">H", cb[7:9])[0]
            if lba + cnt > blocks:
                self.status, self.sense = 1, (5, 0x21, 0)
                return b"" if op == 0x28 else 0
            if op == 0x28:
                return bytes(self.disk[lba * SECTOR:(lba + cnt) * SECTOR])
            self.write_at = lba * SECTOR
            return cnt * SECTOR
        self.status, self.sense = 1, (5, 0x20, 0)              # ILLEGAL REQUEST, invalid opcode
        return b""

    def bulk_out(self, ep, data):
        if self.state == "dout":
            self.out += data
            if len(self.out) >= self.want:
                self.disk[self.write_at:self.write_at + self.want] = self.out[:self.want]
                log("write", self.busid, self.write_at // SECTOR, self.want)
                self.residue = max(0, self.xfer - self.want)
                self.state = "csw"
            return 0, len(data)
        if len(data) != 31 or data[:4] != b"USBC":
            return -32, 0
        self.tag = data[4:8]
        self.xfer = struct.unpack("<I", data[8:12])[0]
        din = data[12] & 0x80
        cb = data[15:15 + (data[14] & 31)]
        r = self.scsi(cb, self.xfer)
        if isinstance(r, int):
            self.want, self.out = min(r, self.xfer), bytearray()
            self.state = "dout" if self.want else "csw"
            self.residue = self.xfer - self.want
        elif din and self.xfer:
            self.data = r[:self.xfer]
            self.residue = self.xfer - len(self.data)
            self.state = "din"
        else:
            self.residue = self.xfer
            self.state = "csw"
        return 0, len(data)

    def bulk_in(self, ep, n):
        """(status, bytes) or None: nothing to send yet (pending)."""
        if self.state == "din":
            d, self.data = self.data[:n], self.data[n:]
            if not self.data or len(d) < n:
                self.state = "csw"
            return 0, d
        if self.state == "csw":
            self.state = "cbw"
            return 0, b"USBS" + self.tag + struct.pack("<IB", self.residue, self.status)
        return None


class Loopback(Dev):
    def __init__(self):
        super().__init__("1-2", 3, 0x1209, 0x0002, [(0xFF, 0, 0)])
        self.fifo = bytearray()
        self.stall_in = False
        self.strings[1] = "USB/IP fake loopback"

    def config_desc(self):
        body = (bytes([9, 4, 0, 0, 3, 0xFF, 0, 0, 0]) +
                struct.pack("<BBBBHB", 7, 5, 0x01, 2, 512, 0) +
                struct.pack("<BBBBHB", 7, 5, 0x82, 2, 512, 0) +
                struct.pack("<BBBBHB", 7, 5, 0x83, 3, 8, 4))
        return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body), 1, 1, 0, 0x80, 50) + body

    def klass(self, rt, req, val, idx, ln, data):
        if rt == 0xC0 and req == 1:
            return 0, b"vslop"[:ln]
        if rt == 0x40 and req == 3:                     # vendor OUT: store the data stage
            self.fifo += data
            return 0, b""
        if rt == 0x40 and req == 4:                     # vendor: the next bulk IN that has data stalls
            self.stall_in = True
            return 0, b""
        if rt == 0x21 and req == 1:                     # class SET_CUR (UVC VS_COMMIT_CONTROL: read-ahead tests)
            return 0, b""
        return -32, b""

    def bulk_out(self, ep, data):
        self.fifo += data
        return 0, len(data)

    def bulk_in(self, ep, n):
        if ep == 3 or not self.fifo:
            return None                                 # interrupt IN never answers; bulk IN waits for data
        if self.stall_in:
            self.stall_in = False
            return -32, b""
        d, self.fifo = bytes(self.fifo[:n]), self.fifo[n:]
        return 0, d


XU_GUID = bytes(range(0x10, 0x20))               # a made-up vendor extension unit
UVC_FRAMES = [(640, 480), (1280, 720), (1280, 1024)]
UVC_PSIZE = [0, 512, 1024, 3 * 1024]              # bytes per microframe of alt settings 0-3
UVC_FPS = 10
UVC_FRAME_BYTES = 60000                           # each frame's (made-up) JPEG size


class Camera(Dev):
    """A UVC 1.0 camera, MJPEG only (see the module comment)."""
    def __init__(self, busid, pid, no):
        super().__init__(busid, 3, 0x1209, pid, [(0x0E, 1, 0), (0x0E, 2, 0)])
        self.no = no
        self.strings[1] = "vslop fake camera %d" % no
        # (entity, selector): [size, min, max, res, def, info, cur]
        self.ctrls = {
            (1, 2): [1, 0, 0, 0x09, 8, 3, 8],              # AE mode: manual (1) or aperture priority (8)
            (1, 4): [4, 1, 60, 1, 10, 3, 10],              # exposure time, absolute
            (4, 2): [2, 0, 255, 1, 128, 3, 128],           # brightness
            (4, 4): [2, 16, 255, 1, 16, 3, 16],            # gain
            (3, 1): [4, 0, 0xFFFFFFFF, 1, 0, 3, 0],        # extension unit controls
            (3, 2): [4, 0, 0xFFFFFFFF, 1, 0, 3, 0],
        }
        self.reset()

    def reset(self):
        super().reset()
        self.alt = 0
        self.probe = self.probe_default(1)
        self.t0 = None
        self.stats = dict(urbs=0, packets=0, missed=0, frames=0)

    def device_desc(self):
        return struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x0200, 0xEF, 2, 1, 64, self.vid, self.pid, 0x0100, 1, 2, 3, 1)

    def probe_default(self, frame):
        w, h = UVC_FRAMES[frame - 1]
        psize = 3 * 1024 if frame == 3 else 1024
        return struct.pack("<HBBIHHHHHII", 0, 1, frame, 10000000 // UVC_FPS, 0, 0, 0, 0, 0, w * h, psize)

    def config_desc(self):
        it = struct.pack("<BBBBHBBHHHB", 17, 0x24, 2, 1, 0x0201, 0, 0, 0, 0, 0, 2) + bytes([0x0A, 0])
        pu = struct.pack("<BBBBBHB", 11, 0x24, 5, 4, 1, 0, 2) + bytes([0x01, 0x02, 0])
        xu = bytes([26, 0x24, 6, 3]) + XU_GUID + bytes([2, 1, 4, 1, 0x03, 0])
        ot = struct.pack("<BBBBHBBB", 9, 0x24, 3, 2, 0x0101, 0, 3, 0)
        vc_len = 13 + len(it) + len(pu) + len(xu) + len(ot)
        vch = struct.pack("<BBBHHIBB", 13, 0x24, 1, 0x0100, vc_len, 48000000, 1, 1)
        fmt = bytes([11, 0x24, 6, 1, len(UVC_FRAMES), 0, 1, 0, 0, 0, 0])
        frames = b""
        for k, (w, h) in enumerate(UVC_FRAMES):
            iv = 10000000 // UVC_FPS
            frames += struct.pack("<BBBBBHHIIIIBI", 30, 0x24, 7, k + 1, 0, w, h, w * h * 8, w * h * 8 * UVC_FPS,
                                  w * h, iv, 1, iv)
        color = bytes([6, 0x24, 0x0D, 1, 1, 4])
        vs_len = 14 + len(fmt) + len(frames) + len(color)
        vsh = struct.pack("<BBBBHBBBBBBBB", 14, 0x24, 1, 1, vs_len, 0x81, 0, 2, 0, 0, 0, 1, 0)
        body = (bytes([8, 0x0B, 0, 2, 0x0E, 3, 0, 0]) +                  # interface association
                bytes([9, 4, 0, 0, 0, 0x0E, 1, 0, 0]) + vch + it + pu + xu + ot +
                bytes([9, 4, 1, 0, 0, 0x0E, 2, 0, 0]) + vsh + fmt + frames + color)
        for alt in (1, 2, 3):
            ps = UVC_PSIZE[alt]
            wmax = ps if ps <= 1024 else (1024 | ((ps // 1024 - 1) << 11))
            body += bytes([9, 4, 1, alt, 1, 0x0E, 2, 0, 0]) + struct.pack("<BBBBHB", 7, 5, 0x81, 5, wmax, 1)
        return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body), 2, 1, 0, 0x80, 250) + body

    def control(self, setup, data):
        rt, req, val, idx, ln = struct.unpack("<BBHHH", setup)
        if rt == 1 and req == 11:                         # SET_INTERFACE
            if idx == 1:
                self.alt = val if val < len(UVC_PSIZE) else 0
                self.t0 = time.monotonic() if self.alt else None
                self.next_mf = 0
                log("alt", self.busid, self.alt)
            return 0, b""
        return super().control(setup, data)

    def klass(self, rt, req, val, idx, ln, data):
        if rt not in (0x21, 0xA1):
            return -32, b""
        iface, ent, sel = idx & 255, idx >> 8, val >> 8
        if iface == 1 and ent == 0 and sel in (1, 2):      # VS probe / commit
            if req == 0x01:
                fr = data[3] if len(data) > 3 and 1 <= data[3] <= len(UVC_FRAMES) else 1
                self.probe = self.probe_default(fr)
                if sel == 2:
                    log("commit", self.busid, "frame", fr)
                return 0, b""
            if req in (0x81, 0x82, 0x83, 0x87):
                return 0, (self.probe if req != 0x87 else self.probe_default(1))[:ln]
            if req == 0x86:
                return 0, b"\x03"[:ln]
            return -32, b""
        if iface == 0 and ent == 0 and sel == 2 and req == 0x81:   # request error code
            return 0, b"\x00"[:ln]
        c = self.ctrls.get((ent, sel)) if iface == 0 else None
        if not c:
            return -32, b""
        size = c[0]
        if req == 0x01:
            if len(data) < size:
                return -32, b""
            v = int.from_bytes(data[:size], "little")
            c[6] = v
            log("set", self.busid, "unit", ent, "control", sel, v)
            return 0, b""
        vals = {0x81: c[6], 0x82: c[1], 0x83: c[2], 0x84: c[3], 0x87: c[4]}
        if req in vals:
            return 0, vals[req].to_bytes(size, "little")[:ln]
        if req == 0x85:
            return 0, struct.pack("<H", size)[:ln]
        if req == 0x86:
            return 0, bytes([c[5]])[:ln]
        return -32, b""

    def frame(self, f):
        ae, ex, gain = self.ctrls[(1, 2)][6], self.ctrls[(1, 4)][6], self.ctrls[(4, 4)][6]
        lum = min(255, ex * gain // 60) if ae == 1 else 0
        head = b"\xFF\xD8\xFF\xFE" + struct.pack(">H", 2 + 8 + 20) + b"VSLOPCAM" + struct.pack("<IIIII", self.no, f, ex, gain, ae)
        return head + bytes([lum]) * (UVC_FRAME_BYTES - len(head) - 2) + b"\xFF\xD9"

    def iso_packets(self, mf0, npk, interval, size):
        """The packets of microframes mf0, mf0 + interval, ... (UVC payloads)."""
        per = 8000 // UVC_FPS
        out = []
        cache = {}
        for k in range(npk):
            m = mf0 + k * interval
            f, j = m // per, (m % per) // interval
            room = size - 2
            if f not in cache:
                cache[f] = self.frame(f)
            fr = cache[f]
            chunk = fr[j * room:(j + 1) * room] if room > 0 else b""
            hdr = 0x80 | (f & 1)
            if chunk and (j + 1) * room >= len(fr):
                hdr |= 2                                   # end of frame
                self.stats["frames"] += 1
            out.append(bytes([2, hdr]) + chunk)
        return out


DEVS = {d.busid: d for d in (Storage("1-1", 3, DISK), Storage("2-1", 5, DISK2), Loopback(),
                             Camera("3-1", 0x0010, 0), Camera("3-2", 0x0011, 1))}


# ------------------------------------------------------------------ protocol
def recvn(s, n):
    b = b""
    while len(b) < n:
        k = s.recv(n - len(b))
        if not k:
            raise EOFError
        b += k
    return b


def ret_submit(seq, status, data, actual=None, npk=0):
    actual = len(data) if actual is None else actual
    return struct.pack(">IIIIIiIIII8x", 3, seq, 0, 0, 0, status, actual, 0, npk, 0) + data


class LockedSock:
    """sendall() from the request loop and the isochronous thread."""
    def __init__(self, s):
        self.s, self.lock = s, threading.Lock()

    def sendall(self, b):
        with self.lock:
            self.s.sendall(b)


class IsoSched:
    """Isochronous IN URBs of one connection, answered on the camera's
    clock: a URB covers the microframes from where the last one ended (or
    from now, if none was queued meanwhile: those microframes are lost at
    the camera) and is answered when its last microframe has passed."""
    def __init__(self, s, dev):
        self.s, self.dev = s, dev
        self.q = []                  # [due, seq, mf0, npk, interval, size]
        self.cv = threading.Condition()
        self.dead = False
        threading.Thread(target=self.run, daemon=True).start()

    def submit(self, seq, npk, interval, size):
        d = self.dev
        with self.cv:
            if d.t0 is None:         # not streaming: every packet comes back empty at once
                self.q.append([time.monotonic(), seq, 0, npk, interval, 0])
            else:
                now_mf = int((time.monotonic() - d.t0) * 8000)
                mf0 = max(now_mf, d.next_mf)
                d.stats["missed"] += mf0 - d.next_mf
                d.next_mf = mf0 + npk * interval
                self.q.append([d.t0 + d.next_mf / 8000.0, seq, mf0, npk, interval, size])
            d.stats["urbs"] += 1
            d.stats["packets"] += npk
            self.cv.notify()

    def unlink(self, seq):
        with self.cv:
            hit = [u for u in self.q if u[1] == seq]
            for u in hit:
                self.q.remove(u)
            return bool(hit)

    def stop(self):
        with self.cv:
            self.dead = True
            self.cv.notify()

    def run(self):
        while True:
            with self.cv:
                while not self.dead and not self.q:
                    self.cv.wait()
                if self.dead:
                    return
                u = min(self.q, key=lambda v: v[0])
                wait = u[0] - time.monotonic()
                if wait > 0:
                    self.cv.wait(wait)
                    continue
                self.q.remove(u)
            _, seq, mf0, npk, interval, size = u
            pk = self.dev.iso_packets(mf0, npk, interval, size) if size else [b""] * npk
            desc = b"".join(struct.pack(">IIIi", k * size, size, len(p), 0) for k, p in enumerate(pk))
            data = b"".join(pk)
            try:
                self.s.sendall(struct.pack(">IIIIIiIIII8x", 3, seq, 0, 0, 0, 0, len(data), mf0, npk, 0) + data + desc)
            except OSError:
                return


def serve_urbs(raw, dev):
    pending = []                     # (seq, ep, n): IN URBs waiting for data
    count = 0
    s = LockedSock(raw)
    iso = IsoSched(s, dev) if isinstance(dev, Camera) else None
    try:
        serve_loop(raw, s, dev, pending, iso)
    finally:
        if iso:
            iso.stop()
            log("iso", dev.busid, " ".join("%s %d" % kv for kv in sorted(dev.stats.items())))


def serve_loop(raw, s, dev, pending, iso):
    count = 0

    def take_fault():
        with glock:
            if FAULT and not fault_used[0]:
                fault_used[0] = True
                return FAULT
        return ""

    def answer_in(seq, ep, n):
        r = dev.bulk_in(ep, n)
        if r is None:
            return False
        st, d = r
        f = take_fault() if ep else ""
        if f == "bigreply":
            s.sendall(ret_submit(seq, 0, d + b"\0" * (n + 100 - len(d))))
        elif f == "badseq":
            s.sendall(ret_submit(seq + 1000, st, d))
        elif f == "dropmid":
            s.sendall(ret_submit(seq, st, b"", n)[:48] + b"\x55" * (n // 2))
            raise EOFError
        elif f == "dribble":
            r = ret_submit(seq, st, d)
            s.sendall(r[:48])
            for k in range(48, len(r), 16):
                s.sendall(r[k:k + 16])
                time.sleep(0.004)
            log("dribbled", seq)
            s.sendall(r)                                 # once more: answers a transfer no longer there
        elif f == "garbage":
            s.sendall(b"\xEE" * 48)
        else:
            s.sendall(ret_submit(seq, st, d, npk=0xFFFFFFFF if seq % 2 else 0))
        return True

    while True:
        h = recvn(raw, 48)
        cmd, seq, devid, direction, ep = struct.unpack(">IIIII", h[:20])
        if cmd == 2:                                    # CMD_UNLINK
            target = struct.unpack(">I", h[20:24])[0]
            hit = [p for p in pending if p[0] == target]
            for p in hit:
                pending.remove(p)
            if iso and iso.unlink(target):
                hit = [target]
            log("unlink", target, "pending" if hit else "done")
            s.sendall(struct.pack(">IIIIIi24x", 4, seq, 0, 0, 0, -104 if hit else 0))
            continue
        if cmd != 1:
            log("bad command", cmd)
            return
        flags, n, sf, npk, interval = struct.unpack(">IIIII", h[20:40])
        setup = h[40:48]
        if devid != (dev.busnum << 16 | dev.devnum):
            log("bad devid", devid)
            return
        data = recvn(raw, n) if direction == 0 and n else b""
        if npk and iso and direction and ep == 1:       # isochronous IN: the descriptors follow
            if npk > 1024 or n > (1 << 20):
                log("bad iso", npk, n)
                return
            d = recvn(raw, 16 * npk)
            size = struct.unpack(">I", d[4:8])[0]
            if any(struct.unpack(">I", d[16 * k + 4:16 * k + 8])[0] != size for k in range(npk)) or size * npk != n:
                log("bad iso descriptors")
                return
            alt_size = UVC_PSIZE[dev.alt] if dev.alt else 0
            iso.submit(seq, npk, max(1, interval), min(size, alt_size))
            continue
        count += 1
        log("submit", dev.busid, "ep", ep, "in" if direction else "out", n)
        if CLOSE_AFTER and count > CLOSE_AFTER:
            log("close-after")
            return
        if ep == 0:
            st, d = dev.control(setup, data)
            if direction:
                s.sendall(ret_submit(seq, st, d))
            else:
                s.sendall(ret_submit(seq, st, b"", len(data) if st == 0 else 0))
        elif direction:
            if not answer_in(seq, ep, n):
                pending.append((seq, ep, n))
        else:
            st, k = dev.bulk_out(ep, data)
            s.sendall(ret_submit(seq, st, b"", k))
        for p in list(pending):                         # data an OUT made available
            if p[1] != 3 and answer_in(*p):
                pending.remove(p)


def client(s):
    dev = None
    try:
        h = recvn(s, 8)
        ver, code, st = struct.unpack(">HHI", h)
        if code == 0x8005:
            body = b""
            for d in DEVS.values():
                body += d.record() + b"".join(bytes([c, sc, p, 0]) for c, sc, p in d.cls_if)
            s.sendall(struct.pack(">HHII", 0x0111, 5, 0, len(DEVS)) + body)
            return
        if code != 0x8003:
            return
        busid = recvn(s, 32).split(b"\0")[0].decode()
        with glock:
            dev = DEVS.get(busid)
            ok = dev is not None and not dev.in_use
            if ok:
                dev.in_use = True
        log("import", busid, "ok" if ok else "refused")
        if not ok:
            dev = None
            s.sendall(struct.pack(">HHI", 0x0111, 3, 1))
            return
        if FAULT == "slowimport":
            time.sleep(0.5)
        if FAULT == "badversion":
            s.sendall(struct.pack(">HHI", 0x0106, 3, 0) + dev.record())
            return
        s.sendall(struct.pack(">HHI", 0x0111, 3, 0) + dev.record())
        dev.reset()
        serve_urbs(s, dev)
    except (EOFError, OSError):
        pass
    finally:
        if dev:
            log("close", dev.busid)
            with glock:
                dev.in_use = False
        s.close()


def main():
    ls = socket.socket()
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", PORT))
    ls.listen(8)
    if "--ready" in opt:
        open(opt["--ready"], "w").write("ready\n")
    while True:
        c, _ = ls.accept()
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        threading.Thread(target=client, args=(c,), daemon=True).start()


main()
