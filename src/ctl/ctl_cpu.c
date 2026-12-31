/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ctl_cpu.c - see ctl_cpu.h. */
#include "ctl/ctl_cpu.h"
#include "core/cpu_throttle.h"
#include "core/engine.h"
#include "core/vm_crash.h"
#include "core/vslop_config.h"
#include "ctl/gdbstub.h"
#include "dev/dev_cpuhp.h"
#include "disk/disk_guard.h"

#define CC_WAIT_MS 3000

/* vm.cfg: key = val (NULL: without the key). note: what came of it. */
static void cc_cfg(const char *key, const char *val, char *note, size_t noten)
{
    note[0] = 0;
    if (!cfg_file) return;
    HostFile f;
    int ro = 0;
    char *txt = NULL, *out = NULL;
    size_t n = 0, on = 0;
    if (host_open(&f, cfg_file, 0, &ro)) {
        uint64_t sz = host_size(f);
        if (sz <= CFG_MAX_FILE && (txt = (char *)malloc((size_t)sz + 1)) && (!sz || host_pread(f, 0, txt, (uint32_t)sz))) n = (size_t)sz;
        else { free(txt); txt = NULL; }
        host_close(f);
    }
    size_t cap = n + 128;
    int ok = txt && (out = (char *)malloc(cap)) && cfg_key_edit(txt, n, key, val, out, cap, &on);
    if (ok && on == n && !memcmp(txt, out, n)) snprintf(note, noten, "; vm.cfg says so already");
    else if (!ok || !host_save_file(cfg_file, out, on)) snprintf(note, noten, "; vm.cfg could not be changed: the next start has the old value");
    else snprintf(note, noten, "; kept in vm.cfg");
    free(txt);
    free(out);
}

const char *ctl_cpu_fixed(void)
{
    if (!cpuhp_on() && engine_cpu_count_why()) return engine_cpu_count_why();
    if (!cpuhp_on()) return "this VM's CPU count is fixed while it runs: shut it down to change it, or, for a Linux guest, start it with room "
                            "for more (max-cpus in vm.cfg, -max-cpus N)";
    if (vm_crashed) return "the machine crashed: reset it first";
    if (gdb_session_on()) return "not while gdb is attached";
    return NULL;
}

int ctl_cpu_count(int n, char *msg, size_t msgn)
{
    char num[16], note[120];
    const char *no = NULL;
    CpuhpInfo i;
    LOCK();
    int was = cpu_on_count(), was_want = cpu_wanted();
    if (n < 1 || n > g_ncpu) no = "";
    if (!no || !cpuhp_on()) no = ctl_cpu_fixed();
    if (!no && ctl_snapshot_busy()) no = "a snapshot is being taken or loaded; try again";
    if (!no) cpuhp_want(n);
    UNLOCK();
    if (no && !*no) return snprintf(msg, msgn, "cpu count: N is 1 to %d (max-cpus)", g_ncpu), 0;
    if (no) return snprintf(msg, msgn, "cpu count: %s", no), 0;
    ctl_plat_kick(0);
    int paused = 0;
    for (int ms = 0; ; ms += 20) {
        LOCK();
        cpuhp_info(&i);
        paused = ctl_paused || disk_hold;
        UNLOCK();
        if ((!i.adding && !i.removing) || ms >= CC_WAIT_MS || paused || g_quit || i.refused) break;
        host_sleep_ms(20);
    }
    if (i.fail[0]) return snprintf(msg, msgn, "cpu count: this computer refused another CPU: %s; the VM has %d", i.fail, i.on), 0;
    snprintf(num, sizeof num, "%d", n);
    cc_cfg("smp", num, note, sizeof note);
    if (i.adding || i.removing) {
        snprintf(msg, msgn, "cpu: %d CPU%s now, %d asked for: %s%s", i.on, i.on == 1 ? "" : "s", n,
                 paused ? "done when the VM runs again"
                 : i.refused ? "the guest refused to give one up (is it in use or kept online?); the next reset or start has the new count"
                 : i.removing ? "the guest has not given them up yet (only a running Linux guest does); the next reset or start has the new count"
                              : "still being added", note);
        return 1;
    }
    snprintf(msg, msgn, "cpu: %d CPU%s (was %d%s)%s%s", i.on, i.on == 1 ? "" : "s", was, was == was_want ? "" : ", another count asked for",
             i.on > was ? "; the guest is told: a Linux guest may need to switch them on "
                          "(echo 1 > /sys/devices/system/cpu/cpuN/online); Windows takes none before its next start" : "", note);
    return 1;
}

int ctl_cpu_limit(int percent, char *msg, size_t msgn)
{
    char num[16], note[120];
    if (percent < 0 || percent > 100) return snprintf(msg, msgn, "cpu limit: PERCENT is 1 to 100, or off"), 0;
    if (!cpu_throttle_set(percent)) return snprintf(msg, msgn, "cpu limit: this computer refused the thread that keeps it; the limit is as it was"), 0;
    snprintf(num, sizeof num, "%d", percent);
    cc_cfg("cpu-limit", percent ? num : NULL, note, sizeof note);
    int m = cpu_throttle_milli(), n = cpu_on_count();
    if (!m) snprintf(msg, msgn, "cpu: no limit%s", note);
    else snprintf(msg, msgn, "cpu: at most %d%% of this computer's CPU time, %d.%02d of its %d logical processors%s%s", percent, m / 1000, m % 1000 / 10,
                  cpu_throttle_lps(), cpu_throttle_slows(n) ? "" : " (more than this VM's CPUs can use: it is not slowed)", note);
    return 1;
}

void ctl_cpu_text(CtlOut *o)
{
    CpuhpInfo i;
    int used = cpu_throttle_measure(200), m = cpu_throttle_milli();
    LOCK();
    cpuhp_info(&i);
    const char *no = ctl_cpu_fixed();
    UNLOCK();
    co_printf(o, "count %d\nasked %d\nmax %d\nadding %d\nremoving %d\nrefused %d\n", i.on, i.want, i.max, i.adding, i.removing, i.refused);
    if (no) co_printf(o, "change no %s\n", no);
    else co_printf(o, "change yes\n");
    int pct = m ? cpu_throttle_pct() : 0;
    if (pct) co_printf(o, "limit %d\nlimit-cpus %d.%02d\n", pct, m / 1000, m % 1000 / 10);
    else co_printf(o, "limit off\n");
    co_printf(o, "slows %d\nhost-cpus %d\nused-cpus %d.%02d\n", cpu_throttle_slows(i.on), cpu_throttle_lps(), used / 1000, used % 1000 / 10);
}
