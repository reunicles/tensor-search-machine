// SPDX-License-Identifier: BSD-2-Clause
//
// The lab monitor: tests one part of the card at a time, typed over the UART. It replaces
// main.c on core 0. The search units run the same search.c, and ddr.c. It uses no PCIe link, so
// the card can lie on a desk with only its power and the USB cable.
//
// Every test ends with one line that starts with "pass", "FAIL" or "skip", for the lab's test
// runner. A wrong address in read or write does not end the monitor.
#include "base.h"
#include "chip.h"
#include "ddr.h"
#include "image.h"
#include "recorder.h"
#include "search.h"
#include "slow.h"
#include "support.h"

static uint64_t memory_bytes;             // 0 until card memory has started

#define MB (1ull << 20)

static uint64_t cycles(void) {
  uint64_t c;
  __asm__ volatile("rdcycle %0" : "=r"(c));
  return c;
}
static int same(const char *a, const char *b) {
  while (*a && *a == *b) a++, b++;
  return *a == *b;
}
static int start_memory(void) {
  return memory_bytes || chip_start_memory(&memory_bytes);
}
static int copy(uint64_t to, uint64_t from, uint64_t bytes) {
  uint64_t status;
  engine_start(TS_MAP_DMA, to, from, bytes, 0);
  while ((status = device_read(TS_ENGINE_STATUS(TS_MAP_DMA))) == TS_ENGINE_STATUS_BUSY) wait_for_event();
  return status == TS_ENGINE_STATUS_OK;
}

// ---- the tests: each returns "" if it passed, or a word on what failed ----

static uint64_t bad_address, bad_bits;    // what a failed memory test shows

static int check(volatile uint64_t *at, uint64_t want) {
  uint64_t got = *at;
  if (got == want) return 1;
  bad_address = (uint64_t)at;
  bad_bits = got ^ want;
  return 0;
}

// March C-: finds bits that are stuck, that change with a neighbour, and addresses that share
// a place. The program and its stacks are left out, the boot ROM has checked those.
static const char *test_sram(uint64_t argument) {
  (void)argument;
  volatile uint64_t *a = (uint64_t *)image_end;
  uint64_t n = (TS_MAP_SRAM + UNITS * device_read(TS_QUEUE_SRAM_BYTES) - (uint64_t)a) / 8;
  const char *wrong = "";
  for (int background = 0; background < 2 && !*wrong; background++) {
    uint64_t zero = background ? 0x5555555555555555 : 0, one = ~zero;
    wrong = "memory";
    for (uint64_t i = 0; i < n; i++) a[i] = zero;
    for (uint64_t i = 0; i < n; i++) { if (!check(&a[i], zero)) goto end; a[i] = one; }
    for (uint64_t i = 0; i < n; i++) { if (!check(&a[i], one)) goto end; a[i] = zero; }
    for (uint64_t i = n; i--;) { if (!check(&a[i], zero)) goto end; a[i] = one; }
    for (uint64_t i = n; i--;) { if (!check(&a[i], one)) goto end; a[i] = zero; }
    for (uint64_t i = 0; i < n; i++) if (!check(&a[i], zero)) goto end;
    wrong = "";
  }
  log_line("%u KB beside the monitor, every bit", n * 8 >> 10);
end:
  chip_reset_units();                  // this went over their stacks too
  return wrong;
}

// The units write a pattern with vector stores, then bring it back with their streamers, the
// path that searches use, and compare it. See ddr.c.
static const char *test_ddr(uint64_t megabytes) {
  if (!start_memory()) return "start-up of the memory";
  uint64_t begin = cycles(), before = chip_memory_errors();
  ddr_bytes = megabytes && megabytes < memory_bytes / MB ? megabytes * MB : memory_bytes;
  // One word at every power of two first, so that a dead address line shows even in a short test.
  volatile uint64_t *m = card_pointer(0);
  m[0] = 0;
  for (uint64_t at = 8; at < memory_bytes; at *= 2) m[at / 8] = at;
  for (uint64_t at = 8; at < memory_bytes; at *= 2) if (!check(&m[at / 8], at)) return "address lines";
  if (!check(m, 0)) return "address lines";

  for (ddr_turn = 0; ddr_turn < DDR_TURNS; ddr_turn++) {
    int error;
    units_start(ddr_job);
    while (!units_done(&error)) wait_for_event();
    for (uint32_t u = 0; u < UNITS; u++)
      if (ddr_wrong_bits[u]) {
        bad_address = ddr_wrong_address[u];
        bad_bits = ddr_wrong_bits[u];
        return "memory";
      }
    if (error) return "a streamer";
  }
  if (chip_memory_errors() != before) return "errors that could not be corrected";
  log_line("%u of %u MB in %u cycles", ddr_bytes / MB, memory_bytes / MB, cycles() - begin);
  return "";
}

