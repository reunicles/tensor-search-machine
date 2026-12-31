// SPDX-License-Identifier: BSD-2-Clause
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <string.h>
#include "health.h"

static health latest;
static struct k_spinlock lock;

// One for each bus, because the server and the chip may read at the same time.
typedef struct {
  struct i2c_target_config config;
  health copy;
  uint8_t at;
} reader;

static reader *of(struct i2c_target_config *c) { return CONTAINER_OF(c, reader, config); }

static int write_requested(struct i2c_target_config *c) { ARG_UNUSED(c); return 0; }
static int write_received(struct i2c_target_config *c, uint8_t value) { of(c)->at = value; return 0; }
static uint8_t next(reader *r) {
  uint8_t value = r->at < sizeof r->copy ? ((uint8_t *)&r->copy)[r->at] : 0xff;
  if (r->at < sizeof r->copy) r->at++;
  return value;
}
static int read_requested(struct i2c_target_config *c, uint8_t *value) {
  k_spinlock_key_t key = k_spin_lock(&lock);
  of(c)->copy = latest;
  k_spin_unlock(&lock, key);
  *value = next(of(c));
  return 0;
}
static int read_processed(struct i2c_target_config *c, uint8_t *value) { *value = next(of(c)); return 0; }
static int stop(struct i2c_target_config *c) { ARG_UNUSED(c); return 0; }

static const struct i2c_target_callbacks callbacks = {
  .write_requested = write_requested, .write_received = write_received,
  .read_requested = read_requested, .read_processed = read_processed, .stop = stop,
};

#define BUS(node, property, i) DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node, property, i)),
static const struct device *const buses[] = {DT_FOREACH_PROP_ELEM(DT_PATH(zephyr_user), health_buses, BUS)};
static reader readers[ARRAY_SIZE(buses)];

int health_start(void) {
  for (int i = 0; i < ARRAY_SIZE(buses); i++) {
    readers[i].config = (struct i2c_target_config){.address = HEALTH_ADDRESS, .callbacks = &callbacks};
    if (!device_is_ready(buses[i]) || i2c_target_register(buses[i], &readers[i].config)) return -1;
  }
  return 0;
}

static uint16_t limit(int v) { return (uint16_t)CLAMP(v, 0, UINT16_MAX); }

void health_update(const power *p, const readings *r) {
  uint32_t milliwatts = 0;
  health h = {
    .version = HEALTH_VERSION, .state = p->state, .stopped_by = p->stopped_by,
    .stopped_which = (uint8_t)p->stopped_which, .chip_runs = p->chip_runs, .warning = p->warning,
    .stops = limit(p->stops), .seconds = (uint32_t)(k_uptime_get() / 1000), .input_mv = limit(r->input_mv),
  };
  for (int s = 0; s < SENSORS; s++)
    h.deci_c[s] = r->silent_ms[s] >= SILENT_WARN_MS ? INT16_MIN : (int16_t)r->deci_c[s];
  for (int i = 0; i < SUPPLIES; i++) {
    h.supply[i].mv = limit(r->mv[i]);
    h.supply[i].ma = limit(r->ma[i]);
    milliwatts += (uint32_t)((uint64_t)h.supply[i].mv * h.supply[i].ma / 1000);
  }
  h.milliwatts_low = (uint16_t)milliwatts;
  h.milliwatts_high = (uint16_t)(milliwatts >> 16);
  k_spinlock_key_t key = k_spin_lock(&lock);
  latest = h;
  k_spin_unlock(&lock, key);
}
