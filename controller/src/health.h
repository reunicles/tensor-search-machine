// SPDX-License-Identifier: BSD-2-Clause
//
// What the server reads over SMBus and the chip over I2C. Both see the same 64 bytes: write the
// offset of the first byte, then read. All bytes of one read were taken at the same time.
// Little-endian. Nothing can be changed this way.
#ifndef TS_HEALTH_H
#define TS_HEALTH_H
#include <stdint.h>
#include "power.h"

#define HEALTH_ADDRESS 0x5a      // on the bus. A stand-in until the board is designed
#define HEALTH_VERSION 1

typedef struct {
  uint8_t version;
  uint8_t state;                 // power_state
  uint8_t stopped_by;            // why, of the last stop
  uint8_t stopped_which;         // supply or sensor, 255 if neither
  uint8_t chip_runs;
  uint8_t warning;
  uint16_t stops;                // by faults, since the controller started
  uint32_t seconds;              // since the controller started
  int16_t deci_c[SENSORS];       // tenths of a degree, -32768 if the sensor does not answer
  uint16_t input_mv;
  uint16_t milliwatts_low, milliwatts_high;   // of all supplies together
  uint16_t reserved0;
  struct { uint16_t mv, ma; } supply[SUPPLIES];
  uint8_t reserved[24];
} health;
_Static_assert(sizeof(health) == 64, "layout");

int health_start(void);
void health_update(const power *p, const readings *r);
#endif