static const char *test_copy(uint64_t argument) {
  static const uint32_t sizes[] = {1, 7, 64, 4095, 4097, 1 << 20};
  (void)argument;
  if (!start_memory()) return "start-up of the memory";
  volatile uint8_t *from = card_pointer(3), *to = card_pointer(8 * MB + 5);
  for (uint32_t s = 0; s < sizeof sizes / sizeof *sizes; s++) {
    uint32_t n = sizes[s], step = n > 8192 ? 61 : 1;      // of the large one, some bytes
    for (uint32_t i = 0; i < n; i += step) from[i] = (uint8_t)(i * 7 + s), to[i] = 0;
    to[-1] = to[n] = 0xa5;
    if (!copy((uint64_t)to, (uint64_t)from, n)) return "the DMA engine";
    for (uint32_t i = 0; i < n; i += step)
      if (to[i] != (uint8_t)(i * 7 + s)) {
        bad_address = (uint64_t)&to[i];
        bad_bits = to[i] ^ (uint8_t)(i * 7 + s);
        return "a copied byte";
      }
    if (to[-1] != 0xa5 || to[n] != 0xa5) return "a byte beside the copy";
  }
  return "";
}

enum { SEARCH_MOST_TICKS = 1000000000 };  // 10 s
static uint64_t search_end;
static int search_too_long(void) { return device_read(TS_TIMER_TIME) > search_end; }

// Two numbers in each row, so the answer can be checked by hand:
//   query rows (1, 0) and (0, 2)
//   item 0: (1, 1)          best matches 1 and 2, score 3
//   item 1: (3, 0) (0, 2)   best matches 3 and 4, score 7
//   item 2: (-1, 0)         best matches -1 and 0, score -1
//   item 3: (0, 5)          best matches 0 and 10, score 10
static const char *test_search(uint64_t argument) {
  static const _Float16 query[] = {1, 0, 0, 2}, rows[] = {1, 1, 3, 0, 0, 2, -1, 0, 0, 5};
  static const uint32_t counts[] = {1, 2, 1, 1}, query_rows = 2;
  static const int64_t want[] = {103, 101, 100};
  static const float want_scores[] = {10, 7, 3};
  enum { ROWS = 0, QUERY = 0x100, QUERY_ROWS = 0x200, ITEMS = 0x300, IDS = 0x400, SEGMENT = 0x500,
         RESULTS = 0x600, K = 3 };
  (void)argument;
  if (!start_memory()) return "start-up of the memory";
  copy_bytes(card_pointer(ROWS), rows, sizeof rows);
  copy_bytes(card_pointer(QUERY), query, sizeof query);
  copy_bytes(card_pointer(QUERY_ROWS), &query_rows, 4);
  uint64_t row = ROWS;
  for (uint32_t i = 0; i < 4; i++) {
    struct { uint64_t row; uint32_t rows, width; } item = {row, counts[i], 2};
    int64_t id = 100 + i;
    copy_bytes(card_pointer(ITEMS + i * sizeof item), &item, sizeof item);
    copy_bytes(card_pointer(IDS + 8 * i), &id, 8);
    row += 4 * counts[i];
  }
  ts_segment segment = {.items = ITEMS, .ids = IDS, .count = 4};
  copy_bytes(card_pointer(SEGMENT), &segment, sizeof segment);
  ts_command command = {.op = TS_CMD_SEARCH, .k = K, .target = RESULTS, .source = QUERY,
                        .bytes = 4, .segments = SEGMENT, .segment_count = 1,
                        .query_count = 1, .query_rows = QUERY_ROWS};
  search_end = device_read(TS_TIMER_TIME) + SEARCH_MOST_TICKS;
  int error = run_search(&command, memory_bytes, search_too_long);
  if (error == SEARCH_STOPPED) {
    chip_reset_units();
    return "no answer from the search units";
  }
  if (error) return "the search ended with an error";
  int64_t *ids = card_pointer(RESULTS);
  float *scores = card_pointer(RESULTS + 8 * K);
  for (uint32_t i = 0; i < K; i++)
    if (ids[i] != want[i] || scores[i] != want_scores[i]) return "a wrong answer";
  return "";
}

