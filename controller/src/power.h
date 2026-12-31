// SPDX-License-Identifier: BSD-2-Clause
//
// When the board's supplies are on and the chip runs. Plain C without Zephyr: power_step() looks
// at one set of readings and says what the outputs shall be. power.c calls nothing else.
#ifndef TS_POWER_H
#define TS_POWER_H
#include <stdbool.h>
#include <stdint.h>

enum { SUPPLIES = 4, SENSORS = 2 };

// The supplies in the order in which they start. They stop the other way round.
//
// These numbers are stand-ins. The suppliers of the chip's process, PCIe and DDR5 blocks give the
// real ones, and the board's design gives the current limits.
typedef struct {
  const char *name;
  int millivolts, percent;       // it has to stay this close
  int most_ma;
} supply;
static const supply supplies[SUPPLIES] = {
  {"core", 800, 5, 60000},       // the chip's logic and SRAM
  {"link", 900, 5, 10000},       // PCIe and DDR5 circuits
  {"ddr", 1100, 5, 8000},        // pins to the memory modules
  {"io", 1800, 5, 2000},         // slow pins and the chip's flash. Has to be the last
};
static const char *const sensors[SENSORS] = {"board", "memory"};    // next to the chip, and to the modules

#define INPUT_LEAST_MV    10800  // 12 V from the slot or the 8-pin connector
#define INPUT_MOST_MV     13200
#define INPUT_STEADY_MS   5      // before the first supply starts
#define SUPPLY_START_MS   10     // a supply that is not there by then has failed
#define RESET_MS          10     // from the last supply to the end of the chip's reset
#define BAD_SAMPLES       3      // in a row, so that one wrong reading does no harm
#define INPUT_WEAK_MS     1000   // if 12 V fails so soon after the start, the card itself pulls it down
#define WARN_DECI_C       750    // tenths of a degree. The chip is told to slow down
#define COOL_DECI_C       700    // the warning ends, and the card may start
#define HOT_DECI_C        900    // everything off
#define SILENT_WARN_MS    1000   // a sensor that does not answer
#define SILENT_OFF_MS     5000

typedef enum { OFF, STARTING, ON, STOPPING } power_state;
typedef enum {
  WHY_NOTHING, WHY_COMMAND, WHY_INPUT, WHY_LOW, WHY_HIGH, WHY_CURRENT, WHY_HOT, WHY_SENSOR,
} why;
static const char *const state_names[] = {"off", "starting", "on", "stopping"};
static const char *const why_names[] = {"nothing", "command", "12 V failed", "voltage too low",
                                        "voltage too high", "too much current", "too hot", "sensor does not answer"};

typedef struct {
  uint32_t ms;                   // time, may wrap
  int input_mv;
  int mv[SUPPLIES], ma[SUPPLIES];
  int deci_c[SENSORS];
  uint32_t silent_ms[SENSORS];   // since the last answer
} readings;

typedef struct {
  // Outputs
  uint32_t enabled;              // a bit for each supply
  bool chip_runs;                // false: held in reset
  bool warning;                  // to the chip's pin 6
  // Inputs from the console
  bool wanted;                   // the card shall be on. True after start-up, false after a fault
  bool held;                     // keep the chip in reset although the supplies are on
  // State
  power_state state;
  why stopped_by;                // the last stop
  int stopped_which;             // supply or sensor, -1 if neither
  readings stopped_at;           // what was read then
  uint32_t stops;                // not counting those by command
  uint32_t since;                // when this state, or this supply's start, began
  uint32_t input_good_since;
  int bad;                       // wrong samples in a row
} power;

void power_init(power *p, uint32_t ms);
void power_step(power *p, const readings *r);
// What an idle card needs before it starts, 0 if nothing.
const char *power_waits_for(const power *p, const readings *r);
#endif
