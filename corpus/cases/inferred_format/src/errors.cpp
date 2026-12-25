#include "errors.h"

#include <cstdio>

void vset_error(int reason, const char *format, va_list args) {
  char text[256];
  if (format)
    std::vsnprintf(text, sizeof text, format, args);
  (void)reason;
}

void set_error(int reason, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vset_error(reason, format, args);
  va_end(args);
}

void annotated(int reason, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vset_error(reason, format, args);
  va_end(args);
}

const char *reason_name(int reason) { return reason ? "bad" : "good"; }

void report(const char *message) { set_error(1, message); }

void report_fixed(const char *message) { set_error(2, message); }
