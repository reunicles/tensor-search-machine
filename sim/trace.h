// SPDX-License-Identifier: BSD-2-Clause
//
// A log of what the simulated card does, for the trace reader in card/. One line of text for each
// event: time in ns, who, what. Without trace_open() nothing is written.
//
//   1200 host w card 0x18 4 0x1              the server writes a register, by its offset in BAR 0
//   1450 core0 r chip 0x40003008 8 0x1       a core reads one, by its address inside the chip
//   1460 core0 r chip 0x40003008 8 0x0 again 7     and 7 more times with the same answer
//   1470 core0 r chip 0x100 4 trap           nothing is there, so the core takes an error
//   1500 dma command 0 <128 hex digits>      a command as the firmware fetches it, from slot 0
//   1600 dma done 0                          a copy is over, with the engine's status, 0 if it worked
//   1700 streamer1 done 2                    the same for the streamer of a search unit
//   1800 chip interrupt                      to the server
//   2000 chip reset function
//   # a line that starts with # is a remark
//
// Time is that of this computer, so it shows the order and not the speed. SRAM and card memory
// are left out, and so are copies that a reset stops or an error drops from the queue.
#ifndef TS_TRACE_H
#define TS_TRACE_H
#include <stdint.h>

int trace_open(const char *path);      // 0 if it fails
void trace_access(const char *who, const char *space, int write, uint64_t address, int bytes,
                  uint64_t value, int trap);
void trace_command(uint32_t slot, const void *command);
void trace_done(int unit, uint32_t status);     // unit -1 is the DMA engine
void trace_interrupt(void);
void trace_reset(const char *kind);
void trace_remark(const char *format, ...) __attribute__((format(printf, 1, 2)));
void trace_flush(void);                // the file has everything up to here
#endif
