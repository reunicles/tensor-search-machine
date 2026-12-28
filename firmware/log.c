// SPDX-License-Identifier: BSD-2-Clause
#include <stdarg.h>
#include "base.h"
#include "support.h"

static void put_number(uint64_t v, unsigned base) {
  char digits[20];
  int n = 0;
  do digits[n++] = "0123456789abcdef"[v % base]; while (v /= base);
  while (n) support_log(digits[--n]);
}

void log_line(const char *format, ...) {
  va_list args;
  va_start(args, format);
  for (const char *p = format; *p; p++) {
    if (*p != '%') { support_log(*p); continue; }
    switch (*++p) {
    case 's': for (const char *s = va_arg(args, const char *); *s; s++) support_log(*s); break;
    case 'u': put_number(va_arg(args, uint64_t), 10); break;
    case 'x': put_number(va_arg(args, uint64_t), 16); break;
    }
  }
  va_end(args);
  support_log('\n');
}

void report_trap(uint64_t core, uint64_t cause, uint64_t at, uint64_t value) {
  log_line("core %u stopped: trap %u at %x, value %x", core, cause, at, value);
}

__attribute__((weak)) void after_trap(uint64_t core) { (void)core; }
