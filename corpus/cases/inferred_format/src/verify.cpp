#include "errors.h"

void check_sender(int certificate) {
  char *name = subject_name(certificate);
  RAISE(3, name ? name : "<unknown>");
}

void relay_subject(int certificate) { report(subject_name(certificate)); }

void check_sender_fixed(int certificate) {
  char *name = subject_name(certificate);
  RAISE(4, "%s", name ? name : "<unknown>");
}

static const char *const kNames[] = {"plain", "text"};

void literals_only(int reason) {
  const char *message = "one";
  if (reason)
    message = "two";
  set_error(5, message);
  set_error(6, reason_name(reason));
  set_error(7, kNames[reason & 1]);
  set_error(8, nullptr);
  report_fixed("no conversion here");
}

void has_an_argument(int certificate, const char *format) {
  set_error(9, format, certificate);
}

int main() {
  check_sender(1);
  relay_subject(1);
  check_sender_fixed(1);
  literals_only(0);
  has_an_argument(1, "%d");
}
