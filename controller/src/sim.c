// SPDX-License-Identifier: BSD-2-Clause
//
// The board around the controller, for the simulator only: supplies that follow the controller's
// pins, faults on command, and a referee that watches the pins and knows nothing of power.c.
#include <zephyr/drivers/adc/adc_emul.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/emul_sensor.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <string.h>
#include "health.h"

enum { NORMAL = -1, ORDER = 1, RESET_EARLY = 2, WARN_UNPOWERED = 4, FLASH_SHARED = 8 };
#define USER DT_PATH(zephyr_user)
#define PIN(node, property, i) GPIO_DT_SPEC_GET_BY_IDX(node, property, i),
static const struct gpio_dt_spec enable[] = {DT_FOREACH_PROP_ELEM(USER, enable_gpios, PIN)};
static const struct gpio_dt_spec reset = GPIO_DT_SPEC_GET(USER, reset_gpios);
static const struct gpio_dt_spec warning = GPIO_DT_SPEC_GET(USER, warning_gpios);
static const struct gpio_dt_spec flash_select = GPIO_DT_SPEC_GET(USER, flash_select_gpios);
static const struct device *const adc = DEVICE_DT_GET(DT_NODELABEL(adc0));
static const struct emul *const thermometers[] = {EMUL_DT_GET(DT_NODELABEL(temperature_board)),
                                                  EMUL_DT_GET(DT_NODELABEL(temperature_memory))};
static const struct device *const buses[] = {DEVICE_DT_GET(DT_NODELABEL(server_bus)), DEVICE_DT_GET(DT_NODELABEL(chip_bus))};

static const int ma_per_mv[SUPPLIES] = {25, 5, 5, 1};
static int input_mv = 12000, mv[SUPPLIES], forced_mv[SUPPLIES], forced_ma[SUPPLIES], glitches;
static unsigned wrong;
static uint32_t runs_since;

static bool is_on(const struct gpio_dt_spec *pin) {
  int v = gpio_emul_output_get(pin->port, pin->pin);
  return v >= 0 && (v ^ !!(pin->dt_flags & GPIO_ACTIVE_LOW));
}

static bool good(int i) { return abs(mv[i] - supplies[i].millivolts) * 100 <= supplies[i].millivolts * supplies[i].percent; }

// Every millisecond: voltages go up and down in 4 ms, and the referee looks.
static void tick(struct k_timer *t) {
  static bool ran, was[SUPPLIES];
  ARG_UNUSED(t);
  bool runs = !is_on(&reset), falling = false;
  for (int i = 0; i < SUPPLIES; i++) {
    bool on = is_on(&enable[i]);
    if (on && !was[i]) for (int k = 0; k < i; k++) if (!good(k) || !was[k]) wrong |= ORDER;
    if (!on && was[i]) falling = true;
    if (!on && was[i]) for (int k = i + 1; k < SUPPLIES; k++) if (is_on(&enable[k])) wrong |= ORDER;
  }
  if (runs && falling) wrong |= RESET_EARLY;            // power went away from a running chip
  for (int i = 0; i < SUPPLIES; i++) {
    int full = supplies[i].millivolts;
    was[i] = is_on(&enable[i]);
    if (runs && !ran && !good(i)) wrong |= RESET_EARLY;
    mv[i] = CLAMP(mv[i] + (was[i] && input_mv > 9000 ? full / 4 : -full / 4), 0, full);
    if (forced_mv[i] != NORMAL && was[i]) mv[i] = forced_mv[i];
  }
  if (is_on(&warning) && !was[SUPPLIES - 1]) wrong |= WARN_UNPOWERED;
  if (is_on(&flash_select) && (runs || !was[SUPPLIES - 1])) wrong |= FLASH_SHARED;
  if (runs && !ran) runs_since = k_uptime_get_32();
  ran = runs;
}
static K_TIMER_DEFINE(ticker, tick, NULL);

static int voltage(const struct device *d, unsigned int channel, void *data, uint32_t *result) {
  ARG_UNUSED(d); ARG_UNUSED(data);
  int i = ((int)channel - 1) / 2;
  if (!channel) *result = input_mv / 5;
  else if (channel % 2) *result = mv[i];
  else *result = (forced_ma[i] != NORMAL ? forced_ma[i] : mv[i] ? supplies[i].most_ma / 4 : 0) / ma_per_mv[i];
  if (channel == 1 && glitches) { glitches--; *result = 0; }
  return 0;
}

