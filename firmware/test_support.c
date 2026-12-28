// SPDX-License-Identifier: BSD-2-Clause
//
// Checks the seven calls of support.h on a card, without the rest of the firmware. A new card
// passes this first. It prints one line for each call and leaves its result in the last line.
#include "base.h"
#include "image.h"
#include "slow.h"
#include "support.h"

ts_command search_command;
static int failures;
static volatile uint64_t core_1_runs;

static void result(const char *what, int ok) {
  log_line("%s %s", ok ? "pass" : "FAIL", what);
  failures += !ok;
}

// Runs on core 1: counts its starts, then hangs as a broken search would.
void search_main(void) {
  core_1_runs++;
  for (;;) {}
}

static void flash(void) {
  static uint8_t before[256], text[256], back[256];
  uint32_t at = FLASH_SCRATCH;
  int ok = support_flash_read(at, before, sizeof before);
  for (uint32_t i = 0; i < sizeof text; i++) text[i] = (uint8_t)(before[i] ^ (i + 1));
  ok = ok && support_flash_write(at, text, sizeof text) && support_flash_read(at, back, sizeof back);
  for (uint32_t i = 0; i < sizeof text; i++) ok = ok && back[i] == text[i];
  ok = ok && support_flash_write(at, before, sizeof before);
  ok = ok && !support_flash_read(FLASH_BYTES - 1, back, 2);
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
  uint64_t window = 0, bytes = 0, errors = 1;
  int celsius = 0, millivolts = 0;
  slow_start();
  result("1 clocks", support_start_clocks(&khz) && khz >= 50000);
  result("2 PCIe", support_start_pcie(&window) && window >= 1 << 20);
  result("3 memory", support_start_memory(&bytes) && bytes >= 1 << 20 && memory_works(bytes));
  result("4 memory errors", support_memory_errors(&errors) && errors == 0);
  result("5 sensors", support_read_sensors(&celsius, &millivolts) && celsius > 0 && celsius < 105 &&
                      millivolts > 500 && millivolts < 1100);
  flash();
  while (!core_1_runs) {}
  uint64_t runs = core_1_runs;
  support_reset_units();
  for (uint32_t i = 0; i < 1000000 && core_1_runs == runs; i++) __asm__ volatile("");
  result("7 reset of the search unit", core_1_runs == runs + 1);
  log_line("%u of 7 failed", (uint64_t)failures);
  device_write(SIM_EXIT, failures != 0);
  for (;;) {}
}
