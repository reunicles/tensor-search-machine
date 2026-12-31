// SPDX-License-Identifier: BSD-2-Clause
// What the firmware needs beside the chip's own registers, which are in card/chip_registers.h.
#ifndef TS_DEVICE_H
#define TS_DEVICE_H
#include "../card/chip_registers.h"

// Only on the simulated card: a write ends a test program.
#define SIM_EXIT            0x60000000ull
#endif