static int no_answer(const struct emul *e, struct i2c_msg *m, int n, int address) {
  ARG_UNUSED(e); ARG_UNUSED(m); ARG_UNUSED(n); ARG_UNUSED(address);
  return -EIO;
}
static struct i2c_emul_api silent = {.transfer = no_answer};

static void set_temperature(int s, int deci_c) {
  struct sensor_chan_spec channel = {SENSOR_CHAN_AMBIENT_TEMP, 0};
  q31_t value = (q31_t)(((int64_t)deci_c << 31) / 10 / 256);
  thermometers[s]->bus.i2c->mock_api = NULL;
  emul_sensor_backend_set_channel(thermometers[s], channel, &value, 8);
}

static int start(void) {
  for (int i = 0; i < SUPPLIES; i++) forced_mv[i] = forced_ma[i] = NORMAL;
  for (int c = 0; c < 1 + 2 * SUPPLIES; c++) adc_emul_value_func_set(adc, c, voltage, NULL);
  for (int s = 0; s < SENSORS; s++) set_temperature(s, 350);
  k_timer_start(&ticker, K_MSEC(1), K_MSEC(1));
  return 0;
}
SYS_INIT(start, APPLICATION, 0);

static int supply_named(const char *name) {
  for (int i = 0; i < SUPPLIES; i++) if (!strcmp(name, supplies[i].name)) return i;
  return 0;
}
static int number(const char *text) { return strcmp(text, "normal") ? atoi(text) : NORMAL; }

static int cmd_input(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(sh); ARG_UNUSED(argc);
  input_mv = atoi(argv[1]);
  shell_print(sh, "ok");
  return 0;
}
static int cmd_voltage(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  forced_mv[supply_named(argv[1])] = number(argv[2]);
  shell_print(sh, "ok");
  return 0;
}
static int cmd_current(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  forced_ma[supply_named(argv[1])] = number(argv[2]);
  shell_print(sh, "ok");
  return 0;
}
static int cmd_temperature(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  int s = !strcmp(argv[1], sensors[1]);
  if (strcmp(argv[2], "silent")) set_temperature(s, atoi(argv[2]) * 10);
  else thermometers[s]->bus.i2c->mock_api = &silent;
  shell_print(sh, "ok");
  return 0;
}
static int cmd_glitch(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  glitches = atoi(argv[1]);
  shell_print(sh, "ok");
  return 0;
}
static int cmd_referee(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc); ARG_UNUSED(argv);
  shell_print(sh, "chip %s since %u ms", is_on(&reset) ? "in reset" : "runs", runs_since);
  shell_print(sh, "warning pin %d", is_on(&warning));
  shell_print(sh, "wrong %u", wrong);
  shell_print(sh, "ok");
  return 0;
}
// As the server (0) or the chip (1) would read it.
static int cmd_health(const struct shell *sh, size_t argc, char **argv) {
  ARG_UNUSED(argc);
  uint8_t from = 0, bytes[sizeof(health)];
  char hex[2 * sizeof bytes + 1];
  int e = i2c_write_read(buses[atoi(argv[1])], HEALTH_ADDRESS, &from, 1, bytes, sizeof bytes);
  bin2hex(bytes, sizeof bytes, hex, sizeof hex);
  shell_print(sh, "%s", hex);
  if (e) shell_print(sh, "error: %d", e);
  else shell_print(sh, "ok");
  return e;
}

SHELL_STATIC_SUBCMD_SET_CREATE(commands,
  SHELL_CMD_ARG(input, NULL, "MV: the 12 V", cmd_input, 2, 0),
  SHELL_CMD_ARG(voltage, NULL, "SUPPLY MV|normal", cmd_voltage, 3, 0),
  SHELL_CMD_ARG(current, NULL, "SUPPLY MA|normal", cmd_current, 3, 0),
  SHELL_CMD_ARG(temperature, NULL, "SENSOR C|silent", cmd_temperature, 3, 0),
  SHELL_CMD_ARG(glitch, NULL, "N: wrong readings of the core supply", cmd_glitch, 2, 0),
  SHELL_CMD_ARG(referee, NULL, "what the pins did", cmd_referee, 1, 0),
  SHELL_CMD_ARG(health, NULL, "0|1: read as the server or the chip", cmd_health, 2, 0),
  SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(sim, &commands, "faults of the simulated board", NULL);
