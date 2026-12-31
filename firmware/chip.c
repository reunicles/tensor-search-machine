// SPDX-License-Identifier: BSD-2-Clause
#include "chip.h"
#include "base.h"
#include "boot_rules.h"
#include "slow.h"
#include "support.h"

enum { WATCHDOG_MS = 2000, TICKS_PER_MS = 100000, SMALL_WINDOW = 28 };   // 28: 256 MB

static int watchdog_on;

void chip_start_watchdog(void) { watchdog_on = 1; chip_feed(); }
void chip_feed(void) { if (watchdog_on) device_write32(TS_SYSTEM_WATCHDOG, WATCHDOG_MS); }
void chip_rest(void) {
  chip_feed();
  device_write(TS_TIMER_COMPARE(0), device_read(TS_TIMER_TIME) + WATCHDOG_MS / 2 * TICKS_PER_MS);
  wait_for_event();
}

int chip_start_pcie(uint64_t *window_bytes) {
  if ((pins_read() & PINS_MODE) == MODE_SMALL_WINDOW) device_write(TS_PCIE_WINDOW, SMALL_WINDOW);
  if (!support_setup_pcie()) return 0;
  device_write(TS_PCIE_CONTROL, TS_PCIE_CONTROL_LINK_ENABLE_MASK);
  *window_bytes = 1ull << device_read(TS_PCIE_WINDOW);
  return 1;
}

int chip_start_clocks(uint32_t *khz) {
  uint32_t status;
  uint64_t end;
  if (!support_setup_clocks()) return 0;
  device_write32(TS_SYSTEM_CLOCK_REQUEST, support_khz);
  end = device_read(TS_TIMER_TIME) + 100 * TICKS_PER_MS;
  while (!((status = device_read32(TS_SYSTEM_CLOCK_STATUS)) & TS_SYSTEM_CLOCK_STATUS_LOCKED_MASK)) {
    if (status & TS_SYSTEM_CLOCK_STATUS_REFUSED_MASK || device_read(TS_TIMER_TIME) > end) return 0;
    device_write(TS_TIMER_COMPARE(0), end + 1);
    wait_for_event();
  }
  device_write32(TS_SYSTEM_CLOCK_SELECT, TS_CLOCK_SOURCE_GENERATOR);
  *khz = support_khz;
  return 1;
}

int chip_start_memory(uint64_t *bytes) {
  uint64_t status;
  if (!support_setup_memory()) return 0;
  while (!((status = device_read(TS_MEMORY_STATUS)) & TS_MEMORY_STATUS_TRAINED_MASK)) {
    if (status & TS_MEMORY_STATUS_FAILED_MASK) return 0;
    chip_rest();
  }
  device_write(TS_MEMORY_FILL, 1);
  while (device_read(TS_MEMORY_STATUS) & TS_MEMORY_STATUS_FILLING_MASK) chip_rest();
  *bytes = device_read(TS_MEMORY_SIZE);
  return 1;
}

int chip_read_sensors(int *celsius, int *millivolts) {
  uint32_t t = device_read32(TS_SYSTEM_TEMPERATURE), v = device_read32(TS_SYSTEM_VOLTAGE);
  *celsius = (int16_t)(t & TS_SYSTEM_TEMPERATURE_VALUE_MASK) / 16;
  *millivolts = (int)(v & TS_SYSTEM_VOLTAGE_MILLIVOLTS_MASK);
  return t & TS_SYSTEM_TEMPERATURE_VALID_MASK && v & TS_SYSTEM_VOLTAGE_VALID_MASK;
}

uint64_t chip_memory_errors(void) {
  return device_read(TS_MEMORY_DRAM_FAILED) + device_read(TS_MEMORY_SRAM_FAILED);
}

void chip_reset_units(void) {
  device_write(TS_QUEUE_RESET_UNITS, 1);
  while (device_read(TS_QUEUE_RESET_UNITS)) {}
}
