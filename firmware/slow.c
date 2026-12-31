// SPDX-License-Identifier: BSD-2-Clause
#include "slow.h"
#include "base.h"

#define get device_read32
#define set device_write32

void slow_start(void) {
  set(TS_UART_CTRL, (uint32_t)(((uint64_t)UART_BAUD << 20) / SLOW_CLOCK_HZ) << TS_UART_CTRL_NCO_SHIFT |
                 TS_UART_CTRL_TX_MASK | TS_UART_CTRL_RX_MASK);
  set(TS_UART_INTR_ENABLE, TS_UART_INTR_ENABLE_RX_WATERMARK_MASK);   // an event for each character
  set(TS_SPI_FLASH_ERROR_STATUS, ~0u);
  set(TS_SPI_FLASH_CSID, 0);
  set(TS_SPI_FLASH_CONFIGOPTS, 1);                     // 100 MHz / (2 * (1 + 1)) = 25 MHz, mode 0
  set(TS_SPI_FLASH_CONTROL, TS_SPI_FLASH_CONTROL_SPIEN_MASK | TS_SPI_FLASH_CONTROL_OUTPUT_EN_MASK);
}

// ---- UART and pins ----

void uart_put(char c) {
  while (get(TS_UART_STATUS) & TS_UART_STATUS_TXFULL_MASK) {}
  set(TS_UART_WDATA, (uint8_t)c);
}
int uart_get(void) { return get(TS_UART_STATUS) & TS_UART_STATUS_RXEMPTY_MASK ? -1 : (int)(get(TS_UART_RDATA) & 0xff); }

uint32_t pins_read(void) { return get(TS_GPIO_DATA_IN); }
void pins_write(uint32_t mask, uint32_t value) {
  set(TS_GPIO_DIRECT_OUT, (get(TS_GPIO_DIRECT_OUT) & ~mask) | (value & mask));
  set(TS_GPIO_DIRECT_OE, get(TS_GPIO_DIRECT_OE) | mask);
}

// ---- flash: the commands that all common SPI flash chips share ----

enum { READ = 0x03, WRITE_PAGE = 0x02, READ_STATUS = 0x05, WRITE_ENABLE = 0x06, ERASE_SECTOR = 0x20,
       READ_ID = 0x9f, STATUS_BUSY = 1 };

static void segment(uint32_t bytes, uint32_t flags) {
  while (!(get(TS_SPI_FLASH_STATUS) & TS_SPI_FLASH_STATUS_READY_MASK)) {}
  set(TS_SPI_FLASH_COMMAND, (bytes - 1) << TS_SPI_FLASH_COMMAND_LEN_SHIFT | flags);
}
static void send(const void *from, uint32_t n, uint32_t flags) {
  const uint8_t *p = from;
  segment(n, SPI_SEND | flags);
  for (uint32_t i = 0; i < n; i += 4) {
    uint32_t word = 0;
    for (uint32_t j = 0; j < 4 && i + j < n; j++) word |= (uint32_t)p[i + j] << 8 * j;
    while (get(TS_SPI_FLASH_STATUS) & TS_SPI_FLASH_STATUS_TXFULL_MASK) {}
    set(TS_SPI_FLASH_TXDATA, word);
  }
}
// Whole words where possible, because the boot ROM has little time.
static void receive(void *to, uint32_t n) {
  uint8_t *p = to;
  segment(n, SPI_RECEIVE);
  for (uint32_t i = 0; i < n; i += 4) {
    while (get(TS_SPI_FLASH_STATUS) & TS_SPI_FLASH_STATUS_RXEMPTY_MASK) {}
    uint32_t word = get(TS_SPI_FLASH_RXDATA);
    if (n - i >= 4 && (uintptr_t)(p + i) % 4 == 0) { *(uint32_t *)(void *)(p + i) = word; continue; }
    for (uint32_t j = 0; j < 4 && i + j < n; j++) p[i + j] = (uint8_t)(word >> 8 * j);
  }
}
static void send_address(uint8_t command, uint32_t at, uint32_t flags) {
  uint8_t bytes[4] = {command, (uint8_t)(at >> 16), (uint8_t)(at >> 8), (uint8_t)at};
  send(bytes, 4, flags);
}
static void send_command(uint8_t command, uint32_t flags) { send(&command, 1, flags); }

static int finish_write(void) {
  uint8_t status = STATUS_BUSY;
  // A sector takes up to 400 ms to erase, and one question about 1 us.
  for (uint32_t tries = 0; tries < 2000000 && status & STATUS_BUSY; tries++) {
    send_command(READ_STATUS, TS_SPI_FLASH_COMMAND_CSAAT_MASK);
    receive(&status, 1);
  }
  return !(status & STATUS_BUSY);
}

uint32_t flash_id(void) {
  uint8_t id[3];
  send_command(READ_ID, TS_SPI_FLASH_COMMAND_CSAAT_MASK);
  receive(id, 3);
  return (uint32_t)id[0] << 16 | (uint32_t)id[1] << 8 | id[2];
}

int flash_read(uint32_t at, void *to, uint32_t n) {
  if (at > FLASH_BYTES || n > FLASH_BYTES - at) return 0;
  if (!n) return 1;
  send_address(READ, at, TS_SPI_FLASH_COMMAND_CSAAT_MASK);
  receive(to, n);
  return get(TS_SPI_FLASH_ERROR_STATUS) == 0;
}

int flash_write(uint32_t at, const void *from, uint32_t n) {
  const uint8_t *p = from;
  if (at % FLASH_SECTOR || at > FLASH_BYTES || n > FLASH_BYTES - at) return 0;
  for (uint32_t done = 0; done < n; done += FLASH_PAGE) {
    uint32_t part = n - done < FLASH_PAGE ? n - done : FLASH_PAGE;
    if (done % FLASH_SECTOR == 0) {
      send_command(WRITE_ENABLE, 0);
      send_address(ERASE_SECTOR, at + done, 0);
      if (!finish_write()) return 0;
    }
    send_command(WRITE_ENABLE, 0);
    send_address(WRITE_PAGE, at + done, TS_SPI_FLASH_COMMAND_CSAAT_MASK);
    send(p + done, part, 0);
    if (!finish_write()) return 0;
  }
  for (uint32_t done = 0; done < n; done += 64) {
    uint8_t back[64];
    uint32_t part = n - done < 64 ? n - done : 64;
    if (!flash_read(at + done, back, part)) return 0;
    for (uint32_t i = 0; i < part; i++) if (back[i] != p[done + i]) return 0;
  }
  return 1;
}
