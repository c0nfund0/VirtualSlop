/* SPDX-License-Identifier: GPL-3.0-or-later */
/* manager_gtk_set.c - the Linux manager's Settings (see manager_gtk.h) */
#include "manager_gtk.h"
void gm_do_settings(const GmVm *v)
{
    gm_say(GTK_WINDOW(gm_main), GTK_MESSAGE_INFO, "This early version has no Settings window yet.\n\nChange vm.cfg in %s, or use \"vslop set\".", v->dir);
}
