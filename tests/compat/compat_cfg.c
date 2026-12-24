/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * compat_cfg.c - vm.cfg as vslop-manager writes it and as vslop reads it,
 * compiled against any vslop source tree from 0.2.0 on (only interfaces
 * every release has: mgr_preset(), mgr_vm_write(), mgr_vm_parse(),
 * cfg_parse()). tests/compat/make_fixtures.sh builds it against an old
 * release's tree to write the fixtures; tests/test_compat.sh builds it
 * against this tree to read them.
 *
 *   compat_cfg write DIR      the manager's VMs (each preset, and one with
 *                             every field) as DIR/NAME.cfg
 *   compat_cfg expand FILE    the options vslop -config FILE runs with,
 *                             one per line with its value (paths joined to a fixed VM
 *                             folder, Windows' rules, so the output does
 *                             not depend on where FILE lies)
 *   compat_cfg rewrite FILE   FILE read and written back by the manager
 *                             (what Settings > OK does), to stdout
 *   compat_cfg side FILE      FILE read as a VM's manager.cfg
 *   compat_cfg labels DIR     (0.6 on) a VM with a group and tags as the
 *                             manager writes it, DIR/with/ (vm.cfg,
 *                             manager.cfg, labels.cfg), and the same VM
 *                             without them, DIR/without/
 */
#include "manager_core.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#define VM_PATH "C:\\Users\\user\\vslop VMs\\Test VM\\vm.cfg"

static char buf[CFG_MAX_FILE + 1];
static size_t buf_n;

static int read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "compat_cfg: cannot open %s\n", path); return 0; }
    buf_n = fread(buf, 1, CFG_MAX_FILE, f);
    fclose(f);
    buf[buf_n] = 0;
    return 1;
}

static int write_vm(const char *dir, const char *name, const MgrVm *vm)
{
    static char out[CFG_MAX_FILE];
    char err[256], path[4096];
    if (!mgr_vm_write(vm, out, sizeof out, err, sizeof err)) { fprintf(stderr, "compat_cfg: %s: %s\n", name, err); return 0; }
    snprintf(path, sizeof path, "%s/%s.cfg", dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);   /* owner-only, as vslop-manager's files */
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!f) { if (fd >= 0) close(fd); return 0; }
    fputs(out, f);
    return fclose(f) == 0;
}

static void base(MgrVm *vm, int os, const char *name)
{
    memset(vm, 0, sizeof *vm);
    mgr_preset(vm, os, "C:\\vslop\\OVMF.fd");
    snprintf(vm->name, sizeof vm->name, "%s", name);
    mgr_other_set(vm, "uuid", "6f1c2a90-4be3-4a5e-9d0c-1b2c3d4e5f60");
}

static int cmd_write(const char *dir)
{
    static MgrVm vm;
    static const struct { int os; const char *file, *name; } presets[] = {
        { MGR_OS_WIN11, "windows11", "Windows 11" }, { MGR_OS_LINUX, "linux", "Ubuntu" },
        { MGR_OS_OTHER, "other", "FreeDOS" }, { MGR_OS_SECURE, "linux-secure", "Alpine secure" },
    };
    for (size_t i = 0; i < sizeof presets / sizeof presets[0]; i++) {
        base(&vm, presets[i].os, presets[i].name);
        snprintf(vm.hda, sizeof vm.hda, "disk.vdi");
        snprintf(vm.cdrom, sizeof vm.cdrom, "D:\\iso\\install #1.iso");
        if (!write_vm(dir, presets[i].file, &vm)) return 0;
    }
    /* every field the manager has in all releases */
    base(&vm, MGR_OS_WIN11, "Everything, 100% \"quoted\"");
    snprintf(vm.desc, sizeof vm.desc, "A VM with every setting; note = with an equals sign");
    snprintf(vm.icon, sizeof vm.icon, "windows");
    snprintf(vm.note, sizeof vm.note, "# a comment line the manager keeps\n");
    vm.ram_mb = 3072; vm.cpus = 4; vm.nested = 1;
    snprintf(vm.hda, sizeof vm.hda, "disk.vdi");
    snprintf(vm.cdrom, sizeof vm.cdrom, "D:\\iso\\Win11 23H2.iso");
    snprintf(vm.boot, sizeof vm.boot, "dc");
    snprintf(vm.kbd, sizeof vm.kbd, "us");
    snprintf(vm.tpm, sizeof vm.tpm, "tpm.state");
    if (!mgr_disk_parse("data.vdi,bus=virtio", &vm.disk[0]) || !mgr_disk_parse("file=D:\\iso\\drivers, v2.iso,media=cdrom", &vm.disk[1]) ||
        !mgr_disk_parse("old.img,bus=ide,ro", &vm.disk[2])) { fprintf(stderr, "compat_cfg: disk\n"); return 0; }
    vm.ndisk = 3;
    snprintf(vm.nic[0], sizeof vm.nic[0], "user,host,model=e1000e");
    snprintf(vm.nic[1], sizeof vm.nic[1], "user,restrict=internet");
    vm.nnic = 2;
    snprintf(vm.vnc, sizeof vm.vnc, "5901");
    vm.control_port = 5555;
    snprintf(vm.control_token, sizeof vm.control_token, "SECRETSECRET");
    snprintf(vm.share[0], sizeof vm.share[0], "docs=C:\\Users\\user\\Documents,ro");
    snprintf(vm.share[1], sizeof vm.share[1], "build=D:\\build,uid=1000,gid=1000");
    vm.nshare = 2;
    mgr_other_set(&vm, "vga", "std");
    mgr_other_flag(&vm, "audio", 1);
    mgr_other_set(&vm, "snapdir", "snapshots");
    mgr_other_set(&vm, "agent", "off");
    mgr_other_set(&vm, "on-crash", "stop");
    mgr_other_set(&vm, "bios-vars", "efivars.fd");
    mgr_other_set(&vm, "werror", "stop");
#ifdef MGR_USB   /* 0.3: host USB devices */
    if (!mgr_usb_parse("usb-device", "046d:c52b,serial=ABC123", &vm.usbd[0]) ||
        !mgr_usb_parse("usbdev", "usbip:127.0.0.1:3240,busid=1-2", &vm.usbd[1])) { fprintf(stderr, "compat_cfg: usb\n"); return 0; }
    vm.nusb = 2;
#endif
    return write_vm(dir, "everything", &vm);
}

