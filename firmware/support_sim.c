// SPDX-License-Identifier: BSD-2-Clause
// Support layer of the simulated card. Its clock, PCIe and memory need no settings.
#include "support.h"

const uint32_t support_khz = 1000000;
const uint32_t support_platform = 1;

int support_setup_clocks(void) { return 1; }
int support_setup_pcie(void) { return 1; }
int support_setup_memory(void) { return 1; }
