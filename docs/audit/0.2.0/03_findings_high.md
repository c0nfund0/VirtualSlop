# 03 — Findings: High severity

## AUD-01 — High — Heap use-after-free **write** in USB/IP passthrough reply path (hostile USB/IP server)

- **CWE:** CWE-416 (Use After Free); **attacker:** the USB/IP server (`-usbdev HOST:PORT`, default
  `127.0.0.1:3240`, plaintext TCP — a LAN MitM also qualifies), assisted by a guest keeping IN
  transfers in flight. **precondition:** `-usbdev` in use.
- **Locations:** `src/dev/usb_pass.c:377-391` (`usb_pass_reply`), racing
  `src/dev/usb_pass.c:322-326` (`pass_tx` `ret_early` → `pass_done`), free at
  `src/dev/dev_xhci.c:613` (`xa_free` → `free(a->x.buf)`, reached from `xa_collect()` on the vCPU
  thread once `x->done` is set by `pass_done`, `usb_pass.c:128-137`).
- **Description:** `usb_pass_reply()` validates `r.actual <= x->len` under the lock, then **drops
  the lock and reads `r.actual` bytes from the socket into `x->buf`**:

  ```c
  /* usb_pass.c:377-380 */
  UNLOCK();
  /* The buffer is the device's until done is set; nothing else completes
     a sent URB while this thread lives (pass_thread_end() runs after it). */
  if (dst && !rd(ctx, dst, r.actual)) { ... }
  ```

  The comment's invariant is false: the sender thread's `ret_early` path (set by a `RET_UNLINK`
  handler at `usb_pass.c:354`) calls `pass_done()` — which sets `x->done` and lets `xa_collect()`
  free `x->buf` — **while the receiver is still blocked in `rd()`**. If the server dribbles the
  IN data, each `host_recv_wait` chunk writes server-controlled bytes into freed heap.
- **Impact:** heap UAF write with attacker-controlled content and length (up to `XHCI_ASYNC_BYTES`
  = 4 MB per TD) in the host process → heap corruption, likely host code execution; at minimum a
  reliable crash. Requires the opt-in `-usbdev` feature and winning a race the server can retry
  indefinitely.
- **Fix:** never free a buffer a receiver may still write into — read into a per-device bounce buffer
  and copy into `x->buf` under the lock, or add a per-URB `rx_active` flag and defer the free in
  `xa_collect()`/`xa_free()` until `done && !rx_active` (or refcount the `XhciAsync`).

## AUD-02 — High — `snapshots.cfg` raw-image UUID indirection reads an arbitrary host file into the guest

- **CWE:** CWE-22 / CWE-200 (arbitrary file read); **attacker:** a malicious VM folder the user
  opens (`vslop -hda shipped.vdi` or `-config vm.cfg`).
- **Locations:** `src/disk/disk_vdi.c:447-462` (`vdi_open_parent` step 0),
  `src/disk/disk_snap.c:49-58` (`dsnap_resolve` returns absolute paths unchanged),
  `src/disk/disk_snap.c:480-492` (`dsnap_near_image` matches any cfg image by UUID),
  `src/disk/disk_vdi.c:419-445` (`vdi_raw_level` checks only size, and mtime when non-zero).
- **Description:** a differencing VDI's header carries a parent `link` UUID. `vdi_open_parent`
  first looks that UUID up in any `snapshots.cfg` found near the image; if the matching
  `image = ID,PARENT,raw,{UUID},SIZE,MTIME,PATH` line is `raw`, the **PATH is opened as the raw
  base disk**. `ds_check()` validates only the cfg's own parent chain, never that the `link` UUID
  inside the VDI file corresponds to a cfg entry that is actually an ancestor — so an attacker ships a
  cfg with an unreferenced `raw` entry pointing at e.g. `/home/user/.ssh/id_rsa` (mtime `0` skips
  the stamp check), plus a differencing VDI whose header `link` is that entry's UUID. The guest
  then reads the first `child->size` bytes of any user-readable host file as disk sectors — silent
  disclosure of SSH keys, browser profiles, or other VMs' `vm.cfg` control tokens.
- **Fix:** confine every cfg/registry-resolved path to the VM folder (reject absolute paths and any
  normalized path escaping the folder via `realpath` prefix check), and require that the image
  found by UUID is a genuine ancestor of `child` in the cfg's parent-id chain (and that a raw base's
  path equals the `disk` line it serves).
