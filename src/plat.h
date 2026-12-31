/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * plat.h - the few types and primitives the portable machine (vslop_core.h
 * and every device module) needs from the platform, without including any
 * operating-system or hypervisor header:
 *   LOCK() / UNLOCK()      the one device lock (plat_lock()/plat_unlock(),
 *                          defined by the platform file: vslop.c, vslop_kvm.c);
 *                          plat_lock_depth counts this thread's holds
 *   atom_t, ATOM_XCHG(p,v) integer type + atomic exchange for cross-thread flags
 *   ATOM_LOAD(p)           atomic read of an atom_t (acquire: what the writer
 *                          stored before its ATOM_XCHG is visible after it)
 *   ATOM_ADD(p,v)          atomic add to an atom_t (a counter several threads
 *                          change); the value before
 *   SegReg                 segment register type with .Selector and .Base
 *   HostFile               host file handle type
 *
 * Tests define plat_lock()/plat_unlock() themselves (tests/control_stub.h).
 */
#ifndef VSLOP_PLAT_H
#define VSLOP_PLAT_H
#include <stdint.h>

void plat_lock(void);     /* recursive: machine_reset() and kbd_push() take it again */
void plat_unlock(void);
/* How many times this thread holds the lock through LOCK() (review D26:
 * code that lets go of it for a while must hold it exactly once). */
#if defined(_MSC_VER)
#define PLAT_TLS __declspec(thread)
#else
#define PLAT_TLS __thread
#endif
extern PLAT_TLS int plat_lock_depth;
#define LOCK()   (plat_lock(), (void)plat_lock_depth++)
#define UNLOCK() ((void)plat_lock_depth--, plat_unlock())

#ifdef _WIN32
/* Windows (WHP). LONG is a 32-bit long on Windows; HANDLE is void *. */
typedef long atom_t;
#ifdef _MSC_VER
#include <intrin.h>
#define ATOM_XCHG(p, v) _InterlockedExchange((volatile long *)(p), (long)(v))
#define ATOM_LOAD(p)    _InterlockedOr((volatile long *)(p), 0)
#define ATOM_ADD(p, v)  _InterlockedExchangeAdd((volatile long *)(p), (long)(v))
#else
#define ATOM_XCHG(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define ATOM_LOAD(p)    __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define ATOM_ADD(p, v)  __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#endif
/* The same layout as WHP's WHV_X64_SEGMENT_REGISTER (Base, Limit, Selector,
 * Attributes; 16 bytes): vslop.c copies whole registers in and out and
 * checks the layout at compile time, so the hidden parts (limit,
 * attributes) are kept as before. */
typedef struct { uint64_t Base; uint32_t Limit; uint16_t Selector; uint16_t Attributes; } SegReg;
typedef void *HostFile;
#else
/* Linux (KVM) */
typedef int atom_t;
#define ATOM_XCHG(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define ATOM_LOAD(p)    __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define ATOM_ADD(p, v)  __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
typedef struct { uint16_t Selector; uint64_t Base; } SegReg;
typedef int HostFile;
#endif

#endif /* VSLOP_PLAT_H */
