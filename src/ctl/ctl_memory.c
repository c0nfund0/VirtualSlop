/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ctl_memory.c - see ctl_memory.h. */
#include "ctl/ctl_memory.h"
#include "ctl/control.h"
#include "core/vm_crash.h"
#include "core/vslop_config.h"
#include "disk/disk_resize.h"

#define MBU(x) ((unsigned long long)((x) >> 20))
#define CM_NO_DRIVER "no driver for it runs in the guest (Linux: virtio_mem; Windows: viomem from the virtio-win disc)"

/* Lock held. */
static const char *cm_why(const VmemInfo *i, int have)
{
    if (!have) return "the VM was started without a maximum (-mem-max; Settings, System)";
    if (vm_crashed) return "the machine crashed: reset it first";
    if (!i->driver) return CM_NO_DRIVER;
    return NULL;
}
const char *ctl_memory(VmemInfo *out)
{
    LOCK();
    int have = vmem_info(out);
    const char *why = cm_why(out, have);
    UNLOCK();
    return why;
}
void ctl_memory_line(char *out, size_t n)
{
    VmemInfo i;
    const char *why = ctl_memory(&i);
    snprintf(out, n, "start=%llu now=%llu asked=%llu max=%llu step=%llu driver=%s%s%s", MBU(i.start), MBU(i.now), MBU(i.asked), MBU(i.max),
             MBU(i.block), i.driver ? "running" : "none", why ? " fixed: " : i.refused ? " note: the host had no memory for all of the last growth" : "",
             why ? why : "");
}

void ctl_cfg_set(const char *key, const char *val, char *note, size_t noten)
{
    note[0] = 0;
    if (!cfg_file) return;
    HostFile f;
    int ro = 0, ok = 0;
    char *txt = NULL, *out = NULL;
    size_t n = 0;
    if (host_open(&f, cfg_file, 0, &ro)) {
        uint64_t sz = host_size(f);
        if (sz <= CFG_MAX_FILE && (txt = (char *)malloc((size_t)sz + 1)) && (!sz || host_pread(f, 0, txt, (uint32_t)sz))) n = (size_t)sz;
        else { free(txt); txt = NULL; }
        host_close(f);
    }
    size_t cap = n + CFG_MAX_LINE;
    if (txt && (out = (char *)malloc(cap))) {
        size_t on = 0;
        ok = cfg_key_edit(txt, n, key, val, out, cap, &on) && ((on == n && !memcmp(out, txt, n)) || host_save_file(cfg_file, out, on));
    }
    if (ok) snprintf(note, noten, "; kept in vm.cfg");
    else if (val) snprintf(note, noten, "; vm.cfg could not be changed: set %s = %s there to keep it", key, val);
    else snprintf(note, noten, "; vm.cfg could not be changed: take %s out there to keep it", key);
    free(txt);
    free(out);
}

int ctl_memory_set(const char *size, char *msg, size_t msgn)
{
    uint64_t bytes;
    VmemInfo i;
    char why[300], note[160], val[24];
    if (!disk_resize_parse(size, &bytes)) return snprintf(msg, msgn, "memory set: SIZE is a number of MB, or with M, G or T (6G)"), 0;
    LOCK();
    int ok = 0, have = vmem_info(&i);
    uint64_t was = i.asked;
    if (ctl_snapshot_busy()) snprintf(why, sizeof why, "a snapshot is being taken or loaded; try again");
    else if (have && vm_crashed) snprintf(why, sizeof why, "the machine crashed: reset it first");
    else ok = vmem_ask(bytes, why, sizeof why);
    vmem_info(&i);
    UNLOCK();
    if (!ok) return snprintf(msg, msgn, "memory set: %s", why), 0;
    snprintf(val, sizeof val, "%llu", MBU(i.asked));
    ctl_cfg_set("mem-now", val, note, sizeof note);
    snprintf(msg, msgn, "memory: %llu MB asked for (was %llu MB), %llu MB now; %s%s", MBU(i.asked), MBU(was), MBU(i.now),
             i.driver ? "the guest changes it as it can" : CM_NO_DRIVER ": it changes when one does", note);
    return 1;
}
