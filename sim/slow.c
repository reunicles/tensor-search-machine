// SPDX-License-Identifier: BSD-2-Clause
//
// UART, pins and SPI flash of the simulated card, with the registers of the OpenTitan blocks
// as far as firmware/slow.c uses them, and a common 2 MB flash chip behind the SPI block.
// Whatever the real blocks would refuse ends the simulation with a message, because it is an
// error in the firmware.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include "../firmware/slow.h"
#include "slow.h"

static void refuse(const char *what) {
  fprintf(stderr, "card: the firmware used %s wrongly\n", what);
  exit(1);
}

// ---- UART: a terminal or serial port, or else lines on stderr ----

static struct {
  int fd;
  uint32_t control, interrupts;
  uint64_t sent;
  uint8_t waiting[64];         // typed, not yet read
  uint32_t first, count;
} uart = {.fd = -1};

int slow_poll(void) {
  uint8_t c;
  int any = 0;
  while (uart.fd >= 0 && uart.count < sizeof uart.waiting && read(uart.fd, &c, 1) == 1) {
    uart.waiting[(uart.first + uart.count++) % sizeof uart.waiting] = c;
    any = 1;
  }
  return any && uart.interrupts & TS_UART_INTR_ENABLE_RX_WATERMARK_MASK;
}
static void uart_send(char c) {
  static char line[200];
  static size_t n;
  if (!(uart.control & TS_UART_CTRL_TX_MASK)) refuse("the UART");
  uart.sent++;
  if (uart.fd >= 0) {
    while (write(uart.fd, &c, 1) < 0 && (errno == EAGAIN || errno == EINTR)) usleep(1000);
    return;
  }
  if (c != '\n' && n < sizeof line) line[n++] = c;
  if (c == '\n') { fprintf(stderr, "firmware: %.*s\n", (int)n, line); n = 0; }
}

// ---- pins: trigger out is wired to trigger in ----

static struct { uint32_t in, out, enable; } pins;
static uint32_t pin_levels(void) {
  uint32_t level = (pins.in & ~pins.enable) | (pins.out & pins.enable);
  return (level & ~(uint32_t)PIN_TRIGGER_IN) | (level & PIN_TRIGGER_OUT ? PIN_TRIGGER_IN : 0);
}

// ---- flash chip: one byte in, one byte out ----

static struct {
  uint8_t *data, command;
  uint32_t address, position;  // bytes since it was selected
  uint64_t sent;               // bytes read from it so far
  int may_write, busy;         // busy: this many more questions until it is done
  uint8_t page[FLASH_PAGE];    // the bytes of a page write
  uint32_t page_bytes;
} flash;

static uint8_t flash_byte(uint8_t in) {
  uint32_t p = flash.position++;
  if (!p) {
    flash.command = in;
    flash.address = 0;
    if (flash.busy && in != 0x05) refuse("the flash, which was still busy,");
    return 0xff;
  }
  if (flash.command == 0x9f) return p <= 3 ? (uint8_t[]){0xef, 0x40, 0x15}[p - 1] : 0xff;
  if (flash.command == 0x05) {
    uint8_t status = (uint8_t)((flash.busy ? 1 : 0) | (flash.may_write ? 2 : 0));
    if (flash.busy) flash.busy--;
    return status;
  }
  if (p <= 3) { flash.address = (flash.address << 8 | in) % FLASH_BYTES; return 0xff; }
  if (flash.command == 0x03) { flash.sent++; return flash.data[(flash.address + p - 4) % FLASH_BYTES]; }
  if (flash.command == 0x02) flash.page[flash.page_bytes++ % FLASH_PAGE] = in;
  return 0xff;
}
// The chip acts on a write or erase when it is no longer selected.
static void flash_deselect(void) {
  int complete = flash.position == 4, writes = flash.command == 0x02 || flash.command == 0x20;
  if (flash.command == 0x06) flash.may_write = 1;
  if (writes && !flash.may_write) refuse("the flash, without a write enable,");
  if (flash.command == 0x02) {
    uint32_t page = flash.address / FLASH_PAGE * FLASH_PAGE;
    if (flash.page_bytes > FLASH_PAGE) refuse("a flash page");
    for (uint32_t i = 0; i < flash.page_bytes; i++)      // can only turn ones into zeros
      flash.data[page + (flash.address + i) % FLASH_PAGE] &= flash.page[i];
  }
  if (flash.command == 0x20 && complete)
    memset(flash.data + flash.address / FLASH_SECTOR * FLASH_SECTOR, 0xff, FLASH_SECTOR);
  if (writes) flash.may_write = 0, flash.busy = 3;
  flash.position = flash.page_bytes = 0;
}

// ---- SPI block: queues of words in both directions, and of segments ----

enum { TX_WORDS = 72, RX_WORDS = 64, SEGMENTS = 4 };
static struct {
  uint32_t control, config, chip, errors;
  uint32_t tx[TX_WORDS], tx_first, tx_count, rx[RX_WORDS], rx_first, rx_count;
  uint32_t segment[SEGMENTS], segments, done;            // done: bytes of the first segment
} spi;

