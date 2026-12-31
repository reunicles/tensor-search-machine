// SPDX-License-Identifier: BSD-2-Clause
#include "power.h"

void power_init(power *p, uint32_t ms) {
  *p = (power){.wanted = true, .state = OFF, .stopped_which = -1, .since = ms, .input_good_since = ms};
}

static void stop(power *p, const readings *r, why reason, int which) {
  if (p->state == OFF || p->state == STOPPING) return;
  // 12 V comes back when the server is switched on again. After anything else somebody has to look first.
  bool weak = reason == WHY_INPUT && (p->state == STARTING || r->ms - p->since < INPUT_WEAK_MS);
  if (reason != WHY_INPUT || weak) p->wanted = false;
  if (reason != WHY_COMMAND) p->stops++;
  p->stopped_by = reason;
  p->stopped_which = which;
  p->stopped_at = *r;
  p->state = STOPPING;
  p->chip_runs = false;
}

static bool too_low(const readings *r, int i) {
  return r->mv[i] < supplies[i].millivolts * (100 - supplies[i].percent) / 100;
}
static bool too_high(const readings *r, int i) {
  return r->mv[i] > supplies[i].millivolts * (100 + supplies[i].percent) / 100;
}

// What is wrong with the 12 V and the supplies that have started, WHY_NOTHING if all is well.
static why look(const power *p, const readings *r, int *which) {
  int started = 0;
  while (started < SUPPLIES && p->enabled >> started & 1) started++;
  *which = -1;
  if (r->input_mv < INPUT_LEAST_MV || r->input_mv > INPUT_MOST_MV) return WHY_INPUT;
  for (int i = 0; i < started; i++) {
    *which = i;
    if (too_high(r, i)) return WHY_HIGH;
    if (r->ma[i] > supplies[i].most_ma) return WHY_CURRENT;
    // The last one may still be on its way.
    if (too_low(r, i) && (p->state == ON || i < started - 1)) return WHY_LOW;
  }
  *which = -1;
  return WHY_NOTHING;
}

static bool cool(const readings *r) {
  for (int s = 0; s < SENSORS; s++)
    if (r->silent_ms[s] >= SILENT_WARN_MS || r->deci_c[s] >= COOL_DECI_C) return false;
  return true;
}

const char *power_waits_for(const power *p, const readings *r) {
  if (p->state != OFF) return 0;
  if (!p->wanted) return "the command `on`";
  if (r->ms - p->input_good_since < INPUT_STEADY_MS) return "12 V";
  if (!cool(r)) return "a temperature below the limit";
  // One that has not fallen yet would start in the wrong order.
  for (int i = 0; i < SUPPLIES; i++)
    if (r->mv[i] >= supplies[i].millivolts / 10) return "all supplies to fall";
  return 0;
}

void power_step(power *p, const readings *r) {
  int which = -1;
  bool warn = p->warning;

  for (int s = 0; s < SENSORS; s++) {
    bool silent = r->silent_ms[s] >= SILENT_WARN_MS;
    if (silent || r->deci_c[s] >= WARN_DECI_C) warn = true;
    if (r->silent_ms[s] >= SILENT_OFF_MS) stop(p, r, WHY_SENSOR, s);
    else if (!silent && r->deci_c[s] >= HOT_DECI_C) stop(p, r, WHY_HOT, s);
  }
  if (r->input_mv < INPUT_LEAST_MV || r->input_mv > INPUT_MOST_MV) p->input_good_since = r->ms;

  if (p->state == STARTING || p->state == ON) {
    why wrong = look(p, r, &which);
    p->bad = wrong == WHY_NOTHING ? 0 : p->bad + 1;
    if (p->bad >= BAD_SAMPLES) stop(p, r, wrong, which);
  }

  if (!p->wanted) stop(p, r, WHY_COMMAND, -1);           // unless a fault was first

  switch (p->state) {
  case OFF:
    if (power_waits_for(p, r)) break;
    p->state = STARTING;
    p->since = r->ms;
    p->bad = 0;
    p->enabled = 1;
    break;
  case STARTING: {
    int last = 0;
    if (p->bad) break;
    while (last < SUPPLIES - 1 && p->enabled >> (last + 1) & 1) last++;
    if (too_low(r, last)) {
      if (r->ms - p->since >= SUPPLY_START_MS) stop(p, r, WHY_LOW, last);
    } else if (last < SUPPLIES - 1) {
      p->enabled |= 1u << (last + 1);
      p->since = r->ms;
    } else if (r->ms - p->since >= RESET_MS) {
      p->state = ON;
      p->since = r->ms;
    }
    break;
  }
  case STOPPING:
    for (int i = SUPPLIES - 1; i >= 0; i--)
      if (p->enabled >> i & 1) { p->enabled &= ~(1u << i); break; }
    if (!p->enabled) { p->state = OFF; p->since = r->ms; }
    break;
  case ON:
    break;
  }
  p->chip_runs = p->state == ON && !p->held;
  // Never into a chip whose pins have no power.
  p->warning = warn && !cool(r) && p->enabled >> (SUPPLIES - 1) & 1;
}
