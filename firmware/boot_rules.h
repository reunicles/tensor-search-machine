// SPDX-License-Identifier: BSD-2-Clause
//
// Which program the boot ROM starts, as in card/spec/chip.sail. sim/test_rules.sh compares the
// two. The numbers go into the log, and to the program in a0, so that it knows its own place.
#ifndef TS_BOOT_RULES_H
#define TS_BOOT_RULES_H
#include <stdint.h>

enum { FROM_DEBUGGER, FROM_MAIN, FROM_BACKUP, FROM_MONITOR };   // the first: load nothing, wait

// What the start-up pins ask for, from docs/card.md.
#define PINS_MODE           0x03
#define MODE_NORMAL         0
#define MODE_JTAG           1             // load nothing, wait for a debugger
#define MODE_BACKUP         2             // skip the first copy of the firmware
#define MODE_SMALL_WINDOW   3             // 256 MB PCIe window

static inline int boot_first_choice(uint32_t mode, int asked_for_monitor, int after_watchdog) {
  return asked_for_monitor ? FROM_MONITOR : mode == MODE_JTAG ? FROM_DEBUGGER :
         mode == MODE_BACKUP || after_watchdog ? FROM_BACKUP : FROM_MAIN;
}
static inline int boot_next_choice(int from) {   // after a copy that is damaged
  return from == FROM_MAIN ? FROM_BACKUP : FROM_DEBUGGER;
}
#endif
