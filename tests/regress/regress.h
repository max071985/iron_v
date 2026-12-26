/*
 * tests/regress/regress.h
 *
 * Regression tests for fixed defects, one file per area. Each file defines one regress_<area>()
 * that tests/test_freestanding.c calls; the Makefile compiles every tests/regress/ C file.
 */
#ifndef IRONV_REGRESS_H
#define IRONV_REGRESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Counts a failed assertion in the suite's total (tests/test_freestanding.c) */
void regress_fail(const char *file, int line, const char *msg);

#define REGRESS_ASSERT(cond, msg) do { \
    if (!(cond)) { regress_fail(__FILE__, __LINE__, (msg)); } \
} while (0)

/* Moves the host clock, systimer_get_us() (tests/test_freestanding.c) */
void host_clock_advance_us(uint64_t us);

void regress_net(void);
void regress_web(void);
void regress_storage(void);
void regress_wifi(void);
void regress_misc(void);
void regress_format(void);
void regress_json(void);
void regress_mqtt(void);
void regress_usb(void);
void regress_system(void);

#endif
