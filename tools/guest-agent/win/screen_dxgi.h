/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * screen_dxgi.h - one desktop duplication of the primary output, with its
 * own D3D11 device (screen_dxgi.c). Used by one thread at a time; only the
 * pixels dxs_map() gives may be read by another thread until dxs_unmap().
 * tests/stub_screen_dxgi.c stands in for it under Wine, which has no
 * desktop duplication.
 */
#ifndef VSLOP_SCREEN_DXGI_H
#define VSLOP_SCREEN_DXGI_H
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include "core/fastview_proto.h"

#define DXS_STAGING 3 /* textures the CPU can read */

struct dxs;
struct dxs_info {
    wchar_t name[32]; /* the output's GDI name (\\.\DISPLAYn) */
    int x, y, w, h;   /* desktop coordinates */
    int how;          /* 1 DuplicateOutput1, 0 DuplicateOutput */
};
struct dxs_frame {
    int image;          /* the picture changed: rects say where (nr 0: anywhere) */
    uint64_t present_t; /* QPC of the last present in it */
    uint32_t acc;       /* presents since the last frame taken */
    const RECT *rects;  /* valid until the next dxs_acquire() */
    int nr;
    int pointer;        /* ptr is new */
    struct fv_pointer ptr;
    size_t shape_n;     /* bytes in shape_px, 0 = the same shape */
    struct fv_shape shape;
    const unsigned char *shape_px;
};

/* NULL: failed, *err says how (an HRESULT). how: which call to try first. */
struct dxs *dxs_open(int how, struct dxs_info *info, long *err);
/* after a loss: a new duplication with the same device and output, which
 * takes far less time than dxs_open(). Nothing may be mapped. 0: failed */
int dxs_again(struct dxs *d, int how, struct dxs_info *info, long *err);
void dxs_close(struct dxs *d);
/* 1 a frame, 0 none in ms, -1 lost (*err). Lets go of the frame before. */
int dxs_acquire(struct dxs *d, unsigned ms, struct dxs_frame *f, long *err);
/* starts the copy of the acquired frame into staging texture k; 0 failed */
int dxs_copy(struct dxs *d, int k);
/* 1 readable now, 0 the GPU is still copying (only with wait 0), -1 failed.
 * *rgba: the bytes are R,G,B,x instead of B,G,R,x */
int dxs_map(struct dxs *d, int k, int wait, const unsigned char **px, size_t *pitch, int *rgba);
void dxs_unmap(struct dxs *d, int k);

#endif