static int write_text(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!f) { if (fd >= 0) close(fd); return 0; }
    fputs(text, f);
    return fclose(f) == 0;
}

static int cmd_side(const char *file)
{
    static MgrVm vm;
    char err[256];
    if (!read_file(file)) return 0;
    if (!mgr_vmside_parse(buf, buf_n, &vm, err, sizeof err)) { fprintf(stderr, "compat_cfg: %s: %s\n", file, err); return 0; }
    printf("debug %s\nextra %s\n", vm.debug, vm.extra);
    return 1;
}

#ifdef MGR_LABELS_FILE   /* 0.6: labels.cfg */
static int cmd_labels(const char *dir)
{
    static MgrVm vm;
    static char out[CFG_MAX_FILE];
    char err[256], p[4096];
    for (int with = 0; with < 2; with++) {
        base(&vm, MGR_OS_WIN11, "Grouped");
        snprintf(vm.hda, sizeof vm.hda, "disk.vdi");
        vm.control_port = 5555;
        snprintf(vm.control_token, sizeof vm.control_token, "SECRETSECRET");
        snprintf(vm.debug, sizeof vm.debug, "stat");
        snprintf(vm.extra, sizeof vm.extra, "-gditext");
        if (with && (!mgr_labels_set_group(&vm.lbl, "Lab VMs", err, sizeof err) || !mgr_tags_parse("ci, windows", &vm.lbl, err, sizeof err))) return 0;
        snprintf(p, sizeof p, "%s/%s", dir, with ? "with" : "without");
        mkdir(p, 0700);
        snprintf(p, sizeof p, "%s/%s", dir, with ? "with" : "without");
        if (!write_vm(p, "vm", &vm)) return 0;
        if (!mgr_vmside_write(&vm, out, sizeof out)) return 0;
        snprintf(p, sizeof p, "%s/%s/manager.cfg", dir, with ? "with" : "without");
        if (!write_text(p, out)) return 0;
        if (with) {
            if (!mgr_labels_write(&vm.lbl, out, sizeof out)) return 0;
            snprintf(p, sizeof p, "%s/with/" MGR_LABELS_FILE, dir);
            if (!write_text(p, out)) return 0;
            MgrLabels back;
            size_t n = strlen(out);
            memcpy(buf, out, n);
            if (!mgr_labels_parse(buf, n, &back) || back.ro || strcmp(back.group, "Lab VMs") || back.ntag != 2) { fprintf(stderr, "compat_cfg: labels.cfg does not read back\n"); return 0; }
        }
    }
    return 1;
}
#endif

static int cmd_expand(const char *file)
{
    char err[256];
    int n = 0;
    if (!read_file(file)) return 0;
    cfg_win_paths = 1;
    char **av = cfg_parse(VM_PATH, buf, buf_n, &n, err, sizeof err);
    if (!av) { printf("refused: %s\n", err); return 1; }
    for (int i = 0; i < n; i++) {   /* an option, and its value when one follows (none starts with '-' here) */
        if (i + 1 < n && av[i + 1][0] != '-') { printf("%s %s\n", av[i], av[i + 1]); i++; }
        else printf("%s\n", av[i]);
    }
    return 1;
}

static int cmd_rewrite(const char *file)
{
    static MgrVm vm;
    static char out[CFG_MAX_FILE];
    char err[256];
    if (!read_file(file)) return 0;
    if (!mgr_vm_parse(buf, buf_n, &vm, err, sizeof err)) { fprintf(stderr, "compat_cfg: %s: %s\n", file, err); return 0; }
    if (!mgr_vm_write(&vm, out, sizeof out, err, sizeof err)) { fprintf(stderr, "compat_cfg: %s: %s\n", file, err); return 0; }
    fputs(out, stdout);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: compat_cfg write DIR | expand FILE | rewrite FILE | side FILE | labels DIR\n"); return 2; }
    int ok = !strcmp(argv[1], "write") ? cmd_write(argv[2]) : !strcmp(argv[1], "expand") ? cmd_expand(argv[2]) :
             !strcmp(argv[1], "rewrite") ? cmd_rewrite(argv[2]) : !strcmp(argv[1], "side") ? cmd_side(argv[2]) :
#ifdef MGR_LABELS_FILE
             !strcmp(argv[1], "labels") ? cmd_labels(argv[2]) :
#endif
             (fprintf(stderr, "compat_cfg: %s?\n", argv[1]), 0);
    return ok ? 0 : 1;
}
