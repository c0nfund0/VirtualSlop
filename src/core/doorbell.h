/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * doorbell.h - queue notifications that do not stop the vCPU. A device
 * (dev_virtio.c: each queue's notify register; off unless
 * VSLOP_DEBUG=doorbells, see vio_doorbell_on() for why) asks for a slot at start-up
 * and says where its register is whenever the guest moves it (a PCI BAR).
 * Where the platform can (KVM's ioeventfd, WHP's doorbell events), a
 * guest write there signals an event and the vCPU goes on at once; the
 * platform's doorbell thread then calls the slot's function under the
 * device lock. A write the hypervisor does not match (another size or
 * instruction, a platform without the feature, a slot not armed) still
 * exits as a memory write and reaches the device through its MMIO
 * handler: the doorbell only takes a fast way to the same function.
 *
 * Snapshots: doorbell_hold() keeps the thread from running a notification
 * while a snapshot is saved (the RAM is written after the lock is let go)
 * and runs every one signalled so far first; after a snapshot is loaded,
 * every armed slot's function runs once (doorbell_after_load(), from
 * machine_poll()), so a notification the guest wrote just before the save
 * but which was not yet run is not lost. A device's function must therefore
 * accept a notification with nothing new (virtio's always do: they look
 * at the available ring).
 *
 * The device lock protects the table; slots are only added at start-up,
 * before the platform starts its thread (doorbell_count() is then final).
 *
 * The platform's thread, after running notifications, keeps looking for
 * new ones for doorbell_spin_ns() before it sleeps: a guest waiting on one
 * request (queue depth 1) writes the next notify within microseconds of
 * the answer, and a thread asleep takes longer to wake than the exit the
 * doorbell saved.
 *
 * Diagnostics: the control port's `stat` (doorbell_stat()) says what the
 * platform has, how many slots are armed, and for each the notifies that
 * came as doorbells and those that still exited to vslop
 * (doorbell_trapped()), and how often the thread found work while it
 * looked and after it slept. A refusal is a note with the hypervisor's
 * code, from the platform. VSLOP_DEBUG=doorbells or dbcount logs how many
 * are armed whenever that changes; dbcount also logs each slot's counts
 * every 5 seconds. (Not "dbstat": debug_on() matches parts of words, and
 * that would turn on the "stat" trace too.)
 */
#ifndef VSLOP_CORE_DOORBELL_H
#define VSLOP_CORE_DOORBELL_H
#include <stddef.h>
#include <stdint.h>

#define DOORBELL_MAX 48   /* below WaitForMultipleObjects' 64, with room for the thread's own */

typedef struct {
    int  (*create)(int slot);                  /* at doorbell_add(): the slot's event; 0 = none (slot unused) */
    int  (*arm)(int slot, uint64_t gpa);       /* match guest writes to gpa; 1 = armed, 0 = not (exits as before) */
    void (*disarm)(int slot, uint64_t gpa);
    int  (*pending)(int slot);                 /* 1 = signalled since asked last (and now cleared) */
    void (*wake)(void);                        /* make the thread look at doorbell_run() again */
} DoorbellPlat;

/* platform, before the devices register: NULL (the default) = no doorbells */
void doorbell_platform(const DoorbellPlat *p);
/* device, at start-up: a slot whose fn(ctx, arg) runs on a notification; -1 = none */
int  doorbell_add(void (*fn)(void *ctx, int arg), void *ctx, int arg);
/* device, lock held: the register is now at gpa (0: nowhere, e.g. the BAR is off) */
void doorbell_move(int slot, uint64_t gpa);
int  doorbell_count(void);
/* platform: the VM exists (again): arm what is placed; it is about to go: disarm all */
void doorbell_vm_ready(void);
void doorbell_vm_gone(void);
/* platform's thread, no lock held: slot was signalled; then doorbell_run() */
void doorbell_signal(int slot);
void doorbell_run(int slept);                  /* takes the device lock; slept: the thread had been asleep (stat) */
/* snapshot save: on = 1 runs what is signalled and holds the rest; 0 lets it run */
void doorbell_hold(int on);
void doorbell_after_load(void);                /* a snapshot was loaded: every armed slot runs once */
void doorbell_poll(void);                      /* machine_poll(): what doorbell_after_load() asked; dbcount lines */
/* device, lock held: a notify for slot came as an ordinary (exiting) register write */
void doorbell_trapped(int slot);
/* lock held: slot's notifies so far as doorbells and as exits (stat, tests) */
void doorbell_counts(int slot, uint64_t *db, uint64_t *trap);
/* lock held: the control port's `stat` lines, each ending in a newline */
void doorbell_stat(char *b, size_t n);
/* platform, at start: whether it has doorbells and what they are (for the log) */
void doorbell_platform_note(const char *what);
/* platform's thread: how long to keep looking for notifications before sleeping (0: not) */
uint64_t doorbell_spin_ns(void);
#define DOORBELL_SPIN_NS 50000u   /* 50 us; VSLOP_DEBUG=dbnospin: 0 */
/* platform, when its thread cannot go on: every slot disarmed and run once
 * (nothing signalled is lost), no doorbells from now on */
void doorbell_shutdown(void);
#endif
