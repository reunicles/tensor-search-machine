// SPDX-License-Identifier: BSD-2-Clause
// Support layer of the simulated card.
#include "base.h"
#include "support.h"

const uint32_t support_platform = 1;

int support_start_clocks(uint32_t *khz) {
  *khz = 1000000;
  return 1;
}
int support_start_pcie(uint64_t *window_bytes) {
  *window_bytes = device_read(SIM_WINDOW_BYTES);
  return 1;
}
int support_start_memory(uint64_t *bytes) {
  while (!device_read(SIM_STARTED)) wait_for_event();
  *bytes = device_read(SIM_MEMORY_BYTES);
  return 1;
}
int support_memory_errors(uint64_t *not_corrected) {
  *not_corrected = device_read(SIM_MEMORY_ERRORS);
  return 1;
}
int support_read_sensors(int *celsius, int *millivolts) {
  *celsius = 45;
  *millivolts = 800;
  return 1;
}
int support_flash_read(uint32_t at, void *to, uint32_t n) {
  if (at > SIM_FLASH_BYTES || n > SIM_FLASH_BYTES - at) return 0;
  copy_bytes(to, (const void *)(SIM_FLASH + at), n);
  return 1;
}
int support_flash_write(uint32_t at, const void *from, uint32_t n) {
  if (at > SIM_FLASH_BYTES || n > SIM_FLASH_BYTES - at) return 0;
  copy_bytes((void *)(SIM_FLASH + at), from, n);
  return 1;
}
void support_log(char c) { device_write(SIM_UART, (uint8_t)c); }
void support_reset_units(void) { device_write(SYSTEM_RESET_UNITS, 1); }
