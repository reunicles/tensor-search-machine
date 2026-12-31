// SPDX-License-Identifier: BSD-2-Clause
#include <zephyr/device.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/storage/flash_map.h>
#include <string.h>
#include "../../firmware/image.h"          // the format of the chip's programs, and crc32()
#include "board.h"
#include "flash.h"

#define MCUBOOT_MAGIC 0x96f3b83d           // the first word of a program for this controller

static const struct { const char *name; uint32_t place, room; } targets[] = {
  {"main", FLASH_MAIN, FLASH_BACKUP - FLASH_MAIN},
  {"backup", FLASH_BACKUP, FLASH_MONITOR - FLASH_BACKUP},
  {"monitor", FLASH_MONITOR, FLASH_CRASH - FLASH_MONITOR},
  {"controller", 0, PARTITION_SIZE(slot1_partition) - 0x6000},   // MCUboot needs the rest
};
enum { MAIN, BACKUP, MONITOR, CONTROLLER, TARGETS };

static const struct device *const chip_flash = DEVICE_DT_GET(DT_NODELABEL(chip_flash));
static uint8_t sector[FLASH_SECTOR] __aligned(4);
static uint32_t target = TARGETS, total, got;

static int find(const char *name) {
  uint32_t t = 0;
  while (t < TARGETS && strcmp(name, targets[t].name)) t++;
  return t;
}

// ---- both flashes ----

static const struct device *device_of(uint32_t t) {
  return t == CONTROLLER ? PARTITION_DEVICE(slot1_partition) : chip_flash;
}
static uint32_t place_of(uint32_t t) {
  return t == CONTROLLER ? PARTITION_OFFSET(slot1_partition) : targets[t].place;
}
static int read(uint32_t t, uint32_t at, void *to, uint32_t n) { return flash_read(device_of(t), place_of(t) + at, to, n); }

// The chip's flash has no power before the supplies are on, so its driver starts only here.
static const char *connect(uint32_t t) {
  if (t == CONTROLLER) return NULL;
  if (!board_chip_is_held()) return "the chip has to be on and held, see `hold`";
  if (!device_is_ready(chip_flash) && device_init(chip_flash)) return "the chip's flash does not answer";
  return NULL;
}

// ---- the chip's programs ----

static const char *check(uint32_t t, uint32_t *version) {
  image_header h;
  uint8_t part[256];
  uint32_t sum = 0;
  if (read(t, 0, &h, sizeof h)) return "cannot be read";
  if (!image_header_good(&h)) return "has no good header";
  for (uint32_t at = 0, n; at < h.bytes; at += n) {
    n = MIN(h.bytes - at, sizeof part);
    if (read(t, sizeof h + at, part, n)) return "cannot be read";
    sum = crc32(sum, part, n);
  }
  if (sum != h.check) return "is damaged";
  if (version) *version = h.version;
  return NULL;
}

const char *flash_check(const char *name, uint32_t *version) {
  uint32_t t = find(name);
  if (t >= CONTROLLER) return "is not a program of the chip";
  const char *wrong = connect(t);
  return wrong ? wrong : check(t, version);
}

// ---- writing ----

const char *flash_begin(const char *name, uint32_t bytes) {
  uint32_t t = find(name);
  const char *wrong;
  target = TARGETS;
  if (t == TARGETS) return "the target is main, backup, monitor or controller";
  if (bytes < sizeof(image_header) || bytes > targets[t].room) return "wrong size";
  if ((wrong = connect(t))) return wrong;
  // One of the two copies that can start the chip stays good, whatever happens now.
  if ((t == MAIN && !check(MAIN, NULL) && check(BACKUP, NULL)) ||
      (t == BACKUP && !check(BACKUP, NULL) && check(MAIN, NULL)))
    return "this is the last good copy. Write the other one first";
  if (t == CONTROLLER) {
    // The other half holds the program to go back to, until this one has proven itself.
    if (!boot_is_img_confirmed()) return "this version has to run for 10 seconds first";
    if (flash_erase(device_of(t), place_of(t), PARTITION_SIZE(slot1_partition))) return "cannot be erased";
  }
  target = t;
  total = bytes;
  got = 0;
  return NULL;
}

// Looks at the first sector before anything is erased.
static const char *first_look(void) {
  if (target == CONTROLLER) return *(uint32_t *)(void *)sector == MCUBOOT_MAGIC ? NULL : "not a program for this controller";
  const image_header *h = (const image_header *)(void *)sector;
  if (!image_header_good(h) || h->bytes + sizeof *h != total) return "not a program for the chip";
  if (target != MONITOR && h->bytes > IMAGE_MOST_IN_FLASH) return "too large to start PCIe in time";
  return NULL;
}

static const char *store(void) {
  uint32_t n = got % FLASH_SECTOR ? got % FLASH_SECTOR : FLASH_SECTOR, at = got - n;
  const char *wrong = connect(target);
  if (!wrong && !at) wrong = first_look();
  if (wrong) return wrong;
  const struct device *d = device_of(target);
  uint32_t place = place_of(target) + at;
  memset(sector + n, 0xff, sizeof sector - n);
  if (target != CONTROLLER && flash_erase(d, place, FLASH_SECTOR)) return "cannot be erased";
  if (flash_write(d, place, sector, ROUND_UP(n, flash_get_write_block_size(d)))) return "cannot be written";
  return NULL;
}

const char *flash_data(uint32_t place, const uint8_t *data, uint32_t n) {
  if (target == TARGETS) return "nothing is being written, see `write`";
  if (place + n == got) return NULL;
  if (place != got) return "not the next bytes";
  if (n > total - got) { target = TARGETS; return "more bytes than announced"; }
  while (n) {
    uint32_t at = got % FLASH_SECTOR, part = MIN(n, FLASH_SECTOR - at);
    memcpy(sector + at, data, part);
    got += part; data += part; n -= part;
    if (got % FLASH_SECTOR == 0 || got == total) {
      const char *wrong = store();
      if (wrong) { target = TARGETS; return wrong; }
    }
  }
  return NULL;
}

const char *flash_end(uint32_t expected) {
  uint32_t t = target, sum = 0;
  uint8_t part[256];
  const char *wrong;
  if (t == TARGETS) return "nothing is being written, see `write`";
  target = TARGETS;
  if (got != total) return "bytes are missing";
  if ((wrong = connect(t))) return wrong;
  for (uint32_t at = 0, n; at < total; at += n) {
    n = MIN(total - at, sizeof part);
    if (read(t, at, part, n)) return "cannot be read";
    sum = crc32(sum, part, n);
  }
  if (sum != expected) return "the flash does not hold what was sent";
  if (t == CONTROLLER) return boot_request_upgrade(BOOT_UPGRADE_TEST) ? "cannot be marked for the next start" : NULL;
  return check(t, NULL);
}
