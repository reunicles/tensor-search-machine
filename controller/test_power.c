// SPDX-License-Identifier: BSD-2-Clause
//
// Runs power.c against a random board: voltages, currents and temperatures go wrong at random
// times and commands arrive. After each step the outputs have to be safe. test_controller.py runs it.
#include <stdio.h>
#include <stdlib.h>
#include "src/power.h"

#define CHECK(x) do { if (!(x)) { printf("step %d, board %d: %s\n", step, board, #x); return 1; } } while (0)
static int chance(int n) { return rand() % n == 0; }

int main(void) {
  long starts = 0, stops[8] = {0};
  for (int board = 0; board < 20000; board++) {
    srand(board + 1);
    power p;
    readings r = {.ms = board % 2 ? (uint32_t)-200 : 0, .input_mv = 12000, .deci_c = {350, 350}};   // time wraps
    int fault = rand() % 8, supply = rand() % SUPPLIES, from = rand() % 300, bad_for = 0;
    power_init(&p, r.ms);
    for (int step = 0; step < 400; step++) {
      bool now = step >= from && fault;
      r.ms += 2;
      r.input_mv = now && fault == WHY_INPUT ? 9000 : 12000;
      for (int i = 0; i < SUPPLIES; i++) {
        int full = supplies[i].millivolts, on = p.enabled >> i & 1;
        r.mv[i] += on ? full / (1 + rand() % 3) : -full / 4;
        r.mv[i] = r.mv[i] > full ? full : r.mv[i] < 0 ? 0 : r.mv[i];
        r.ma[i] = on ? 1000 : 0;
      }
      if (now && fault == WHY_LOW) r.mv[supply] = r.mv[supply] * 9 / 10;
      if (now && fault == WHY_HIGH && p.enabled >> supply & 1) r.mv[supply] = supplies[supply].millivolts * 11 / 10;
      if (now && fault == WHY_CURRENT && p.enabled >> supply & 1) r.ma[supply] = supplies[supply].most_ma + 1;
      if (now && fault == WHY_HOT) r.deci_c[supply % SENSORS] = 901;
      r.silent_ms[supply % SENSORS] = now && fault == WHY_SENSOR ? SILENT_OFF_MS : 0;
      power was = p;
      if (chance(100)) p.wanted = true;
      if (now && fault == WHY_COMMAND && chance(20)) p.wanted = false;
      if (chance(30)) p.held = !p.held;

      power_step(&p, &r);

      // One supply at a time, in order: only 0, 1, 3, 7, 15 are possible.
      CHECK((p.enabled & (p.enabled + 1)) == 0);
      uint32_t changed = p.enabled ^ was.enabled;
      CHECK((changed & (changed - 1)) == 0);
      // The next one only after the one before is good.
      for (int i = 1; i < SUPPLIES; i++)
        if (changed >> i & 1 && p.enabled >> i & 1)
          CHECK(r.mv[i - 1] * 100 >= supplies[i - 1].millivolts * (100 - supplies[i - 1].percent));
      // The chip never runs without all supplies, or when somebody holds it.
      CHECK(!p.chip_runs || (p.enabled == (1u << SUPPLIES) - 1 && p.state == ON && !p.held));
      // It is in reset before a supply goes away, or in the same step.
      CHECK(!(was.enabled & ~p.enabled) || !p.chip_runs);
      // Nothing dangerous lasts longer than three steps.
      bool danger = now && fault != WHY_COMMAND && fault != WHY_LOW && p.enabled &&
                    (fault != WHY_HIGH || r.mv[supply] > supplies[supply].millivolts) &&
                    (fault != WHY_CURRENT || r.ma[supply] > 1000);
      bad_for = danger && p.state != STOPPING ? bad_for + 1 : 0;
      CHECK(bad_for < BAD_SAMPLES);
      if (p.chip_runs && was.state == STARTING) starts++;
      if (p.state == STOPPING && was.state != STOPPING) stops[p.stopped_by]++;
      // After a fault it stays off until a command. Only 12 V may come back by itself.
      if (p.state == STARTING && was.state == OFF) CHECK(p.wanted);
      if (p.state == STOPPING && was.state != STOPPING && p.stopped_by != WHY_INPUT) CHECK(!p.wanted);
    }
    if (!fault && (p.enabled != (1u << SUPPLIES) - 1 || p.stops)) { printf("board %d without a fault is off\n", board); return 1; }
  }
  printf("%ld starts, stops:", starts);
  for (int i = WHY_COMMAND; i <= WHY_SENSOR; i++) {
    printf(" %ld", stops[i]);
    if (!stops[i]) { printf(" nothing tested\n"); return 1; }
  }
  printf("\n");
  return 0;
}
