#pragma once
#include <cstdarg>

// The wrappers: no __attribute__((format)), so no compiler warning sees a
// caller's format.
void set_error(int reason, const char *format, ...);
void vset_error(int reason, const char *format, va_list args);

// Declared with the attribute: the compiler's own warning covers its calls.
__attribute__((format(printf, 2, 3))) void annotated(int reason,
                                                     const char *format, ...);

// Notes the source position, then calls through a comma expression.
void note_position(const char *file, int line);
#define RAISE (note_position(__FILE__, __LINE__), set_error)

const char *reason_name(int reason);  // returns only literals
char *subject_name(int certificate);  // text from outside
void report(const char *message);     // hands its text on as a format
void report_fixed(const char *message);
