// SPDX-License-Identifier: BSD-2-Clause
//
// The controller's pins and measurements. The pins are in boards/*.overlay.
#ifndef TS_BOARD_H
#define TS_BOARD_H
#include <zephyr/kernel.h>
#include "power.h"

extern struct k_mutex board_lock;          // for the two below. The main loop changes them every 2 ms
extern power board_power;
extern readings board_now;

int board_start(void);                     // all supplies off, the chip in reset
void board_read(readings *r);
void board_write(const power *p);
bool board_chip_is_held(void);             // powered, in reset, and its flash is connected to us

// The last lines of what happened, with times. The console's `log` prints them.
void event(const char *format, ...);
void events_print(void (*line)(void *to, uint32_t ms, const char *text), void *to);
#endif
