// SPDX-License-Identifier: BSD-2-Clause
//
// The commands of the lab, on the USB console. Each answers with `ok` or `error: ...` as its last
// line. control.py sends them from a program.
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/version.h>
#include <stdlib.h>
#include "board.h"
#include "flash.h"

static int answer(const struct shell *sh, const char *wrong) {
  if (wrong) shell_print(sh, "error: %s", wrong);
  else shell_print(sh, "ok");
  return wrong ? -EINVAL : 0;
}

static void look(power *p, readings *r) {
  k_mutex_lock(&board_lock, K_FOREVER);
  *p = board_power;
  *r = board_now;
  k_mutex_unlock(&board_lock);
}

static void print_readings(const struct shell *sh, const readings *r) {
  shell_print(sh, "12 V      %5d mV", r->input_mv);
  for (int i = 0; i < SUPPLIES; i++)
    shell_print(sh, "%-8s  %5d mV %6d mA", supplies[i].name, r->mv[i], r->ma[i]);
  for (int s = 0; s < SENSORS; s++)
    if (r->silent_ms[s] >= SILENT_WARN_MS) shell_print(sh, "%-8s  no answer", sensors[s]);
    else shell_print(sh, "%-8s  %3d.%d C", sensors[s], r->deci_c[s] / 10, abs(r->deci_c[s] % 10));
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  power p;
  readings r;
  look(&p, &r);
  const char *waits = power_waits_for(&p, &r);
  shell_print(sh, "supplies %s, chip %s%s", state_names[p.state], p.chip_runs ? "runs" : "in reset",
              p.warning ? ", temperature warning" : "");
  if (waits) shell_print(sh, "waits for %s", waits);
  print_readings(sh, &r);
  if (p.stopped_by != WHY_NOTHING && p.stopped_by != WHY_COMMAND) {
    shell_print(sh, "last stop at %u ms: %s%s%s. Read then:", p.stopped_at.ms, why_names[p.stopped_by],
                p.stopped_which < 0 ? "" : ", ",
                p.stopped_which < 0 ? "" : p.stopped_by == WHY_HOT || p.stopped_by == WHY_SENSOR
                                             ? sensors[p.stopped_which] : supplies[p.stopped_which].name);
    print_readings(sh, &p.stopped_at);
  }
  return answer(sh, NULL);
}

// Waits until the state is there, and says why it did not come.
static int wait_for(const struct shell *sh, power_state wanted) {
  power p;
  readings r;
  for (int i = 0; i < 100; i++) {
    k_msleep(5);
    look(&p, &r);
    if (p.state == wanted) return answer(sh, NULL);
    if (wanted == ON && !p.wanted) return answer(sh, why_names[p.stopped_by]);
  }
  const char *waits = power_waits_for(&p, &r);
  if (waits) shell_print(sh, "waits for %s", waits);
  return answer(sh, "not yet");
}

static int cmd_on(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  k_mutex_lock(&board_lock, K_FOREVER);
  board_power.wanted = true;
  k_mutex_unlock(&board_lock);
  return wait_for(sh, ON);
}

static int cmd_off(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  k_mutex_lock(&board_lock, K_FOREVER);
  board_power.wanted = false;
  k_mutex_unlock(&board_lock);
  return wait_for(sh, OFF);
}

static void hold(bool held) {
  k_mutex_lock(&board_lock, K_FOREVER);
  board_power.held = held;
  k_mutex_unlock(&board_lock);
  k_msleep(10);
}
static int cmd_hold(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  hold(true);
  return answer(sh, NULL);
}
static int cmd_release(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  hold(false);
  return answer(sh, NULL);
}
static int cmd_reset(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  hold(true);
  hold(false);
  return answer(sh, NULL);
}

static void print_event(void *to, uint32_t ms, const char *text) { shell_print(to, "%8u ms  %s", ms, text); }
static int cmd_log(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  events_print(print_event, (void *)sh);
  return answer(sh, NULL);
}

