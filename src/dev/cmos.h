/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cmos.h - CMOS/RTC, ports 70h/71h.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_DEV_CMOS_H
#define VSLOP_DEV_CMOS_H
#include "core/base.h"

extern uint8_t cmos[128];
extern uint8_t cmos_idx;
extern uint64_t rtc_per_next, rtc_upd_next;
extern volatile uint64_t rtc_irq_at;
void rtc_poll(void);
uint64_t timer_next_at(void);
void cmos_register(void);

#endif /* VSLOP_DEV_CMOS_H */
