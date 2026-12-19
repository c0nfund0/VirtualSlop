// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * race_ahci.c - reproducer for SEC-005 (SECURITY.md): AHCI reads the PRD
 * table from guest RAM twice, and the second pass has no bound.
 *
 * One thread plays the device (ahci_disk_xfer(), as a READ DMA command of 16
 * sectors with a one-entry PRD table near the end of guest RAM); a second
 * thread plays another vCPU and flips that entry's byte count between
 * "8192 bytes" (what the first pass checks) and "1 byte". When the flip
 * lands between the two passes, the second pass walks thousands of entries
 * past the table and off the end of the guest RAM buffer, which
 * AddressSanitizer reports. Built by tests/fuzz/build.sh race_ahci; run
 * build/fuzz/race_ahci (gives up after 20 s if the race is never hit).
 */
#define FZ_AHCI 1
#include <pthread.h>
#include <time.h>
#define LLVMFuzzerInitialize fz_unused_init
#define LLVMFuzzerTestOneInput fz_unused_test
#include "fuzz_vslop.c"
#undef LLVMFuzzerInitialize
#undef LLVMFuzzerTestOneInput

static volatile uint32_t *race_dw3;
static volatile int race_stop;
static void *flipper(void *arg)
{
    (void)arg;
    while (!race_stop) {
        *race_dw3 = 8192 - 1;
        *race_dw3 = 0;           /* byte count 1 */
    }
    return NULL;
}

int main(void)
{
    com1_tx = fz_tx_none;
    fz_init_once();
    fz_machine_reset(0);
    memset(ram, 0, (size_t)ram_size + ram_high);
    /* command table 256 bytes before the end of low RAM; entry 0 at +0x80 */
    uint64_t t_gpa = ram_size - 0x100;
    uint8_t *t = ram + t_gpa;
    uint32_t buf = 0x10000;
    memcpy(t + 0x80, &buf, 4);
    race_dw3 = (volatile uint32_t *)(t + 0x8C);
    *race_dw3 = 8192 - 1;
    pthread_t th;
    pthread_create(&th, NULL, flipper, NULL);
    time_t end = time(NULL) + 20;
    long tries = 0;
    while (time(NULL) < end) {
        ahci_disk_xfer(t, 1, &hd, 0, 16, 0);
        tries++;
    }
    race_stop = 1;
    pthread_join(th, NULL);
    printf("race_ahci: not hit in %ld tries\n", tries);
    return 0;
}
