// SPDX-License-Identifier: BSD-2-Clause
//
// The card as its own firmware sees it. Proposed: the chip's RTL has to match this file. Where
// each block sits is in card/chip.toml, except for the blocks that it does not have yet.
//
// Two RISC-V cores run the same image. Core 0 runs main.c: start-up and the command queue.
// Core 1 is the search unit, with the vector unit, and runs search.c. Resetting the search
// unit restarts core 1 and stops both copy engines. Core 0 goes on, so its log survives.
//
// The cores can read all of card memory and SRAM. The program and the tile buffer are in SRAM.
// `wfi` returns if anything has happened since the last one. All registers are 64 bits.
#ifndef TS_DEVICE_H
#define TS_DEVICE_H
#include "../card/chip.h"

// Command queue, not in chip.toml yet. The hardware keeps head, tail, busy and error, and
// follows card/spec/card.sail.
#define QUEUE               0x40003000ull
#define QUEUE_EVENTS        (QUEUE + 0x00)  // read: bits below. Write QUEUE_FUNCTION_RESET to confirm it
#define QUEUE_CAN_START     1
#define QUEUE_RESET_UNITS   2      // the driver wrote reset_units while a command ran
#define QUEUE_FUNCTION_RESET 4     // PCIe reset: the command is void, nothing starts until confirmed
#define QUEUE_CLAIM         (QUEUE + 0x08)  // read: 1 if a command may start; the card is then busy
#define QUEUE_ENTRY         (QUEUE + 0x10)  // read: PCIe address of the command at ring_head
#define QUEUE_FINISH        (QUEUE + 0x18)  // write: error code, plus QUEUE_WAS_SIGNAL. Moves the head or stops
#define QUEUE_WAS_SIGNAL    0x100

// What the driver reads about this card. The firmware fills these in, then sets READY.
#define FACT_MEMORY_SIZE    (QUEUE + 0x40)
#define FACT_SIZES          (QUEUE + 0x48)
#define FACT_SEARCH_UNITS   (QUEUE + 0x50)
#define FACT_FEATURES       (QUEUE + 0x58)
#define FACT_CLOCK          (QUEUE + 0x60)
#define FACT_PLATFORM       (QUEUE + 0x68)
#define FACT_CARD_WINDOW    (QUEUE + 0x70)
#define FACT_READY          (QUEUE + 0x78)

// The search unit, as core 0 and core 1 hand work over.
#define SEARCH_GO           (QUEUE + 0x80)  // write: wakes core 1
#define SEARCH_DONE         (QUEUE + 0x88)  // core 1 writes 1 + error code. 0 from GO until then, 1 after a reset

#define SYSTEM_SRAM_BYTES   (QUEUE + 0xc0)
#define SYSTEM_RESET_UNITS  (QUEUE + 0xc8)  // write: stops both engines and restarts core 1

// Copy engines. Set source, target and bytes, then write GO. A copy is over when all its
// writes are confirmed. Addresses are the ones the cores use, or PCIe addresses.
#define DMA                 TS_MAP_DMA       // for core 0
#define STREAMER            TS_MAP_STREAMER  // for core 1: card memory to SRAM
#define ENGINE_SOURCE       0x00
#define ENGINE_TARGET       0x08
#define ENGINE_BYTES        0x10
#define ENGINE_GO           0x18   // write: flags
#define DMA_SOURCE_IS_PCIE  1
#define DMA_TARGET_IS_PCIE  2
#define ENGINE_STATUS       0x20
#define ENGINE_OK           0
#define ENGINE_BUSY         1
#define ENGINE_CARD_MEMORY  2      // memory error that could not be corrected
#define ENGINE_PCIE_READ    3      // nobody answered

// Only on the simulated card, for support_sim.c and test programs.
#define SIM                 0x60000000ull
#define SIM_MEMORY_BYTES    (SIM + 0x00)
#define SIM_WINDOW_BYTES    (SIM + 0x08)
#define SIM_STARTED         (SIM + 0x10)  // 1 once the pretended start-up time is over
#define SIM_MEMORY_ERRORS   (SIM + 0x18)
#define SIM_UART            (SIM + 0x20)  // write: one character
#define SIM_EXIT            (SIM + 0x28)  // ends a test program
#define SIM_FLASH           (SIM + 0x10000)
#define SIM_FLASH_BYTES     0x10000
#endif