static int cmd_check(const struct shell *sh, size_t argc, char **argv) {
  uint32_t version = 0;
  ARG_UNUSED(argc);
  const char *wrong = flash_check(argv[1], &version);
  if (!wrong) shell_print(sh, "%s is good, version 0x%08x", argv[1], version);
  return answer(sh, wrong);
}

static int cmd_write(const struct shell *sh, size_t argc, char **argv) {
  int e = 0;
  ARG_UNUSED(argc);
  uint32_t bytes = shell_strtoul(argv[2], 0, &e);
  return answer(sh, e ? "SIZE has to be a number" : flash_begin(argv[1], bytes));
}

static int cmd_data(const struct shell *sh, size_t argc, char **argv) {
  static uint8_t bytes[96];
  int e = 0;
  ARG_UNUSED(argc);
  uint32_t place = shell_strtoul(argv[1], 0, &e);
  size_t length = strlen(argv[2]), n = hex2bin(argv[2], length, bytes, sizeof bytes);
  if (e || !n || length % 2) return answer(sh, "PLACE HEX, at most 96 bytes");
  return answer(sh, flash_data(place, bytes, n));
}

static int cmd_done(const struct shell *sh, size_t argc, char **argv) {
  int e = 0;
  ARG_UNUSED(argc);
  uint32_t check = shell_strtoul(argv[1], 16, &e);
  return answer(sh, e ? "CHECK has to be a CRC-32 in hex" : flash_end(check));
}

static int cmd_version(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  shell_print(sh, "controller %s, Zephyr %s, %s", CONTROLLER_VERSION, KERNEL_VERSION_STRING,
              boot_is_img_confirmed() ? "stays" : "on trial for 10 seconds");
  return answer(sh, NULL);
}

static int cmd_restart(const struct shell *sh, size_t argc, char **argv) {
  power p;
  readings r;
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  look(&p, &r);
  if (p.state != OFF) return answer(sh, "first turn the supplies off");
  answer(sh, NULL);
  k_msleep(50);
  sys_reboot(SYS_REBOOT_COLD);
  return 0;
}

SHELL_CMD_ARG_REGISTER(status, NULL, "voltages, currents, temperatures, and the last fault", cmd_status, 1, 0);
SHELL_CMD_ARG_REGISTER(on, NULL, "turn the supplies on, also after a fault", cmd_on, 1, 0);
SHELL_CMD_ARG_REGISTER(off, NULL, "turn the supplies off", cmd_off, 1, 0);
SHELL_CMD_ARG_REGISTER(hold, NULL, "keep the chip in reset, with power", cmd_hold, 1, 0);
SHELL_CMD_ARG_REGISTER(release, NULL, "end `hold`", cmd_release, 1, 0);
SHELL_CMD_ARG_REGISTER(reset, NULL, "reset the chip", cmd_reset, 1, 0);
SHELL_CMD_ARG_REGISTER(log, NULL, "the last events with times", cmd_log, 1, 0);
SHELL_CMD_ARG_REGISTER(check, NULL, "main|backup|monitor: is this program whole?", cmd_check, 2, 0);
SHELL_CMD_ARG_REGISTER(write, NULL, "main|backup|monitor|controller SIZE: then `data`, then `done`", cmd_write, 3, 0);
SHELL_CMD_ARG_REGISTER(data, NULL, "PLACE HEX: the next bytes", cmd_data, 3, 0);
SHELL_CMD_ARG_REGISTER(done, NULL, "CHECK: compare the flash with the CRC-32 of the whole file", cmd_done, 2, 0);
SHELL_CMD_ARG_REGISTER(version, NULL, "of this program", cmd_version, 1, 0);
SHELL_CMD_ARG_REGISTER(restart, NULL, "restart the controller, needed after `write controller`", cmd_restart, 1, 0);
