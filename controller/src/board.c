// SPDX-License-Identifier: BSD-2-Clause
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <stdarg.h>
#include <stdio.h>
#include "board.h"

#define USER DT_PATH(zephyr_user)
#define PIN(node, property, i) GPIO_DT_SPEC_GET_BY_IDX(node, property, i),
#define CHANNEL(node, property, i) ADC_DT_SPEC_GET_BY_IDX(node, i),
static const struct gpio_dt_spec enable[] = {DT_FOREACH_PROP_ELEM(USER, enable_gpios, PIN)};
static const struct gpio_dt_spec reset = GPIO_DT_SPEC_GET(USER, reset_gpios);
static const struct gpio_dt_spec warning = GPIO_DT_SPEC_GET(USER, warning_gpios);
static const struct gpio_dt_spec flash_select = GPIO_DT_SPEC_GET(USER, flash_select_gpios);
// 12 V, then voltage and current of each supply in turn.
static const struct adc_dt_spec channels[] = {DT_FOREACH_PROP_ELEM(USER, io_channels, CHANNEL)};
static const struct device *const thermometers[] = {DEVICE_DT_GET(DT_NODELABEL(temperature_board)),
                                                    DEVICE_DT_GET(DT_NODELABEL(temperature_memory))};
BUILD_ASSERT(ARRAY_SIZE(enable) == SUPPLIES && ARRAY_SIZE(channels) == 1 + 2 * SUPPLIES &&
             ARRAY_SIZE(thermometers) == SENSORS);

// What one millivolt at the controller's pin means. Stand-ins, as the limits in power.h.
#define INPUT_DIVIDER 5
static const int ma_per_mv[SUPPLIES] = {25, 5, 5, 1};

K_MUTEX_DEFINE(board_lock);
power board_power;
readings board_now;

// ---- temperatures, in a thread of their own, because a bus that hangs must not stop the main loop ----

static atomic_t deci_c[SENSORS], answered_at[SENSORS], has_answered[SENSORS];

static void read_temperatures(void *a, void *b, void *c) {
  ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
  for (;; k_msleep(100))
    for (int s = 0; s < SENSORS; s++) {
      struct sensor_value v;
      if (!device_is_ready(thermometers[s]) && device_init(thermometers[s])) continue;
      if (sensor_sample_fetch(thermometers[s]) || sensor_channel_get(thermometers[s], SENSOR_CHAN_AMBIENT_TEMP, &v))
        continue;
      atomic_set(&deci_c[s], (atomic_val_t)(sensor_value_to_milli(&v) / 100));
      atomic_set(&answered_at[s], (atomic_val_t)k_uptime_get_32());
      atomic_set(&has_answered[s], 1);
    }
}
K_THREAD_DEFINE(temperatures, 1536, read_temperatures, NULL, NULL, NULL, 5, 0, K_TICKS_FOREVER);

// ---- pins and voltages ----

int board_start(void) {
  int e = gpio_pin_configure_dt(&reset, GPIO_OUTPUT_ACTIVE) | gpio_pin_configure_dt(&warning, GPIO_OUTPUT_INACTIVE) |
          gpio_pin_configure_dt(&flash_select, GPIO_OUTPUT_INACTIVE);
  for (int i = 0; i < SUPPLIES; i++) e |= gpio_pin_configure_dt(&enable[i], GPIO_OUTPUT_INACTIVE);
  for (int i = 0; i < ARRAY_SIZE(channels); i++)
    e |= !adc_is_ready_dt(&channels[i]) || adc_channel_setup_dt(&channels[i]);
  k_thread_start(temperatures);
  return e;
}

// A failed conversion counts as 0 mV, and the supply as failed.
static int millivolts(int channel) {
  uint16_t raw = 0;
  int32_t mv;
  struct adc_sequence sequence = {.buffer = &raw, .buffer_size = sizeof raw};
  if (adc_sequence_init_dt(&channels[channel], &sequence) || adc_read_dt(&channels[channel], &sequence)) return 0;
  mv = raw;
  return adc_raw_to_millivolts_dt(&channels[channel], &mv) ? 0 : mv;
}

void board_read(readings *r) {
  r->input_mv = millivolts(0) * INPUT_DIVIDER;
  for (int i = 0; i < SUPPLIES; i++) {
    r->mv[i] = millivolts(1 + 2 * i);
    r->ma[i] = millivolts(2 + 2 * i) * ma_per_mv[i];
  }
  r->ms = k_uptime_get_32();
  for (int s = 0; s < SENSORS; s++) {
    uint32_t at = (uint32_t)atomic_get(&answered_at[s]);
    r->silent_ms[s] = atomic_get(&has_answered[s]) ? MAX((int32_t)(r->ms - at), 0) : SILENT_OFF_MS;
    r->deci_c[s] = (int)atomic_get(&deci_c[s]);
  }
}

void board_write(const power *p) {
  bool ours = p->state == ON && !p->chip_runs;
  if (!p->chip_runs) gpio_pin_set_dt(&reset, 1);       // before a supply or the flash goes away
  gpio_pin_set_dt(&flash_select, ours);
  for (int i = SUPPLIES - 1; i >= 0; i--) gpio_pin_set_dt(&enable[i], p->enabled >> i & 1);
  gpio_pin_set_dt(&warning, p->warning);
  if (p->chip_runs) gpio_pin_set_dt(&reset, 0);
}

bool board_chip_is_held(void) {
  k_mutex_lock(&board_lock, K_FOREVER);
  bool held = board_power.state == ON && board_power.held && !board_power.chip_runs;
  k_mutex_unlock(&board_lock);
  return held;
}

// ---- events ----

enum { EVENTS = 48, EVENT_TEXT = 72 };
static struct { uint32_t ms; char text[EVENT_TEXT]; } events[EVENTS];
static uint32_t event_count;
K_MUTEX_DEFINE(events_lock);

void event(const char *format, ...) {
  va_list args;
  va_start(args, format);
  k_mutex_lock(&events_lock, K_FOREVER);
  events[event_count % EVENTS].ms = k_uptime_get_32();
  vsnprintf(events[event_count++ % EVENTS].text, EVENT_TEXT, format, args);
  k_mutex_unlock(&events_lock);
  va_end(args);
}

void events_print(void (*line)(void *to, uint32_t ms, const char *text), void *to) {
  char text[EVENT_TEXT];
  k_mutex_lock(&events_lock, K_FOREVER);
  uint32_t end = event_count;
  k_mutex_unlock(&events_lock);
  for (uint32_t i = end > EVENTS ? end - EVENTS : 0; i != end; i++) {
    k_mutex_lock(&events_lock, K_FOREVER);
    uint32_t ms = events[i % EVENTS].ms;
    memcpy(text, events[i % EVENTS].text, sizeof text);
    k_mutex_unlock(&events_lock);
    line(to, ms, text);                    // without the lock: the console may be slow
  }
}