static const char *test_flash(uint64_t argument) {
  static uint8_t part[1024], back[1024];
  static const char *const names[] = {"", "main", "backup", "monitor"};
  int bad = 0;
  (void)argument;
  uint32_t id = flash_id();
  log_line("chip %x", (uint64_t)id);
  if (!id || id == 0xffffff) return "no flash chip answers";
  for (int from = FROM_MAIN; from <= FROM_MONITOR; from++) {
    image_header h;
    uint32_t place = flash_place(from), check = 0;
    int good = flash_read(place, &h, sizeof h) && image_header_good(&h);
    for (uint32_t at = 0, n; good && at < h.bytes; at += n) {
      n = h.bytes - at < sizeof part ? h.bytes - at : (uint32_t)sizeof part;
      good = flash_read(place + sizeof h + at, part, n);
      check = crc32(check, part, n);
    }
    good = good && check == h.check;
    log_line("%s copy: %s", names[from], good ? "good" : "damaged or missing");
    bad += !good;
  }
  for (uint32_t turn = 0; turn < 2; turn++) {
    for (uint32_t i = 0; i < sizeof part; i++) part[i] = (uint8_t)(i * 13 + (i >> 8)) ^ (turn ? 0xff : 0);
    if (!flash_write(FLASH_SCRATCH, part, sizeof part) ||
        !flash_read(FLASH_SCRATCH, back, sizeof back)) return "erase and write";
    for (uint32_t i = 0; i < sizeof part; i++) if (part[i] != back[i]) return "erase and write";
  }
  return bad ? "a damaged copy" : "";
}

// Needs a wire between trigger out and trigger in.
static const char *test_pins(uint64_t argument) {
  (void)argument;
  for (uint32_t i = 0; i < 4; i++) {
    pins_write(PIN_TRIGGER_OUT, i % 2 ? PIN_TRIGGER_OUT : 0);
    for (int wait = 0; wait < 100; wait++) __asm__ volatile("");
    uint32_t in = pins_read();
    if (!(in & PIN_TRIGGER_IN) != !(i % 2)) return "trigger in does not follow trigger out";
  }
  log_line("levels %x", (uint64_t)pins_read());
  return "";
}

static const char *test_sensors(uint64_t argument) {
  int celsius, millivolts;
  (void)argument;
  if (!chip_read_sensors(&celsius, &millivolts)) return "no answer";
  log_line("%u C, %u mV", (uint64_t)celsius, (uint64_t)millivolts);
  return celsius > 0 && celsius < 95 ? "" : "temperature";
}

static const char *test_clock(uint64_t argument) {
  uint32_t khz, measured;
  (void)argument;
  if (!chip_start_clocks(&khz)) return "no lock";
  measured = device_read32(TS_SYSTEM_CLOCK_MEASURED);
  log_line("set to %u kHz, measured %u kHz", (uint64_t)khz, (uint64_t)measured);
  return measured > khz - khz / 100 && measured < khz + khz / 100 ? "" : "wrong speed";
}

// ---- the command line ----

static const struct {
  const char *name, *help;
  const char *(*run)(uint64_t);
} tests[] = {
  {"pins", "needs a wire from trigger out to trigger in", test_pins},
  {"clock", "starts the clock generator and measures it", test_clock},
  {"sensors", "temperature and voltage", test_sensors},
  {"flash", "checks the three programs, then writes the scratch sector", test_flash},
  {"sram", "every bit beside the monitor", test_sram},
  {"ddr", "MB, or 0 for all of card memory. Overwrites it", test_ddr},
  {"copy", "the DMA engine, card memory to card memory", test_copy},
  {"search", "one small search with a known answer", test_search},
};
enum { TESTS = sizeof tests / sizeof *tests };

static void run_test(uint32_t i, uint64_t argument) {
  bad_bits = 0;
  const char *wrong = tests[i].run(argument);
  if (!*wrong) log_line("pass %s", tests[i].name);
  else if (bad_bits) log_line("FAIL %s: %s, address %x, wrong bits %x", tests[i].name, wrong, bad_address, bad_bits);
  else log_line("FAIL %s: %s", tests[i].name, wrong);
}

