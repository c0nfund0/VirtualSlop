/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_snap.h - disk snapshots of a VM folder, taken while the VM is
 * powered off (step 1 of the manager's snapshots; docs/VM_FORMAT.md
 * "Disk snapshots", docs/USAGE.md "Disk snapshots").
 *
 * Taking a snapshot freezes every writable disk of the VM (the boot disk
 * and its read-write `disk` lines; CDs, read-only disks and floppies are
 * not part of it): the image the VM wrote so far is never written again,
 * and a new VirtualBox differencing image (VDI, type 4) in the VM's
 * Snapshots folder takes the VM's later writes (src/disk/vdi_diff.h makes
 * them; disk_vdi.c reads the chains). A raw base image becomes the bottom
 * of such a chain, named by a UUID vslop gives it (a raw file has none).
 *
 * The list of snapshots - names, notes, times, which image each disk had
 * in each snapshot, and the current state's images - is one text file in
 * the VM folder, snapshots.cfg, read with vm.cfg's lexer (cfg_lex). vm.cfg
 * itself is never changed: it keeps naming the original disks, and vslop
 * -config replaces each one with the current state's image from
 * snapshots.cfg (dsnap_cfg_apply()). Every operation commits by replacing
 * snapshots.cfg atomically (host_save_file()); see disk_snap_ops.c for the
 * order of each one and why a crash at any point leaves a usable VM.
 *
 * The file is untrusted input (a VM folder may come from anywhere): size,
 * line and count limits, every id, parent and reference checked, cycles
 * and over-deep chains refused (dsnap_parse()). vslop only ever creates or
 * deletes files inside the VM's Snapshots folder whose names are its own
 * ({UUID}.vdi) and whose header says so, whatever the file lists.
 *
 * A VHD or VHDX disk (0.7.0) gets differencing VHDs or VHDXs of its own
 * format instead (disk_chain.h: Snapshots/{UUID}.vhd, .vhdx), which the
 * HCS engine opens too; their parents are found through the files' own
 * parent locators, confined as disk_chain.h says.
 *
 * Which files it may name (SECURITY.md AUD-02, AUD-03): a snapshot image
 * (an image with a parent) is always vslop's own Snapshots/{UUID}.vdi with
 * its own UUID (dsnap_parse() refuses anything else); a raw image is the
 * base of a disk line. Before vslop opens, locks, changes the attributes of
 * or merges into a file the list names, dsnap_image_allowed() checks it is
 * inside the VM folder (relative, no "..", no drive, and not out of it
 * through a link where the platform can tell), or else a base image that
 * is one of the disks the user named: vm.cfg's disks (registered by
 * dsnap_cfg_apply() and vslop -snapshot), which may be anywhere - a disk
 * imported "in place". A list found next to an image the user named
 * directly (-hda) therefore cannot steer vslop to a file outside the VM
 * folder; and the image found by a VDI header's parent UUID must be that
 * image's ancestor in the list (dsnap_near_image()).
 *
 * Live snapshots (0.3: these disks plus the running machine's state,
 * dsnap_live()) give a snapshot a "state = Snapshots/{UUID}.state" line,
 * the machine state file (src/core/vslop_snap.h) taken with the disks. A
 * state line is only ever vslop's own name inside the folder; a state
 * file no snapshot names is deleted by the next operation's cleanup (as
 * "drop" images are). A powered-off restore ignores the state (the VM
 * starts cold from the snapshot's disks).
 */
#ifndef VSLOP_DISK_DISK_SNAP_H
#define VSLOP_DISK_DISK_SNAP_H
#include "core/base.h"
#include "bios/bios_disk.h"   /* Disk: dsnap_live() */

#define DSNAP_FILE      "snapshots.cfg"
#define DSNAP_DIR       "Snapshots"
#define DSNAP_FORMAT    2   /* 2 (0.5): image lines may carry a content hash; written only
                              * when a raw base has one - otherwise the file stays format 1 */
#define DSNAP_MAX_DISKS 9            /* -hda and 8 -drive disks */
#define DSNAP_MAX_SNAPS 200
#define DSNAP_MAX_IMAGES 2048
#define DSNAP_MAX_DEPTH 60           /* images in one chain (disk_vdi.c reads 64) */
#define DSNAP_MAX_FILE  (512u << 10)
#define DSNAP_MAX_ITEMS 8192
#define DSNAP_NAME_MAX  100          /* bytes of a snapshot's name */
#define DSNAP_NOTE_MAX  2000         /* bytes of its description */
#define DSNAP_HASH_LEN  32           /* SHA-256, the raw bases' content identity */

typedef struct {
    int id, parent;        /* parent: an image id, 0 = a base (a disk vm.cfg names) */
    int raw;               /* a raw file (its UUID given by vslop), else a VDI */
    int drop;              /* no longer used: listed only until its file is deleted */
    uint8_t uuid[16];      /* a VDI's header UUID (as stored), or the raw file's given one */
    uint64_t size, mtime;  /* raw: the file when it was frozen (mtime 0 = not checked) */
    uint8_t hash[DSNAP_HASH_LEN];  /* raw, format 2: SHA-256 of the whole file when frozen */
    int have_hash;         /* 0 = the hash field is "-" (not checked; format 1, or
                              cleared while a delete's merge into it is pending) */
    char *path;            /* as written: relative to the VM folder, or absolute */
} DsImage;

typedef struct {
    int id, parent;        /* parent: a snapshot id, 0 = none (the first) */
    char *name, *time, *note, *state;   /* note: lines joined with \n; state: step 2's, kept */
    int img[DSNAP_MAX_DISKS];           /* per disk: the image frozen when it was taken */
    int linked;            /* 0.4: a linked clone's base: its images are another VM's (never deleted, never merged into) */
    int aimg[DSNAP_MAX_DISKS];          /* 0.7, per disk set aside: its image in this snapshot, 0 = none */
} DsSnap;

typedef struct {
    int ndisk;
    char *disk[DSNAP_MAX_DISKS];        /* vm.cfg's disks, as vm.cfg writes them */
    int current;                        /* the snapshot the current state is based on */
    int ntop, top[DSNAP_MAX_DISKS];     /* per disk: the image the VM writes now */
    DsImage *img; int nimg;
    DsSnap *snap; int nsnap;
    char *pending;                      /* an operation that did not finish ("take", "restore", "delete N", "cleanup",
                                           "merge-disk ID") */
    /* 0.7: disks set aside (vslop -snapshot VM detach-disk DISK keep): taken
     * out of vm.cfg, their images kept as they were - never written, never
     * opened by take, restore or delete - until merge-disk folds them into
     * their base. Not in disk[]/top[]/images; a snapshot's image of each is
     * DsSnap.aimg[]. */
    int naside;
    char *aside[DSNAP_MAX_DISKS];       /* the disk, as vm.cfg named it */
    int aside_top[DSNAP_MAX_DISKS];     /* the image it last ran on */
} DsTree;

/* The disk set aside (0.7) whose chain image id is in: its index in
 * t->aside, or -1 (an image of a disk in use, or not listed). */
int dsnap_aside_of(const DsTree *t, int id);
/* Parse and check snapshots.cfg's n bytes (buf[n] writable). 1 = ok; 0 =
 * err says why ("line N: ..." or what is inconsistent). Format 1 (0.4 and
 * older) is read as it was: image lines of 7 fields, a raw base checked by
 * size and modification time. Format 2 (0.5) image lines carry an 8th
 * field, the raw base's content hash (64 lowercase hex) or "-". */
int dsnap_parse(char *buf, size_t n, DsTree *t, char *err, size_t errn);
/* The file's text for t: malloc'ed, *n bytes. NULL = out of memory. */
char *dsnap_format(const DsTree *t, size_t *n);
void dsnap_free(DsTree *t);
DsImage *dsnap_image(const DsTree *t, int id);
DsSnap *dsnap_snap(const DsTree *t, int id);
DsSnap *dsnap_find(const DsTree *t, const char *name);   /* by name, or "#ID" */
int dsnap_uuid_parse(const char *s, uint8_t u[16]);       /* "{xxxxxxxx-...}" as VirtualBox shows it */
void dsnap_uuid_text(const uint8_t u[16], char out[40]);

/* The raw bases' content identity (format 2): SHA-256 of the whole file,
 * so a VM folder copied byte-identically (with new file times) still
 * passes, and any changed byte - in the middle, with a new time - is
 * refused. Self-contained, no dependency. */
typedef struct { uint32_t st[8]; uint64_t len; uint8_t buf[64]; size_t n; } DsSha256;
void dsnap_sha256_init(DsSha256 *c);
void dsnap_sha256_update(DsSha256 *c, const void *p, size_t n);
void dsnap_sha256_final(DsSha256 *c, uint8_t out[DSNAP_HASH_LEN]);
/* SHA-256 of the whole open file h (size bytes), read through host_pread
 * in 1 MiB chunks. 1 = ok (out set); 0 = a read failed - refused, never
 * guessed from a partial read. */
int dsnap_hash_file(HostFile h, uint64_t size, uint8_t out[DSNAP_HASH_LEN]);
void dsnap_hash_text(const uint8_t in[DSNAP_HASH_LEN], char out[65]);   /* 64 lowercase hex */
int dsnap_hash_parse(const char *s, uint8_t out[DSNAP_HASH_LEN]);      /* exactly 64 hex chars */
/* Load folder's snapshots.cfg: 1 = loaded, 0 = there is none, -1 = err. */
int dsnap_load(const char *folder, DsTree *t, char *err, size_t errn);
/* path resolved against the folder (with its separator) unless absolute: malloc'ed */
char *dsnap_resolve(const char *folder, const char *path);
/* Same file? Both paths normalised (separators, "." parts; case on Windows). */
int dsnap_same_path(const char *a, const char *b);

/* What a platform offers beyond the base contract (src/host/host_posix.c,
 * host_win.c; NULL members, or no dsnap_host at all, in test stubs): the
 * snapshot operations need mkdir/remove/set_readonly; stamp is the start
 * check's fast path for a raw base image (format 2 also records a content
 * hash, computed when the time no longer matches - a copied folder); canon
 * lets dsnap_path_inside() see links out of the VM folder. Each 1 = ok. */
typedef struct {
    int (*mkdir)(const char *path);                   /* 1 also when it exists */
    int (*remove)(const char *path);                  /* a file (read-only attribute cleared first) */
    int (*set_readonly)(const char *path, int ro);
    int (*stamp)(const char *path, uint64_t *mtime);  /* the file's modification time, any unit, never 0 */
    int (*canon)(const char *path, char *out, size_t n);   /* an existing file's or folder's real path, links followed */
    /* vslop clone (disk_copy.h): a folder renamed, refused when `to`
     * exists; an empty folder removed */
    int (*rename_dir)(const char *from, const char *to);
    int (*rmdir)(const char *path);
    /* combine (0.7): the file `from` renamed over the file `to`, atomically
     * (a crash leaves one or the other), the rename on the drive */
    int (*replace)(const char *from, const char *to);
} DsnapHost;
extern const DsnapHost *dsnap_host;
extern const DsnapHost host_dsnap;      /* the platform's (src/host/host_posix.c, host_win.c) */

/* Linked clones (0.4, `vslop clone NAME NEW --linked SNAPSHOT`): the
 * clone's disks are differencing images on this VM's snapshot images, so
 * those must never change while the clone exists. The source folder's
 * DSNAP_LINKS lists each clone ("clone = SNAPSHOT_ID,FOLDER_NAME"; the
 * clone's folder is FOLDER_NAME next to this one, a bare name); a record
 * whose folder has no vm.cfg any more is stale and ignored. The file is
 * untrusted (a VM folder may come from anywhere): at most DSNAP_LINKS_MAX
 * records, the size bounded, a name that is not a bare folder name refused,
 * and a file that does not read refuses every delete and restore (fail
 * closed). dsnap_links(): the records (all, or only the live ones); n, or
 * -1 with err. dsnap_link_add(): one more, stale ones dropped. */
#include "disk/linked_clones.h"   /* DSNAP_LINKS, DsLink, the parser */
int dsnap_links(const char *folder, DsLink *out, int max, int all, char *err, size_t errn);
int dsnap_link_add(const char *folder, int snap, const char *name, char *err, size_t errn);
char *dsnap_link_dir(const char *folder, const char *name);
int dsnap_link_name_ok(const char *name, size_t n);          /* a bare folder name, as a record holds */   /* the folder NAME next to folder (malloc'ed) */

/* Confinement (AUD-02, AUD-03; see the top). dsnap_path_inside(): path, as
 * a list or a .vbox file writes it, names a file inside folder ("" = the
 * current one). dsnap_trust_disk(): path (as vm.cfg's -hda/-drive gives it)
 * is a disk the user named. dsnap_image_allowed(): vslop may open the file
 * of image im of the list in folder. */
int dsnap_path_inside(const char *folder, const char *path);
void dsnap_trust_disk(const char *path);
int dsnap_image_allowed(const char *folder, const DsImage *im);
/* im's path is vslop's own name for a snapshot image: Snapshots/{its
 * UUID}.vdi, or (0.7.0) .vhd or .vhdx on a VHD or VHDX disk.
 * dsnap_own_kind(): DSNAP_KIND_VDI, _VHD, _VHDX for such a name, else 0. */
#define DSNAP_KIND_VDI  1
#define DSNAP_KIND_VHD  2
#define DSNAP_KIND_VHDX 3
int dsnap_own_name(const DsImage *im);
int dsnap_own_kind(const DsImage *im);
/* path is a disk the user named (dsnap_trust_disk()): exactly that file */
int dsnap_trusted(const char *path);
/* rel (a snapshot's "state =") is vslop's own name for a state file,
 * Snapshots/{UUID}.state, inside folder */
int dsnap_state_ok(const char *folder, const char *rel);

/* For disk_vdi.c: the snapshots.cfg in the folder of near_path or the one
 * above it (an image in the VM folder, or in its Snapshots folder), loaded
 * once per folder. dsnap_near_image(): the parent with UUID uuid of the
 * image near_path whose own UUID is child - its path, malloc'ed, and *info
 * (its path member not set) - or NULL when the list does not have the
 * child or the parent is not its ancestor there (the other lookups go on).
 * Dies when the list names it outside the VM folder (dsnap_image_allowed()). */
char *dsnap_near_image(const char *near_path, const uint8_t child[16], const uint8_t uuid[16], DsImage *info);
/* path is an image of those snapshots that is not one of the current
 * state's: writing it would change what the snapshots hold. */
int dsnap_near_frozen(const char *path);
/* May the image at path change its size, as far as the snapshots.cfg and
 * linked-clones.cfg near it say? 0 = no, err says why: an image a snapshot
 * (and so a linked clone, which is built on one) keeps, or a list that
 * cannot be read (fail closed). */
int dsnap_size_free(const char *path, char *err, size_t errn);
/* The same for the snapshots.cfg of the VM folder `folder` (a full path):
 * path (a full path) is one of its images that no disk's current state
 * uses - a base or snapshot image frozen by a snapshot of that VM.
 * Read only; a missing or damaged list is "no". For -hda/-drive on another
 * VM's frozen disk (bios_disk.h disk_snap_owner, ctl/vmlib.h). */
int dsnap_frozen_in(const char *folder, const char *path);

/* -config (src/core/options.c, after cfg_expand_argv()): when the VM
 * folder has snapshots.cfg, each writable disk in argv that it lists
 * (-hda FILE, -drive ...file=FILE) becomes the current state's image.
 * Dies when snapshots.cfg is damaged or an image is missing. */
void dsnap_cfg_apply(const char *cfg_path, int argc, char **argv);

/* vslop -snapshot VM list|take|restore|delete|repair|detach-disk ... (disk_snap_ops.c).
 * argv[0] is the VM (folder or vm.cfg). Exit status. */
int dsnap_main(int argc, char **argv);

/* Live snapshots (disk_snap_ops.c): take (restore 0) or restore the
 * snapshot NAME of the VM running from cfg (its vm.cfg), the machine
 * paused, its disks flushed. The disk side is take's and restore's
 * crash-safe order as for a powered-off VM; the running disks go on as
 * the VM's lock (no second open) and switch to their new images
 * (vdi_push(), vdi_switch()). The machine state goes through ops:
 *  take:    save() writes the state file at path, after the new images
 *           are written and before the commit (a refusal there undoes the
 *           take: nothing changed);
 *  restore: check() reads and checks the state file whole before anything
 *           changes; after the commit and the switch apply() applies what
 *           check() read.
 * link: the snapshot the state belongs to - its id in the list and the
 * {UUID} of the state file's name - for the state file's section DSN0
 * (not the disks' image UUIDs: deleting an earlier snapshot merges its
 * images, while the snapshot's disks stay what they were).
 * 1 = done (msg says what); 0 = refused, nothing changed (msg why);
 * -1 = failed after the commit (the disks are the new state's, the
 * machine is not): the caller stops the machine as crashed (msg). */
typedef struct {
    int snap;
    char file[40];   /* "{UUID}" of Snapshots/{UUID}.state */
} DsStateLink;
typedef struct {
    void *ctx;
    Disk *const *run; int nrun;   /* the VM's open writable disks */
    int (*save)(void *ctx, const char *path, const DsStateLink *link, char *err, size_t errn);
    int (*check)(void *ctx, const char *path, const DsStateLink *link, char *err, size_t errn);
    int (*apply)(void *ctx, char *err, size_t errn);
} DsLiveOps;
/* extra: take - the note (NULL: none; "\\n" a new line, as -note's);
 * restore - NULL, or the name to keep the current state under first (as
 * -keep: a live take of its own, then the restore) */
int dsnap_live(const char *cfg, int restore, const char *name, const char *extra, const DsLiveOps *ops, char *msg, size_t msgn);
/* A running VM's window (Machine > Load snapshot, 0.5): the snapshots of
 * cfg's VM folder, newest (highest id) first, with whether each holds a
 * running state (taken while the VM ran: it can be loaded live). Names are
 * snapshots.cfg's text: the caller filters them for display. 1 = *n of
 * them in out (at most max); 0 = no snapshots.cfg; -1 = msg says why. */
typedef struct { int id, state; char name[DSNAP_NAME_MAX + 1]; } DsListed;
int dsnap_list_cfg(const char *cfg, DsListed *out, int max, int *n, char *msg, size_t msgn);

/* Save state (0.4): "savestate" on the control port (ctl/control.c) is a
 * live take of the snapshot DSNAP_SAVED, then power off. At the next
 * start from vm.cfg (options.c, before dsnap_cfg_apply()) this finds it:
 * when it is the newest snapshot, the current state builds on it and its
 * images are empty (nothing written since), its state file is renamed
 * Snapshots/resume-ID-{UUID}.state and the snapshot deleted (powered off,
 * its images merged back: the disks are as saved); the machine then loads
 * that file before it runs (dsnap_resume, ctl_start()) and deletes it. A crash
 * between the steps: the next start goes on from the file. Not
 * resumable (the disks changed since, a later snapshot): a note, a cold
 * start, and the snapshot stays. 1 = resume from *path (malloc'ed; *snap
 * and file: its link), 0 = nothing to resume, -1 = refused (msg). */
#define DSNAP_SAVED "Saved state"
int dsnap_resume_prepare(const char *cfg, char **path, uint32_t *snap, char file[40], char *msg, size_t msgn);
/* What opts_parse() found to resume (path NULL: nothing); ctl_start()
 * (src/ctl/control.c) loads it. Set once, before the machine starts. */
typedef struct { char *path; uint32_t snap; char file[40]; } DsResume;
extern DsResume dsnap_resume;

#endif /* VSLOP_DISK_DISK_SNAP_H */
