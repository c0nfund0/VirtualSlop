/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * disk_vbox.h - what disk_vdi.h needs from a VirtualBox machine file (.vbox):
 * the VM's disk images and how they nest, its snapshots, and which disk
 * image each snapshot and the current state use. Included by disk_vdi.h.
 *
 * A .vbox file is XML. The parts read here (VirtualBox 4.0 and later):
 *
 *   <VirtualBox ...>
 *     <Machine uuid=... name=... currentSnapshot=...>
 *       <MediaRegistry><HardDisks>
 *         <HardDisk uuid="{..}" location="MyVM.vdi" format="VDI">
 *           <HardDisk uuid="{..}" location="Snapshots/{..}.vdi" format="VDI"/>
 *         </HardDisk>                      (a child image nests in its parent)
 *       </HardDisks></MediaRegistry>
 *       <Snapshot uuid="{..}" name="Snapshot 1"> ... <StorageControllers>
 *           <AttachedDevice type="HardDisk" ...><Image uuid="{..}"/></AttachedDevice>
 *         ... <Snapshots><Snapshot ...>...</Snapshot></Snapshots>
 *       </Snapshot>
 *       <StorageControllers> ... <AttachedDevice type="HardDisk"><Image uuid=../>
 *     </Machine>
 *
 * An <AttachedDevice type="HardDisk"> belongs to the innermost <Snapshot>
 * around it, or to the current state when there is none. Locations are
 * relative to the .vbox file's folder unless absolute.
 *
 * The file is untrusted input (a VM folder may come from anywhere): its size,
 * nesting depth, number of items and attribute lengths are bounded, every
 * index is checked against the text's length, and anything malformed is
 * refused rather than guessed at. Only plain XML is understood: elements,
 * attributes, the five named entities and numeric character references,
 * comments, processing instructions, CDATA; no DTDs.
 */
#ifndef VSLOP_DISK_DISK_VBOX_H
#define VSLOP_DISK_DISK_VBOX_H
#include "core/base.h"

#define VB_MAX_ITEMS 4096

typedef struct { uint8_t uuid[16]; char *loc, *fmt; int parent; } VbDisk;   /* parent: index, -1 = a base */
typedef struct { uint8_t uuid[16]; char *name; int parent; } VbSnap;
typedef struct { uint8_t uuid[16]; int snap; } VbAtt;                       /* snap -1 = the current state */
typedef struct { VbDisk *disk; VbSnap *snap; VbAtt *att; int ndisk, nsnap, natt, machine; } VbMachine;
void vb_free(VbMachine *m);
int vb_uuid(const char *s, uint8_t u[16]);
const char *vb_load_any(const char *path, VbMachine *m, int global);
const char *vb_load(const char *path, VbMachine *m);

#endif /* VSLOP_DISK_DISK_VBOX_H */
