/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_icons.c - the Linux manager's icons (see manager_gtk.h): the
 * shapes of the Windows manager's ui_shape() (src/manager_ui_win.h), the
 * same 24-unit space, layers and colours, drawn with cairo, so they are
 * sharp at every scale. On a dark theme the slate lines are drawn light.
 */
#include "manager_gtk.h"
#include <math.h>

typedef struct { double r, g, b; } Rgb;
static const Rgb C_BLUE = { 0x2F / 255., 0x6F / 255., 0xDE / 255. }, C_GREEN = { 0x22 / 255., 0xA3 / 255., 0x5A / 255. },
    C_RED = { 0xD9 / 255., 0x44 / 255., 0x3B / 255. }, C_AMBER = { 0xE0 / 255., 0x9A / 255., 0x1E / 255. },
    C_SLATE = { 0x4E / 255., 0x5A / 255., 0x6B / 255. }, C_SLATE_DARK = { 0xBC / 255., 0xC5 / 255., 0xD1 / 255. },
    C_GRAY = { 0x9A / 255., 0xA3 / 255., 0xAE / 255. }, C_TEAL = { 0x13 / 255., 0x9C / 255., 0x9C / 255. },
    C_VIOLET = { 0x7B / 255., 0x4F / 255., 0xD6 / 255. }, C_WHITE = { 1, 1, 1 }, C_OFF = { 0xA8 / 255., 0xAE / 255., 0xB6 / 255. };

typedef struct { cairo_t *cr; int off, dark; } Pen;
static void col(Pen *p, Rgb c)
{
    if (p->off) c = C_OFF;
    else if (p->dark && c.r == C_SLATE.r && c.g == C_SLATE.g) c = C_SLATE_DARK;
    cairo_set_source_rgb(p->cr, c.r, c.g, c.b);
}
static void line(Pen *p, double w, double x0, double y0, double x1, double y1)
{
    cairo_set_line_width(p->cr, w);
    cairo_move_to(p->cr, x0, y0); cairo_line_to(p->cr, x1, y1);
    cairo_stroke(p->cr);
}
static void paint(Pen *p, double w, int fill)
{
    if (fill == 2) { cairo_set_operator(p->cr, CAIRO_OPERATOR_CLEAR); cairo_fill(p->cr); cairo_set_operator(p->cr, CAIRO_OPERATOR_OVER); return; }
    cairo_set_line_width(p->cr, w);
    if (fill && w > 0) cairo_fill_preserve(p->cr);
    else if (fill) cairo_fill(p->cr);
    if (w > 0) cairo_stroke(p->cr);
}
static void poly(Pen *p, double w, const double *xy, int n, int fill, int closed)
{
    for (int i = 0; i < n; i++) cairo_line_to(p->cr, xy[2 * i], xy[2 * i + 1]);
    if (closed || fill) cairo_close_path(p->cr);
    paint(p, w, fill);
}
static void rrect(Pen *p, double w, double x0, double y0, double x1, double y1, double r, int fill)
{
    cairo_new_sub_path(p->cr);
    cairo_arc(p->cr, x1 - r, y0 + r, r, -G_PI / 2, 0);
    cairo_arc(p->cr, x1 - r, y1 - r, r, 0, G_PI / 2);
    cairo_arc(p->cr, x0 + r, y1 - r, r, G_PI / 2, G_PI);
    cairo_arc(p->cr, x0 + r, y0 + r, r, G_PI, 1.5 * G_PI);
    cairo_close_path(p->cr);
    paint(p, w, fill);
}
static void circle(Pen *p, double w, double cx, double cy, double r, int fill)
{
    cairo_new_sub_path(p->cr);
    cairo_arc(p->cr, cx, cy, r, 0, 2 * G_PI);
    paint(p, w, fill);
}
/* counter-clockwise from a0 to a1 degrees, 0 = east (as GDI's Arc) */
static void arc(Pen *p, double w, double cx, double cy, double r, double a0, double a1)
{
    cairo_new_sub_path(p->cr);
    cairo_arc_negative(p->cr, cx, cy, r, -a0 * G_PI / 180, -a1 * G_PI / 180);
    paint(p, w, 0);
}
static void gear(Pen *p, double cx, double cy, double ro, double ri, double hole)
{
    double xy[48];
    for (int i = 0; i < 24; i++) {   /* 8 teeth: outer, outer, inner */
        double a = (i / 24.0) * 2 * G_PI + G_PI / 24, r = (i % 3) == 2 ? ri : ro;
        xy[2 * i] = cx + r * cos(a); xy[2 * i + 1] = cy + r * sin(a);
    }
    poly(p, 0, xy, 24, 1, 1);
    circle(p, 0, cx, cy, ri - 0.3, 1);
    circle(p, 0, cx, cy, hole, 2);
}
#define P(...) ((const double[]){ __VA_ARGS__ })