static void spi_run(void) {
  while (spi.segments) {
    uint32_t s = spi.segment[0], length = (s >> TS_SPI_FLASH_COMMAND_LEN_SHIFT) + 1;
    int send = (s & 3 << 3) == SPI_SEND;
    if (send ? !spi.tx_count : spi.rx_count == RX_WORDS) return;       // waits for the firmware
    uint32_t word = send ? spi.tx[spi.tx_first] : 0;
    for (int i = 0; i < 4 && spi.done < length; i++, spi.done++) {
      uint8_t out = flash_byte(send ? (uint8_t)(word >> 8 * i) : 0);
      if (!send) word |= (uint32_t)out << 8 * i;
    }
    if (send) {
      spi.tx_first = (spi.tx_first + 1) % TX_WORDS;
      spi.tx_count--;
    } else {
      spi.rx[(spi.rx_first + spi.rx_count++) % RX_WORDS] = word;
    }
    if (spi.done < length) continue;
    if (!(s & TS_SPI_FLASH_COMMAND_CSAAT_MASK)) flash_deselect();
    spi.done = 0;
    memmove(spi.segment, spi.segment + 1, --spi.segments * sizeof *spi.segment);
  }
}

// ---- registers ----

int slow_read(uint64_t address, uint64_t *value) {
  *value = 0;
  switch (address) {
  case TS_UART_INTR_ENABLE: *value = uart.interrupts; return 1;
  case TS_UART_CTRL: *value = uart.control; return 1;
  case TS_UART_STATUS: *value = uart.count ? 0 : TS_UART_STATUS_RXEMPTY_MASK; return 1;
  case TS_UART_RDATA:
    if (!uart.count) refuse("the UART");
    *value = uart.waiting[uart.first];
    uart.first = (uart.first + 1) % sizeof uart.waiting;
    uart.count--;
    return 1;
  case TS_GPIO_DATA_IN: *value = pin_levels(); return 1;
  case TS_GPIO_DIRECT_OUT: *value = pins.out; return 1;
  case TS_GPIO_DIRECT_OE: *value = pins.enable; return 1;
  case TS_SPI_FLASH_CONTROL: *value = spi.control; return 1;
  case TS_SPI_FLASH_STATUS:
    *value = (spi.segments < SEGMENTS ? TS_SPI_FLASH_STATUS_READY_MASK : 0) | (spi.segments ? TS_SPI_FLASH_STATUS_ACTIVE_MASK : 0) |
             (spi.tx_count == TX_WORDS ? TS_SPI_FLASH_STATUS_TXFULL_MASK : 0) | (spi.rx_count ? 0 : TS_SPI_FLASH_STATUS_RXEMPTY_MASK);
    return 1;
  case TS_SPI_FLASH_CONFIGOPTS: *value = spi.config; return 1;
  case TS_SPI_FLASH_CSID: *value = spi.chip; return 1;
  case TS_SPI_FLASH_ERROR_STATUS: *value = spi.errors; return 1;
  case TS_SPI_FLASH_RXDATA:
    if (!spi.rx_count) refuse("the SPI block");
    *value = spi.rx[spi.rx_first];
    spi.rx_first = (spi.rx_first + 1) % RX_WORDS;
    spi.rx_count--;
    spi_run();
    return 1;
  }
  return 0;
}

int slow_write(uint64_t address, uint32_t value) {
  switch (address) {
  case TS_UART_INTR_ENABLE: uart.interrupts = value; return 1;
  case TS_UART_CTRL: uart.control = value; return 1;
  case TS_UART_WDATA: uart_send((char)value); return 1;
  case TS_GPIO_DIRECT_OUT: pins.out = value; return 1;
  case TS_GPIO_DIRECT_OE: pins.enable = value; return 1;
  case TS_SPI_FLASH_CONTROL: spi.control = value; return 1;
  case TS_SPI_FLASH_CONFIGOPTS: spi.config = value; return 1;
  case TS_SPI_FLASH_CSID: spi.chip = value; return 1;
  case TS_SPI_FLASH_ERROR_STATUS: spi.errors &= ~value; return 1;
  case TS_SPI_FLASH_COMMAND: {
    uint32_t direction = value & 3 << 3;
    if (spi.control != (TS_SPI_FLASH_CONTROL_SPIEN_MASK | TS_SPI_FLASH_CONTROL_OUTPUT_EN_MASK) || spi.chip || value & 6 ||
        spi.segments == SEGMENTS || (direction != SPI_SEND && direction != SPI_RECEIVE))
      refuse("the SPI block");
    spi.segment[spi.segments++] = value;
    spi_run();
    return 1;
  }
  case TS_SPI_FLASH_TXDATA:
    if (spi.tx_count == TX_WORDS) refuse("the SPI block");
    spi.tx[(spi.tx_first + spi.tx_count++) % TX_WORDS] = value;
    spi_run();
    return 1;
  }
  return 0;
}

uint64_t slow_flash_bytes(void) { return flash.sent; }
uint64_t slow_characters(void) { return uart.sent; }

void slow_open(const char *uart_path, const char *flash_path, uint32_t levels) {
  pins.in = levels;
  if (uart_path) {
    struct termios t;
    uart.fd = open(uart_path, O_RDWR | O_NONBLOCK | O_NOCTTY);
    if (uart.fd < 0) { perror(uart_path); exit(1); }
    if (!tcgetattr(uart.fd, &t)) { cfmakeraw(&t); tcsetattr(uart.fd, TCSANOW, &t); }
  }
  int fd = flash_path ? open(flash_path, O_RDWR) : -1;
  struct stat s;
  if (flash_path && (fd < 0 || fstat(fd, &s) || s.st_size != FLASH_BYTES)) {
    fprintf(stderr, "card: %s is not a flash image\n", flash_path);
    exit(1);
  }
  flash.data = mmap(NULL, FLASH_BYTES, PROT_READ | PROT_WRITE,
                    fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED, fd, 0);
  if (flash.data == MAP_FAILED) { perror("flash"); exit(1); }
  if (fd < 0) memset(flash.data, 0xff, FLASH_BYTES);
}
