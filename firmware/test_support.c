// SPDX-License-Identifier: BSD-2-Clause
//
// Checks the support layer of a card and the common registers around it, without the rest of
// the firmware. A new card passes this first. The last line has the result.
#include "chip.h"
#include "image.h"
#include "slow.h"
#include "unit.h"

static int failures;
static volatile uint64_t runs[UNITS];

static void result(const char *what, int ok) {
  log_line("%s %s", ok ? "pass" : "FAIL", what);
  failures += !ok;
}

// Takes the place of unit.c: counts the starts of a unit's core, then hangs as a broken search would.
void unit_main(uint64_t core) {
  runs[core - 1]++;
  for (;;) {}
}

static void test_flash(void) {
  static uint8_t before[256], text[256], back[256];
  uint32_t at = FLASH_SCRATCH;
  int ok = flash_read(at, before, sizeof before);
  for (uint32_t i = 0; i < sizeof text; i++) text[i] = (uint8_t)(before[i] ^ (i + 1));
  ok = ok && flash_write(at, text, sizeof text) && flash_read(at, back, sizeof back);
  for (uint32_t i = 0; i < sizeof text; i++) ok = ok && back[i] == text[i];
  ok = ok && flash_write(at, before, sizeof before);
  ok = ok && !flash_read(FLASH_BYTES - 1, back, 2);
  result("6 flash", ok);
}

// Every power of two, so a stuck address line shows up as two places that are one.
static int memory_works(uint64_t bytes) {
  volatile uint64_t *m = card_pointer(0);
  int ok = 1;
  m[0] = ~0ull;
  for (uint64_t at = 8; at < bytes; at *= 2) m[at / 8] = at;
  for (uint64_t at = 8; at < bytes; at *= 2) ok = ok && m[at / 8] == at;
  return ok && m[0] == ~0ull;
}

int main(void) {
  uint32_t khz = 0;
  uint64_t window = 0, bytes = 0;
  int celsius = 0, millivolts = 0;
  slow_start();
  events_enable(TS_EVENTS_CORE_ENABLE_BITS_MASK);
  result("1 clocks", chip_start_clocks(&khz) && khz >= 50000);
  result("2 PCIe", chip_start_pcie(&window) && window >= 1 << 20);
  result("3 memory", chip_start_memory(&bytes) && bytes >= 1 << 20 && memory_works(bytes));
  result("4 memory errors", chip_memory_errors() == 0);
  result("5 sensors", chip_read_sensors(&celsius, &millivolts) && celsius > 0 && celsius < 105 &&
                      millivolts > 500 && millivolts < 1100);
  test_flash();
  int ok = 1;
  for (uint32_t u = 0; u < UNITS; u++) while (!runs[u]) {}
  chip_reset_units();
  for (uint32_t u = 0; u < UNITS; u++) {
    for (uint32_t i = 0; i < 1000000 && runs[u] == 1; i++) __asm__ volatile("");
    ok = ok && runs[u] == 2;
  }
  result("7 reset of the search units", ok);
  log_line("%u of 7 failed", (uint64_t)failures);
  device_write(SIM_EXIT, failures != 0);
  for (;;) {}
}
