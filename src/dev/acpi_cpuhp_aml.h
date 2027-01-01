/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * acpi_cpuhp_aml.h - the DSDT's part of CPU hot-plug (dev_cpuhp.h), made
 * only with -max-cpus. Included by dev_acpi.c alone, for its AML helpers.
 * As ASL, for a machine of up to 2 CPUs:
 *
 *   Scope (\_SB) {
 *     Device (CPHP) { Name (_HID, EisaId ("PNP0A06")) Name (_UID, "vslop CPU hot-plug") Name (_CRS, IO AD00-AD7F) }
 *     OperationRegion (CPHR, SystemIO, 0xAD00, 0x80)
 *     Field (CPHR, ByteAcc, NoLock, Preserve) { S000, 8, S001, 8 }
 *     ... Offset (0x40), O000, 8, O001, 8
 *     Device (C001) {
 *       Name (_HID, "ACPI0007")  Name (_UID, 1)
 *       Method (_STA) { If (And (S001, 1)) { Return (0x0F) } Return (0) }
 *       Name (_MAT, Buffer () { an enabled local APIC entry })
 *       Method (_EJ0, 1) { Store (8, S001) }                 not for CPU 0
 *       Method (_OST, 3) { And (Arg1, 0xFF, O001) }
 *     } }
 *   Scope (\_GPE) { Method (_E02) {
 *       Store (\_SB.S001, Local0)
 *       If (And (Local0, 2)) { Store (2, \_SB.S001) Notify (\_SB.C001, 1) }
 *       If (And (Local0, 4)) { Store (4, \_SB.S001) Notify (\_SB.C001, 3) }
 *       ... } }
 */
#ifndef VSLOP_DEV_ACPI_CPUHP_AML_H
#define VSLOP_DEV_ACPI_CPUHP_AML_H
#include "dev/dev_cpuhp.h"

enum { AML_SCOPE = 0x10, AML_METHOD = 0x14, AML_LOCAL0 = 0x60, AML_ARG1 = 0x69, AML_STORE = 0x70, AML_AND = 0x7B, AML_NOTIFY = 0x86,
       AML_IF = 0xA0, AML_RETURN = 0xA4 };

static void hp_open(uint8_t op) { aml_open(&op, 1); }
static void hp_seg(char kind, int c)            /* S001, O001, C001 */
{
    char n[8];
    snprintf(n, sizeof n, "%c%03X", kind, (unsigned)c & 0xFFF);
    aml_name(n);
}
static void hp_path(char kind, int c)           /* \_SB.S001 */
{
    static const uint8_t two[2] = { '\\', 0x2E };
    acpi_put(two, 2);
    aml_name("_SB_");
    hp_seg(kind, c);
}
static void hp_method(const char *n, uint8_t args) { hp_open(AML_METHOD); aml_name(n); acpi_put8(args); }

/* In \_SB, before the processors: the ports. */
static void acpi_cpuhp_region(void)
{
    static const uint8_t region[2] = { 0x5B, 0x80 }, field[2] = { 0x5B, 0x81 };
    aml_device("CPHP");
    aml_name_eisa("_HID", "PNP0A06");
    acpi_put8(0x08); aml_name("_UID"); aml_string("vslop CPU hot-plug");
    aml_res_begin("_CRS");
    res_io(CPUHP_IO, CPUHP_IO_LEN);
    aml_res_end();
    aml_close();
    acpi_put(region, 2); aml_name("CPHR"); acpi_put8(1);   /* SystemIO */
    aml_int(CPUHP_IO); aml_int(CPUHP_IO_LEN);
    for (int half = 0; half < 2; half++) {
        aml_open(field, 2); aml_name("CPHR"); acpi_put8(1);   /* ByteAcc, NoLock, Preserve */
        if (half) { acpi_put8(0); acpi_put8(0x40); acpi_put8(0x20); }   /* 40h bytes on: 200h bits, a 2-byte PkgLength */
        for (int c = 0; c < g_ncpu; c++) { hp_seg(half ? 'O' : 'S', c); acpi_put8(8); }
        aml_close();
    }
}
/* In CPU c's Device. */
static void acpi_cpuhp_cpu(int c)
{
    static const uint8_t buf = 0x11;
    const uint8_t apic[] = { 0, 8, (uint8_t)c, (uint8_t)c, 1, 0, 0, 0 };
    hp_method("_STA", 0);
    hp_open(AML_IF); acpi_put8(AML_AND); hp_seg('S', c); aml_int(CPUHP_ON); acpi_put8(0);
    acpi_put8(AML_RETURN); aml_int(0x0F);
    aml_close();
    acpi_put8(AML_RETURN); aml_int(0);
    aml_close();
    acpi_put8(0x08); aml_name("_MAT");
    aml_open(&buf, 1); aml_int(sizeof apic); acpi_put(apic, sizeof apic); aml_close();
    if (c) { hp_method("_EJ0", 1); acpi_put8(AML_STORE); aml_int(CPUHP_EJECT); hp_seg('S', c); aml_close(); }
    hp_method("_OST", 3); acpi_put8(AML_AND); acpi_put8(AML_ARG1); aml_int(0xFF); hp_seg('O', c); aml_close();
}
/* After \_SB. */
static void acpi_cpuhp_gpe(void)
{
    hp_open(AML_SCOPE); aml_name("\\_GPE");
    hp_method("_E02", 0);
    for (int c = 1; c < g_ncpu; c++) {
        acpi_put8(AML_STORE); hp_path('S', c); acpi_put8(AML_LOCAL0);
        for (int ev = CPUHP_ADDED; ev <= CPUHP_REMOVE; ev <<= 1) {
            hp_open(AML_IF); acpi_put8(AML_AND); acpi_put8(AML_LOCAL0); aml_int((uint64_t)ev); acpi_put8(0);
            acpi_put8(AML_STORE); aml_int((uint64_t)ev); hp_path('S', c);
            acpi_put8(AML_NOTIFY); hp_path('C', c); aml_int(ev == CPUHP_ADDED ? 1 : 3);   /* device check, eject request */
            aml_close();
        }
    }
    aml_close();
    aml_close();
}

#endif /* VSLOP_DEV_ACPI_CPUHP_AML_H */
