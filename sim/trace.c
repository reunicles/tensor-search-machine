// SPDX-License-Identifier: BSD-2-Clause
#include "trace.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static FILE *file;
static uint64_t begin;
static char last_read[128];            // the read in the last line, whose end is not written yet
static uint64_t again;

static uint64_t nanoseconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

static void end_line(void) {
  if (!*last_read) return;
  if (again) fprintf(file, " again %" PRIu64, again);
  fputc('\n', file);
  *last_read = 0;
  again = 0;
}
static void start_line(void) {
  end_line();
  fprintf(file, "%" PRIu64 " ", nanoseconds() - begin);
}

int trace_open(const char *path) {
  file = fopen(path, "w");
  begin = nanoseconds();
  if (file) fprintf(file, "# tensor-search trace 1\n# source simulated card\n");
  return file != NULL;
}

void trace_access(const char *who, const char *space, int write, uint64_t address, int bytes,
                  uint64_t value, int trap) {
  char event[sizeof last_read];
  if (!file) return;
  int n = snprintf(event, sizeof event, "%s %c %s 0x%" PRIx64 " %d ", who, write ? 'w' : 'r', space, address, bytes);
  if (trap) snprintf(event + n, sizeof event - (size_t)n, "trap");
  else snprintf(event + n, sizeof event - (size_t)n, "0x%" PRIx64, value);
  if (!write && !strcmp(event, last_read)) { again++; return; }
  start_line();
  fputs(event, file);
  if (write) fputc('\n', file); else strcpy(last_read, event);
}

void trace_command(uint32_t slot, const void *command) {
  const uint8_t *p = command;
  if (!file) return;
  start_line();
  fprintf(file, "dma command %" PRIu32 " ", slot);
  for (int i = 0; i < 64; i++) fprintf(file, "%02x", p[i]);
  fputc('\n', file);
}

void trace_done(int unit, uint32_t status) {
  if (!file) return;
  start_line();
  if (unit < 0) fprintf(file, "dma done %" PRIu32 "\n", status);
  else fprintf(file, "streamer%d done %" PRIu32 "\n", unit, status);
}

void trace_interrupt(void) {
  if (!file) return;
  start_line();
  fputs("chip interrupt\n", file);
}

void trace_reset(const char *kind) {
  if (!file) return;
  start_line();
  fprintf(file, "chip reset %s\n", kind);
}

void trace_remark(const char *format, ...) {
  va_list args;
  if (!file) return;
  end_line();
  fputs("# ", file);
  va_start(args, format);
  vfprintf(file, format, args);
  va_end(args);
  fputc('\n', file);
}

void trace_flush(void) {
  if (!file) return;
  end_line();
  fflush(file);
}
