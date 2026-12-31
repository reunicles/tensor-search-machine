// SPDX-License-Identifier: BSD-2-Clause
//
// The board controller: a small microcontroller beside the chip. It turns the supplies on in
// order, watches them and the temperature, and releases the chip from reset.
#include <zephyr/drivers/watchdog.h>
#include <zephyr/dfu/mcuboot.h>
#include "board.h"
#include "health.h"

#define PERIOD_MS 2
#define PROVEN_MS 10000                    // a new version of this program that works for so long stays

static const char *which_name(const power *p) {
  if (p->stopped_which < 0) return "";
  return p->stopped_by == WHY_HOT || p->stopped_by == WHY_SENSOR ? sensors[p->stopped_which] : supplies[p->stopped_which].name;
}

// In the order in which board_write() changes the pins.
static void log_changes(const power *was, const power *is) {
  if (was->state != STOPPING && is->state == STOPPING) event("stop: %s %s", why_names[is->stopped_by], which_name(is));
  if (was->chip_runs && !is->chip_runs) event("chip in reset");
  for (int i = 0; i < SUPPLIES; i++)
    if ((was->enabled ^ is->enabled) >> i & 1) event("%s %s", supplies[i].name, is->enabled >> i & 1 ? "on" : "off");
  if (was->warning != is->warning) event("temperature warning %s", is->warning ? "on" : "off");
  if (!was->chip_runs && is->chip_runs) event("chip runs");
}

// If this program hangs, the watchdog resets the controller. Its pins then let go, and resistors
// on the board turn the supplies off and hold the chip in reset.
#if DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(watchdog0))
static const struct device *const watchdog = DEVICE_DT_GET(DT_ALIAS(watchdog0));
static int watchdog_start(void) {
  struct wdt_timeout_cfg limit = {.window.max = 200, .flags = WDT_FLAG_RESET_SOC};
  return !device_is_ready(watchdog) || wdt_install_timeout(watchdog, &limit) < 0 || wdt_setup(watchdog, WDT_OPT_PAUSE_HALTED_BY_DBG);
}
static void watchdog_feed(void) { wdt_feed(watchdog, 0); }
#else
static int watchdog_start(void) { return 0; }
static void watchdog_feed(void) {}
#endif

int main(void) {
  bool proven = false;
  int failed = board_start();
  power_init(&board_power, k_uptime_get_32());
  if (failed) { event("a pin, or the voltage input, does not work"); board_power.wanted = false; }
  if (health_start()) event("the server and the chip cannot read our values");
  if (watchdog_start()) event("no watchdog");
  event("controller started");
  for (int64_t next = k_uptime_get();; next += PERIOD_MS) {
    readings r;
    board_read(&r);
    k_mutex_lock(&board_lock, K_FOREVER);
    power was = board_power;
    power_step(&board_power, &r);
    board_write(&board_power);
    board_now = r;
    power is = board_power;
    k_mutex_unlock(&board_lock);
    log_changes(&was, &is);
    health_update(&is, &r);
    watchdog_feed();
    if (!proven && k_uptime_get() > PROVEN_MS) {
      proven = true;
      if (!boot_is_img_confirmed() && !boot_write_img_confirmed()) event("this version stays");
    }
    if (next < k_uptime_get() - PERIOD_MS) next = k_uptime_get();   // held up: do not try to catch up
    k_sleep(K_TIMEOUT_ABS_MS(next + PERIOD_MS));
  }
}