static void shape(Pen *p, int ic)
{
    switch (ic) {
    case IC_NEW:
        col(p, C_BLUE); rrect(p, 2, 3.5, 3.5, 20.5, 20.5, 4, 0);
        col(p, C_GREEN); line(p, 2.6, 12, 7.5, 12, 16.5); line(p, 2.6, 7.5, 12, 16.5, 12);
        break;
    case IC_IMPORT:
        col(p, C_SLATE); poly(p, 2, P(3, 13, 3, 20.5, 21, 20.5, 21, 13), 4, 0, 0);
        col(p, C_BLUE); line(p, 2.4, 12, 3, 12, 12); poly(p, 1, P(7, 10, 17, 10, 12, 16), 3, 1, 1);
        break;
    case IC_SHOT:
        col(p, C_SLATE); poly(p, 1.8, P(2.5, 7.5, 7.5, 7.5, 9.5, 4.5, 14.5, 4.5, 16.5, 7.5, 21.5, 7.5, 21.5, 19.5, 2.5, 19.5), 8, 0, 1);
        col(p, C_TEAL); circle(p, 0, 12, 13, 3.6, 1);
        break;
    case IC_REC:
        col(p, C_RED); circle(p, 1.8, 12, 12, 9, 0); circle(p, 0, 12, 12, 5.2, 1);
        break;
    case IC_RECSTOP:
        col(p, C_RED); circle(p, 1.8, 12, 12, 9, 0); rrect(p, 0, 8, 8, 16, 16, 1.2, 1);
        break;
    case IC_SNAP:
        col(p, C_SLATE); rrect(p, 1.8, 5.5, 3, 20.5, 8.5, 2, 0); rrect(p, 1.8, 4.5, 9.5, 19.5, 15, 2, 0);
        col(p, C_VIOLET); rrect(p, 0, 3, 16, 18.5, 22, 2, 1);
        cairo_set_source_rgb(p->cr, 1, 1, 1); circle(p, 0, 15.3, 19, 1.3, 1);
        break;
    case IC_CAPTS:
        col(p, C_SLATE); poly(p, 1.8, P(6, 2.5, 21.5, 2.5, 21.5, 14.5), 3, 0, 0); rrect(p, 1.8, 2.5, 6.5, 18, 21.5, 1.5, 0);
        col(p, C_TEAL); poly(p, 0, P(4.5, 19.5, 9.5, 13, 12.5, 16.5, 14, 15, 16, 19.5), 5, 1, 1);
        col(p, C_AMBER); circle(p, 0, 13.5, 10.5, 1.8, 1);
        break;
    case IC_SETTINGS:
        col(p, C_SLATE); gear(p, 12, 12, 10, 7.2, 3.2);
        break;
    case IC_START:
        col(p, C_GREEN); poly(p, 2, P(7, 4.5, 19.5, 12, 7, 19.5), 3, 1, 1);
        break;
    case IC_SHUTDOWN:
        col(p, C_AMBER); arc(p, 2.4, 12, 13, 7.8, 125, 55 + 360); line(p, 2.4, 12, 3, 12, 11.5);
        break;
    case IC_STOP:
        col(p, C_RED); rrect(p, 0, 5, 5, 19, 19, 3, 1);
        break;
    case IC_PAUSE:
        col(p, C_AMBER); rrect(p, 0, 6, 5, 10.5, 19, 1.5, 1); rrect(p, 0, 13.5, 5, 18, 19, 1.5, 1);
        break;
    case IC_RESET:
        col(p, C_BLUE); arc(p, 2.4, 12, 12.5, 7.5, 70, 10 + 360); poly(p, 1, P(9.5, 1.8, 15.5, 5.2, 9.8, 8.6), 3, 1, 1);
        break;
    case IC_CAT_DISPLAY:
        col(p, C_SLATE); rrect(p, 2, 2.5, 4, 21.5, 17, 2, 0); line(p, 2, 8.5, 21, 15.5, 21); line(p, 2, 12, 17, 12, 21);
        col(p, C_TEAL); rrect(p, 0, 5.5, 7, 18.5, 14, 1, 1);
        break;
    case IC_LOG: case IC_CAT_GENERAL:
        col(p, C_SLATE); poly(p, 1.8, P(5, 2.5, 14.5, 2.5, 19, 7, 19, 21.5, 5, 21.5), 5, 0, 1);
        col(p, C_BLUE); line(p, 1.6, 8.5, 10.5, 15.5, 10.5); line(p, 1.6, 8.5, 14, 15.5, 14); line(p, 1.6, 8.5, 17.5, 13, 17.5);
        break;
    case IC_FOLDER: case IC_CAT_SHARE:
        col(p, C_AMBER); poly(p, 1, P(2, 5.5, 9, 5.5, 11, 7.5, 22, 7.5, 22, 20, 2, 20), 6, 1, 1);
        cairo_set_source_rgb(p->cr, 1, 1, 1); line(p, 1.2, 2.5, 10, 21.5, 10);
        break;
    case IC_DELETE:
        col(p, C_RED); line(p, 2, 4, 6, 20, 6); poly(p, 1.8, P(9, 6, 9, 3, 15, 3, 15, 6), 4, 0, 0);
        poly(p, 1.8, P(6, 8, 18, 8, 17, 21, 7, 21), 4, 0, 1); line(p, 1.6, 10, 11, 10, 18); line(p, 1.6, 14, 11, 14, 18);
        break;
    case IC_PREFS:
        col(p, C_SLATE); line(p, 1.6, 3, 6, 21, 6); line(p, 1.6, 3, 12, 21, 12); line(p, 1.6, 3, 18, 21, 18);
        col(p, C_BLUE); circle(p, 0, 8, 6, 2.6, 1); circle(p, 0, 15, 12, 2.6, 1); circle(p, 0, 10, 18, 2.6, 1);
        break;
    /* guest types: a coloured tile (the same on a dark theme) with a white sign */
    case IC_OS_WIN: case IC_OS_LINUX: case IC_OS_OTHER: case IC_OS_SECURE: case IC_OS_ERROR: {
        Rgb t = ic == IC_OS_WIN ? C_BLUE : ic == IC_OS_LINUX ? C_AMBER : ic == IC_OS_SECURE ? C_GREEN : ic == IC_OS_ERROR ? C_RED : C_SLATE;
        cairo_set_source_rgb(p->cr, t.r, t.g, t.b); rrect(p, 0, 1, 1, 23, 23, 5, 1);
        cairo_set_source_rgb(p->cr, C_WHITE.r, C_WHITE.g, C_WHITE.b);
        if (ic == IC_OS_WIN) { rrect(p, 1.6, 5.5, 6.5, 18.5, 17.5, 1, 0); rrect(p, 0, 5.5, 6.5, 18.5, 9.5, 1, 1); }
        else if (ic == IC_OS_LINUX) { poly(p, 2.2, P(6.5, 7.5, 11, 12, 6.5, 16.5), 3, 0, 0); line(p, 2.2, 12.5, 16.5, 17.5, 16.5); }
        else if (ic == IC_OS_SECURE) { poly(p, 1.8, P(12, 4.5, 18, 7, 17.2, 14, 12, 19.5, 6.8, 14, 6, 7), 6, 0, 1); poly(p, 1.8, P(9.2, 12, 11.4, 14.3, 15, 9.8), 3, 0, 0); }
        else if (ic == IC_OS_ERROR) { line(p, 2.6, 12, 6, 12, 13); circle(p, 0, 12, 17.3, 1.6, 1); }
        else { poly(p, 1.6, P(6, 6, 15.5, 6, 18, 8.5, 18, 18, 6, 18), 5, 0, 1); rrect(p, 0, 9, 6, 15, 10, 0.5, 1); rrect(p, 1.4, 8.5, 13, 15.5, 18, 0.5, 0); }
        break; }
    case IC_DOT_RUN: case IC_DOT_STOP: case IC_DOT_BUSY: case IC_DOT_ERR:
        col(p, ic == IC_DOT_RUN ? C_GREEN : ic == IC_DOT_STOP ? C_GRAY : ic == IC_DOT_BUSY ? C_AMBER : C_RED); circle(p, 0, 12, 12, 5.5, 1);
        break;
    case IC_CAT_SYSTEM:
        col(p, C_SLATE); rrect(p, 1.8, 6, 6, 18, 18, 2, 0);
        for (int i = 0; i < 3; i++) { double q = 9 + 3 * i; line(p, 1.4, q, 2.5, q, 5.5); line(p, 1.4, q, 18.5, q, 21.5); line(p, 1.4, 2.5, q, 5.5, q); line(p, 1.4, 18.5, q, 21.5, q); }
        col(p, C_BLUE); rrect(p, 0, 9, 9, 15, 15, 1, 1);
        break;
    case IC_CAT_STORAGE:
        col(p, C_SLATE); rrect(p, 1.8, 3, 5, 21, 19, 2.5, 0); line(p, 1.6, 3.5, 13, 20.5, 13);
        col(p, C_GREEN); circle(p, 0, 17, 16, 1.4, 1);
        break;
    case IC_CAT_NETWORK:
        col(p, C_SLATE); line(p, 1.6, 12, 8, 12, 16); line(p, 1.6, 5, 16, 19, 16); line(p, 1.6, 5, 16, 5, 18); line(p, 1.6, 19, 16, 19, 18);
        col(p, C_BLUE); rrect(p, 0, 8.5, 2.5, 15.5, 8.5, 1.2, 1); rrect(p, 0, 2, 17.5, 8, 22, 1, 1); rrect(p, 0, 16, 17.5, 22, 22, 1, 1);
        break;
    case IC_CAT_SOUND:
        col(p, C_SLATE); poly(p, 1, P(3, 9, 7, 9, 12, 4.5, 12, 19.5, 7, 15, 3, 15), 6, 1, 1);
        col(p, C_BLUE); arc(p, 1.8, 12, 12, 4.5, -45, 45); arc(p, 1.8, 12, 12, 8.5, -50, 50);
        break;
    case IC_CAT_SECURITY:
        col(p, C_GREEN); poly(p, 1, P(12, 2.5, 20, 5.5, 19, 13.5, 12, 21.5, 5, 13.5, 4, 5.5), 6, 1, 1);
        cairo_set_source_rgb(p->cr, 1, 1, 1); poly(p, 2, P(8.5, 12, 11, 14.5, 15.5, 9), 3, 0, 0);
        break;
    case IC_CAT_USB:
        col(p, C_SLATE); line(p, 2, 12, 4.5, 12, 18.5); circle(p, 0, 12, 19.5, 2.4, 1);
        poly(p, 2, P(12, 14, 7, 11, 7, 8.5), 3, 0, 0); poly(p, 2, P(12, 12, 17, 9, 17, 7), 3, 0, 0);
        col(p, C_BLUE); poly(p, 1, P(12, 1.5, 9.5, 5, 14.5, 5), 3, 1, 1); rrect(p, 0, 5.3, 5.5, 8.7, 8.9, 0.6, 1); circle(p, 0, 17, 6.2, 1.9, 1);
        break;
    case IC_CAT_REMOTE:
        col(p, C_SLATE); rrect(p, 2, 2.5, 4, 21.5, 17, 2, 0); line(p, 2, 8.5, 21, 15.5, 21); line(p, 2, 12, 17, 12, 21);
        col(p, C_VIOLET); poly(p, 2, P(8, 13.5, 15.5, 7.5), 2, 0, 0); poly(p, 1, P(11, 7, 16.5, 6.5, 16, 12), 3, 1, 1);
        break;
    }
}
void gm_icon_draw(cairo_t *cr, int icon, double px, int disabled, int dark)
{
    Pen p = { cr, disabled, dark };
    cairo_save(cr);
    cairo_push_group(cr);   /* the gear's hole is cut out of the icon, not of what is behind it */
    cairo_scale(cr, px / 24, px / 24);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    shape(&p, icon);
    cairo_pop_group_to_source(cr);
    cairo_paint_with_alpha(cr, disabled ? 0.55 : 1);
    cairo_restore(cr);
}
cairo_surface_t *gm_icon_surface(int icon, int px, int scale, int dark)
{
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px * scale, px * scale);
    cairo_surface_set_device_scale(s, scale, scale);
    cairo_t *cr = cairo_create(s);
    gm_icon_draw(cr, icon, px, 0, dark);
    cairo_destroy(cr);
    return s;
}
int gm_dark(void)
{
    GdkRGBA c;
    if (!gm_main) return 0;
    gtk_style_context_get_color(gtk_widget_get_style_context(gm_main), GTK_STATE_FLAG_NORMAL, &c);
    return 0.299 * c.red + 0.587 * c.green + 0.114 * c.blue > 0.5;
}
static gboolean icon_draw(GtkWidget *w, cairo_t *cr, gpointer u)
{
    int px = GPOINTER_TO_INT(u), aw = gtk_widget_get_allocated_width(w), ah = gtk_widget_get_allocated_height(w);
    cairo_translate(cr, (aw - px) / 2, (ah - px) / 2);
    gm_icon_draw(cr, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "icon")), px, !gtk_widget_is_sensitive(w), gm_dark());
    return FALSE;
}
GtkWidget *gm_icon_new(int icon, int px)
{
    GtkWidget *w = gtk_drawing_area_new();
    gtk_widget_set_size_request(w, px, px);
    g_object_set_data(G_OBJECT(w), "icon", GINT_TO_POINTER(icon));
    g_signal_connect(w, "draw", G_CALLBACK(icon_draw), GINT_TO_POINTER(px));
    gtk_widget_show(w);
    return w;
}
void gm_icon_set(GtkWidget *w, int icon)
{
    g_object_set_data(G_OBJECT(w), "icon", GINT_TO_POINTER(icon));
    gtk_widget_queue_draw(w);
}
/* the guest's tile: vm.cfg's icon, else its type */
int gm_os_icon(const GmVm *v)
{
    if (!v->ok) return IC_OS_ERROR;
    const char *ic = v->vm.icon[0] ? v->vm.icon : v->vm.os;
    if (!strncmp(ic, "windows", 7)) return IC_OS_WIN;
    if (!strcmp(ic, "linux-secure")) return IC_OS_SECURE;
    if (!strncmp(ic, "linux", 5)) return IC_OS_LINUX;
    return IC_OS_OTHER;
}

/* the program's icon, put into it by the assembler */
__asm__(".section .rodata\n.balign 16\nvslop_ico_start: .incbin \"src/vslop.ico\"\nvslop_ico_end: .byte 0\n.previous\n");
extern const guint8 vslop_ico_start[] __attribute__((visibility("hidden"))), vslop_ico_end[] __attribute__((visibility("hidden")));
void gm_app_icon(void)
{
    GdkPixbufLoader *l = gdk_pixbuf_loader_new();
    int ok = gdk_pixbuf_loader_write(l, vslop_ico_start, (gsize)(vslop_ico_end - vslop_ico_start), NULL);
    ok = gdk_pixbuf_loader_close(l, NULL) && ok;
    if (ok && gdk_pixbuf_loader_get_pixbuf(l)) gtk_window_set_default_icon(gdk_pixbuf_loader_get_pixbuf(l));
    g_object_unref(l);
}