// Registers below the card's own ones are 32 bits wide, except the timer's. All else is read as 64.
static int is_32_bits(uint64_t address) {
  return address < TS_MAP_CARD_REGISTERS && address - TS_MAP_TIMER >= TS_MAP_TIMER_BYTES;
}
static uint64_t read_address(uint64_t address) {
  return is_32_bits(address) ? device_read32(address) : device_read(address);
}
static void write_address(uint64_t address, uint64_t value) {
  if (is_32_bits(address)) device_write32(address, (uint32_t)value);
  else device_write(address, value);
}

// Decimal, or hexadecimal after 0x.
static int number(const char *word, uint64_t *value) {
  uint64_t base = 10;
  if (word[0] == '0' && word[1] == 'x') base = 16, word += 2;
  if (!*word) return 0;
  for (*value = 0; *word; word++) {
    uint64_t digit = *word >= '0' && *word <= '9' ? (uint64_t)(*word - '0') :
                     *word >= 'a' && *word <= 'f' ? (uint64_t)(*word - 'a' + 10) : 99;
    if (digit >= base) return 0;
    *value = *value * base + digit;
  }
  return 1;
}

static void run_line(char *line) {
  char *word[3] = {line, line, line};
  uint32_t words = 0;
  uint64_t value[3] = {0};
  for (char *p = line; *p; p++) {
    if (*p == ' ') { *p = 0; continue; }
    if (p != line && p[-1]) continue;
    if (words == 3) { log_line("too many words"); return; }
    word[words++] = p;
  }
  if (!words) return;
  for (uint32_t i = 1; i < words; i++)
    if (!number(word[i], &value[i])) { log_line("%s is not a number", word[i]); return; }

  for (uint32_t i = 0; i < TESTS; i++)
    if (same(word[0], tests[i].name) && words <= 2) { run_test(i, value[1]); return; }
  if (same(word[0], "all")) {
    for (uint32_t i = 0; i < TESTS; i++) run_test(i, 16);
  } else if (same(word[0], "trace") && words == 1) {
    recorder_print();
  } else if (same(word[0], "crash") && words == 1) {
    if (!recorder_print_saved()) log_line("no crash is saved");
  } else if (same(word[0], "forget") && words == 1) {
    log_line(recorder_forget() ? "erased" : "FAIL: the flash");
  } else if (same(word[0], "read") && words >= 2) {
    uint64_t step = is_32_bits(value[1]) ? 4 : 8, n = words == 3 ? value[2] : 1;
    for (uint64_t i = 0; i < n; i++)
      log_line("%x: %x", value[1] + i * step, read_address(value[1] + i * step));
  } else if (same(word[0], "write") && words == 3) {
    write_address(value[1], value[2]);
    log_line("%x: %x", value[1], read_address(value[1]));
  } else {
    for (uint32_t i = 0; i < TESTS; i++) log_line("%s    %s", tests[i].name, tests[i].help);
    log_line("all    every test above, ddr with 16 MB");
    log_line("trace    the last events in the chip, for recorder.py. Stops the recorder");
    log_line("crash    the same for the crash saved in the flash. forget    erases it");
    log_line("read ADDRESS [COUNT], write ADDRESS VALUE    0x for hexadecimal");
  }
}

__attribute__((noreturn)) static void read_and_run(void) {
  static char line[80];
  for (;;) {
    uint32_t n = 0;
    int c;
    uart_put('>');
    uart_put(' ');
    for (;;) {
      while ((c = uart_get()) < 0) wait_for_event();
      if (c == '\r' || c == '\n') break;
      if ((c == 8 || c == 127) && n) { n--; uart_put(8); uart_put(' '); uart_put(8); }
      if (c < ' ' || c > '~' || n == sizeof line - 1) continue;
      line[n++] = (char)c;
      uart_put((char)c);
    }
    line[n] = 0;
    uart_put('\n');
    run_line(line);
  }
}

// A wrong address in read or write ends up here, with a fresh stack.
void after_trap(uint64_t core) {
  if (core) return;
  log_line("FAIL: that stopped the command");
  read_and_run();
}

int main(void) {
  slow_start();
  events_enable(TS_EVENTS_CORE_ENABLE_BITS_MASK);
  log_line("tensor search lab monitor 2. Type help");
  read_and_run();
}
