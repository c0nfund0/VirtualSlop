// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * virgl_scene.h - one small 3D scene as a virgl command stream (the words
 * Mesa's virgl driver sends; virglrenderer's virgl_protocol.h written
 * out), for the 3D snapshot tests: tests/test_gpu3d_snap.c on the host,
 * tests/gpu3d_guest.c inside a Linux guest.
 *
 * vs_state(): in sub-context 1 (made here, as Mesa makes one per GL
 * context) a TGSI shader pair, vertex elements, the vertex buffer's
 * contents and binding, a 4x4 texture's contents, a sampler view and
 * sampler state, blend, depth and rasterizer states, a surface on the
 * render target, the framebuffer and the viewport. vs_constant(): the
 * fragment shader's colour factor. vs_clear_draw(): a clear and a
 * textured quad over the left three quarters - no state with it.
 * Object handles 1-9; the caller's resources RT, VB, TEX.
 */
#ifndef VSLOP_TESTS_VIRGL_SCENE_H
#define VSLOP_TESTS_VIRGL_SCENE_H
#include <stdint.h>
#include <string.h>

#define VH(cmd, obj, len) ((uint32_t)(cmd) | (uint32_t)(obj) << 8 | (uint32_t)(len) << 16)
#define VS_MAX 4096u
typedef struct { uint32_t w[VS_MAX], n; } VScene;
static void vs_put(VScene *s, uint32_t w) { if (s->n < VS_MAX) s->w[s->n++] = w; }
static uint32_t vs_f(float f) { uint32_t v; memcpy(&v, &f, 4); return v; }
static void vs_shader(VScene *s, uint32_t handle, uint32_t type, const char *text)
{
    uint32_t len = (uint32_t)strlen(text) + 1, words = (len + 3) / 4;
    vs_put(s, VH(1, 4, 5 + words)); vs_put(s, handle); vs_put(s, type); vs_put(s, len); vs_put(s, 300); vs_put(s, 0);
    if (s->n + words > VS_MAX) return;
    memset(s->w + s->n, 0, words * 4);
    memcpy(s->w + s->n, text, len - 1);
    s->n += words;
}
static void vs_sub(VScene *s) { vs_put(s, VH(28, 0, 1)); vs_put(s, 1); }   /* SET_SUB_CTX 1 */
static void vs_state(VScene *s, uint32_t rt, uint32_t vb, uint32_t tex, uint32_t w, uint32_t h)
{
    vs_put(s, VH(29, 0, 1)); vs_put(s, 1);                       /* CREATE_SUB_CTX 1 */
    vs_sub(s);
    static const float v[4][8] = {
        { -1, -1, 0, 1, 0, 0, 0, 1 }, { 0.5f, -1, 0, 1, 1, 0, 0, 1 },
        { -1, 1, 0, 1, 0, 1, 0, 1 }, { 0.5f, 1, 0, 1, 1, 1, 0, 1 } };
    static const uint32_t inl[11] = { 0, 0, 0, 0, 0, 0, 0, 0, 128, 1, 1 };   /* RESOURCE_INLINE_WRITE: 128 bytes */
    vs_put(s, VH(9, 0, 11 + 32)); vs_put(s, vb);
    for (int i = 1; i < 11; i++) vs_put(s, inl[i]);
    for (int i = 0; i < 4; i++) for (int k = 0; k < 8; k++) vs_put(s, vs_f(v[i][k]));
    vs_put(s, VH(9, 0, 11 + 16)); vs_put(s, tex); vs_put(s, 0); vs_put(s, 0); vs_put(s, 16); vs_put(s, 64);
    vs_put(s, 0); vs_put(s, 0); vs_put(s, 0); vs_put(s, 4); vs_put(s, 4); vs_put(s, 1);
    for (uint32_t i = 0; i < 16; i++) vs_put(s, 0xFF000000u | (i * 16u) << 16 | (255u - i * 16u) << 8 | (i & 3) * 80u);
    vs_shader(s, 1, 0, "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n"
                       "  0: MOV OUT[0], IN[0]\n  1: MOV OUT[1], IN[1]\n  2: END\n");
    vs_shader(s, 2, 1, "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\n"
                       "DCL CONST[0][0]\nDCL TEMP[0]\n  0: TEX TEMP[0], IN[0], SAMP[0], 2D\n  1: MUL OUT[0], TEMP[0], CONST[0][0]\n  2: END\n");
    vs_put(s, VH(31, 0, 2)); vs_put(s, 1); vs_put(s, 0);       /* BIND_SHADER vertex, fragment */
    vs_put(s, VH(31, 0, 2)); vs_put(s, 2); vs_put(s, 1);
    vs_put(s, VH(1, 5, 9)); vs_put(s, 3);                       /* vertex elements: position, coordinate */
    vs_put(s, 0); vs_put(s, 0); vs_put(s, 0); vs_put(s, 31); vs_put(s, 16); vs_put(s, 0); vs_put(s, 0); vs_put(s, 31);
    vs_put(s, VH(2, 5, 1)); vs_put(s, 3);
    vs_put(s, VH(6, 0, 3)); vs_put(s, 32); vs_put(s, 0); vs_put(s, vb);   /* SET_VERTEX_BUFFERS */
    vs_put(s, VH(1, 8, 5)); vs_put(s, 4); vs_put(s, rt); vs_put(s, 2); vs_put(s, 0); vs_put(s, 0);   /* a surface */
    vs_put(s, VH(5, 0, 3)); vs_put(s, 1); vs_put(s, 0); vs_put(s, 4);    /* SET_FRAMEBUFFER_STATE */
    vs_put(s, VH(1, 6, 6)); vs_put(s, 5); vs_put(s, tex); vs_put(s, 67); vs_put(s, 0); vs_put(s, 0);
    vs_put(s, 0 | 1 << 3 | 2 << 6 | 3 << 9);                    /* a sampler view */
    vs_put(s, VH(10, 0, 3)); vs_put(s, 1); vs_put(s, 0); vs_put(s, 5);    /* SET_SAMPLER_VIEWS fragment 0 */
    vs_put(s, VH(1, 7, 9)); vs_put(s, 6); vs_put(s, 2 | 2 << 3 | 2 << 6 | 2u << 11);
    for (int i = 0; i < 7; i++) vs_put(s, 0);
    vs_put(s, VH(18, 0, 3)); vs_put(s, 1); vs_put(s, 0); vs_put(s, 6);    /* BIND_SAMPLER_STATES */
    vs_put(s, VH(1, 1, 11)); vs_put(s, 7); vs_put(s, 0); vs_put(s, 0); vs_put(s, 0xFu << 27);
    for (int i = 1; i < 8; i++) vs_put(s, 0);                   /* blend: colour writes on */
    vs_put(s, VH(2, 1, 1)); vs_put(s, 7);
    vs_put(s, VH(1, 3, 5)); vs_put(s, 8); vs_put(s, 0); vs_put(s, 0); vs_put(s, 0); vs_put(s, 0);   /* depth-stencil-alpha off */
    vs_put(s, VH(2, 3, 1)); vs_put(s, 8);
    vs_put(s, VH(1, 2, 9)); vs_put(s, 9); vs_put(s, 1u << 1 | 1u << 29); vs_put(s, vs_f(1)); vs_put(s, 0); vs_put(s, 0);
    vs_put(s, vs_f(1)); vs_put(s, 0); vs_put(s, 0); vs_put(s, 0);
    vs_put(s, VH(2, 2, 1)); vs_put(s, 9);
    vs_put(s, VH(4, 0, 7)); vs_put(s, 0);                       /* the viewport */
    vs_put(s, vs_f((float)w / 2)); vs_put(s, vs_f((float)h / 2)); vs_put(s, vs_f(0.5f));
    vs_put(s, vs_f((float)w / 2)); vs_put(s, vs_f((float)h / 2)); vs_put(s, vs_f(0.5f));
}
static void vs_constant(VScene *s, float r, float g)
{
    vs_put(s, VH(12, 0, 6)); vs_put(s, 1); vs_put(s, 0); vs_put(s, vs_f(r)); vs_put(s, vs_f(g)); vs_put(s, vs_f(1)); vs_put(s, vs_f(1));
}
static void vs_clear(VScene *s, float r, float b)
{
    vs_put(s, VH(7, 0, 8)); vs_put(s, 4); vs_put(s, vs_f(r)); vs_put(s, 0); vs_put(s, vs_f(b)); vs_put(s, vs_f(1));
    vs_put(s, 0); vs_put(s, 0); vs_put(s, 0);
}
static void vs_clear_draw(VScene *s, float blue)
{
    vs_clear(s, 0, blue);
    vs_put(s, VH(8, 0, 12)); vs_put(s, 0); vs_put(s, 4); vs_put(s, 5); vs_put(s, 0); vs_put(s, 1);
    for (int i = 0; i < 5; i++) vs_put(s, 0);
    vs_put(s, 3); vs_put(s, 0);
}
#endif
