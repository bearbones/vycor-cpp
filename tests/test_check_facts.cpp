// Copyright (c) 2026 The vycor-cpp Authors
// Original author: Alex Mason
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "vycor/check/Analyzer.h"
#include "vycor/check/CheckSet.h"
#include "vycor/check/Checkpoint.h"
#include "vycor/check/FactCheck.h"
#include "vycor/check/Report.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/JSON.h"

#include <catch2/catch_test_macros.hpp>
#include <clang/Tooling/CompilationDatabase.h>

#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace vycor;

namespace {

// Source files in a temporary directory, checked by one fact check.
struct FactFixture {
  std::string dir;
  std::vector<std::string> sources;

  explicit FactFixture(const std::map<std::string, std::string> &files,
                       const std::vector<std::string> &flags = {}) {
    llvm::SmallString<128> path;
    REQUIRE_FALSE(llvm::sys::fs::createUniqueDirectory("fact_check", path));
    llvm::SmallString<256> absolute;
    REQUIRE_FALSE(llvm::sys::fs::real_path(path, absolute));
    dir = std::string(absolute);
    llvm::json::Array entries;
    for (const auto &[name, body] : files) {
      std::ofstream(dir + "/" + name) << body;
      if (llvm::StringRef(name).ends_with(".h"))
        continue;
      const std::string file = dir + "/" + name;
      const bool c = llvm::StringRef(name).ends_with(".c");
      sources.push_back(file);
      llvm::json::Array arguments{c ? "clang" : "clang++",
                                  c ? "-std=c11" : "-std=c++17", "-I" + dir};
      for (const std::string &flag : flags)
        arguments.push_back(flag);
      arguments.push_back("-c");
      arguments.push_back(file);
      entries.push_back(llvm::json::Object{
          {"directory", dir},
          {"file", file},
          {"arguments", std::move(arguments)}});
    }
    std::ofstream(dir + "/compile_commands.json")
        << llvm::formatv("{0:2}", llvm::json::Value(std::move(entries))).str();
  }
  ~FactFixture() { llvm::sys::fs::remove_directories(dir); }

  std::vector<Diagnostic> run(const std::string &check,
                              const std::string &checkpoint = "") const {
    std::string error;
    auto db =
        clang::tooling::CompilationDatabase::loadFromDirectory(dir, error);
    REQUIRE(db);
    AnalysisOptions opts;
    opts.threadCount = 1;
    opts.factChecks = {check};
    opts.checkpointPath = checkpoint;
    std::vector<Diagnostic> out;
    for (Diagnostic &diag : runAnalysis(*db, sources, opts))
      if (diag.checkName == check)
        out.push_back(std::move(diag));
    return out;
  }
};

bool mentions(const Diagnostic &diag, const std::string &text) {
  return diag.message.find(text) != std::string::npos;
}

// "file.cpp:line" of each finding, notes marked, in report order.
std::vector<std::string> lines(const std::vector<Diagnostic> &all) {
  std::vector<std::string> out;
  for (const Diagnostic &diag : all) {
    const llvm::StringRef file =
        llvm::StringRef(diag.callLocation).rsplit('/').second;
    out.push_back(file.rsplit(':').first.str() + (diag.note ? " note" : ""));
  }
  return out;
}

using Lines = std::vector<std::string>;

} // namespace

// ---------------------------------------------------------------------------
// The encoding and the store
// ---------------------------------------------------------------------------

TEST_CASE("fact encoding: values round-trip, damage is contained",
          "[check][facts]") {
  FactWriter out;
  CHECK(out.empty());
  out.num(0);
  out.num(127);
  out.num(128);
  out.num(UINT64_MAX);
  out.str("name");
  out.str("");
  out.str("name");
  const std::string bytes = out.finish();
  CHECK(out.empty());

  FactReader in(bytes);
  CHECK(in.num() == 0);
  CHECK(in.num() == 127);
  CHECK(in.num() == 128);
  CHECK(in.num() == UINT64_MAX);
  CHECK(in.str() == "name");
  CHECK(in.str().empty());
  CHECK(in.str() == "name");
  CHECK(in.ok());
  CHECK_FALSE(in.more());
  // Reading past the end fails and stays failed.
  CHECK(in.num() == 0);
  CHECK_FALSE(in.ok());

  // Every truncation reads without leaving the buffer, and ends.
  for (size_t size = 0; size < bytes.size(); ++size) {
    FactReader cut(llvm::StringRef(bytes).take_front(size));
    unsigned reads = 0;
    while (cut.more() && ++reads < 100)
      (void)cut.str();
    CHECK(reads < 100);
  }
  // A string table that claims more than the input holds.
  FactReader big("\xff\xff\xff\xff\x7f");
  CHECK_FALSE(big.ok());
  // A number of more than 64 bits, after an empty string table.
  FactReader wide(
      llvm::StringRef("\0\xff\xff\xff\xff\xff\xff\xff\xff\xff\x03", 11));
  CHECK(wide.ok());
  CHECK(wide.num() == 0);
  CHECK_FALSE(wide.ok());
}

TEST_CASE("fact store: a check's facts come back in TU order",
          "[check][facts]") {
  CheckFactStore store;
  store.add({"a", "z.cpp", "1"});
  store.add({"b", "y.cpp", "2"});
  CheckFactStore shard;
  shard.add({"a", "x.cpp", "4"});
  shard.add({"a", "x.cpp", "3"});
  store.absorb(shard);
  std::string order;
  for (const CheckFacts *facts : store.of("a"))
    order += facts->tu + facts->bytes + " ";
  CHECK(order == "x.cpp3 x.cpp4 z.cpp1 ");
}

TEST_CASE("fact checks: every one is a built-in check with a severity",
          "[check][facts]") {
  for (const FactCheck &check : factChecks()) {
    bool found = false;
    for (const CheckInfo &info : builtinChecks())
      if (info.name == check.name) {
        found = true;
        CHECK_FALSE(info.defaultOn);
      }
    CHECK(found);
  }
}

TEST_CASE("fact checks: worker shards carry the facts", "[check][facts]") {
  GlobalIndex shard;
  shard.mutableCheckFacts().add({"some-check", "a.cpp", std::string("\0x", 2)});
  FactFixture files({{"a.cpp", ""}});
  const std::string path = files.dir + "/shard";
  TuOutcome parsed;
  parsed.status = TuStatus::Indexed;
  REQUIRE(writeCheckIndexShard(
      path, {{"a.cpp", CheckIndexPayload::capture(shard)}}, {parsed}));
  GlobalIndex parent;
  REQUIRE(readCheckIndexShard(
      path, [&](const std::string &, const CheckIndexPayload &payload) {
        payload.applyTo(parent);
      }));
  REQUIRE(parent.checkFacts().all().size() == 1);
  CHECK(parent.checkFacts().all()[0].check == "some-check");
  CHECK(parent.checkFacts().all()[0].tu == "a.cpp");
  CHECK(parent.checkFacts().all()[0].bytes == std::string("\0x", 2));
}

// ---------------------------------------------------------------------------
// inferred-format-string
// ---------------------------------------------------------------------------

namespace {

const char *const kErrorsHeader = R"cpp(
#pragma once
#include <stdarg.h>
#ifdef __cplusplus
extern "C" {
#endif
void set_error(int reason, const char *format, ...);
void vset_error(int reason, const char *format, va_list args);
char *outside(int which);
#ifdef __cplusplus
}
#endif
)cpp";

const char *const kErrorsSource = R"cpp(
#include "errors.h"
#include <stdio.h>
void vset_error(int reason, const char *format, va_list args) {
  char text[64];
  vsnprintf(text, sizeof text, format, args);
}
void set_error(int reason, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vset_error(reason, format, args);
  va_end(args);
}
)cpp";

std::vector<Diagnostic> formats(std::map<std::string, std::string> files,
                                const std::vector<std::string> &flags = {}) {
  files["errors.h"] = kErrorsHeader;
  files["errors.c"] = kErrorsSource;
  return FactFixture(files, flags).run("inferred-format-string");
}

} // namespace

TEST_CASE("inferred-format-string: outside text through a wrapper of a "
          "wrapper",
          "[check][inferred-format]") {
  const auto found = formats({{"use.c", R"cpp(#include "errors.h"
void direct(int x) { set_error(x, outside(x)); }
void either(int x) {
  char *text = outside(x);
  set_error(x, text ? text : "none");
}
void built(int x) {
  char text[8];
  text[0] = '%';
  set_error(x, text);
}
void through_a_comma(int x) { (outside(x), set_error)(x, outside(x)); }
void fixed(int x) { set_error(x, "%s", outside(x)); }
void with_arguments(int x) { set_error(x, outside(x), x); }
)cpp"}});
  CHECK(lines(found) == Lines{"use.c:10", "use.c:12", "use.c:2", "use.c:5"});
  REQUIRE_FALSE(found.empty());
  CHECK(mentions(found.front(), "built passes 'text' to set_error"));
  CHECK(found.front().entities == std::vector<std::string>{"set_error", "text"});
}

TEST_CASE("inferred-format-string: literal text by any route is fine",
          "[check][inferred-format]") {
  const auto found = formats({{"names.c", R"cpp(#include "errors.h"
const char *name_of(int x) { return x ? "one" : "two"; }
)cpp"},
                              {"use.c", R"cpp(#include "errors.h"
#include <string.h>
#include <errno.h>
const char *name_of(int x);
static const char *const kTable[] = {"a", "b"};
struct Entry { int id; const char *text; };
static const struct Entry kEntries[] = {{1, "a"}, {2, "b"}};
void literal(int x) {
  const char *local = "a";
  if (x) local = "b";
  set_error(x, local);
  set_error(x, name_of(x));
  set_error(x, kTable[x]);
  set_error(x, kEntries[x].text);
  set_error(x, 0);
  set_error(x, __func__);
  set_error(x, strerror(errno));
}
)cpp"}});
  CHECK(lines(found) == Lines{});
}

TEST_CASE("inferred-format-string: a parameter handed on is judged by its "
          "callers",
          "[check][inferred-format]") {
  const auto found = formats({{"relay.cpp", R"cpp(#include "errors.h"
void outside_text(const char *m) { set_error(1, m); }
void literal_text(const char *m) { set_error(1, m); }
void literal_percent(const char *m) { set_error(1, m); }
void no_callers(const char *m) { set_error(1, m); }
)cpp"},
                              {"use.cpp", R"cpp(#include "errors.h"
void outside_text(const char *m);
void literal_text(const char *m);
void literal_percent(const char *m);
void calls(int x) {
  outside_text(outside(x));
  literal_text("plain, 100%%");
  literal_percent("got %d");
}
)cpp"}});
  CHECK(lines(found) ==
        Lines{"relay.cpp:2", "relay.cpp:4", "relay.cpp:5 note"});
  REQUIRE(found.size() == 3);
  CHECK(mentions(found[0], "calls passes it 'outside(x)' at "));
  CHECK(mentions(found[1], "a literal that holds a '%'"));
  CHECK(mentions(found[2], "which nothing indexed calls"));
}

TEST_CASE("inferred-format-string: a call of the overridden method is a "
          "call of the override",
          "[check][inferred-format]") {
  const char *const header = R"cpp(#pragma once
struct Sink {
  virtual ~Sink();
  virtual void warn(const char *text) = 0;
  virtual void fail(const char *text) = 0;
};
)cpp";
  const auto found = formats({{"sink.h", header},
                              {"sink.cpp", R"cpp(#include "errors.h"
#include "sink.h"
struct Middle : Sink {
  void warn(const char *text) override;
  void fail(const char *text) override;
};
struct ErrorSink : Middle {
  void warn(const char *text) override { set_error(1, text); }
  void fail(const char *text) override { set_error(2, text); }
};
Sink *make() { return new ErrorSink; }
)cpp"},
                              {"use.cpp", R"cpp(#include "errors.h"
#include "sink.h"
void f(Sink *sink, int x) {
  sink->warn("plain");
  sink->fail(outside(x));
}
)cpp"}});
  CHECK(lines(found) == Lines{"sink.cpp:9"});
}

TEST_CASE("inferred-format-string: methods, overrides, constructors and "
          "parameter packs",
          "[check][inferred-format]") {
  const auto found = formats({{"use.cpp", R"cpp(#include "errors.h"
#include <cstdio>
struct Log { virtual ~Log(); virtual void line(const char *f, ...) = 0; };
struct File : Log {
  void line(const char *f, ...) override {
    va_list a; va_start(a, f); std::vprintf(f, a); va_end(a);
  }
};
struct Failure {
  explicit Failure(const char *f, ...) {
    va_list a; va_start(a, f); std::vprintf(f, a); va_end(a);
  }
};
template <class... A> void trace(const char *f, A... a) {
  set_error(1, f, a...);
}
void calls(Log &log, int x) {
  log.line(outside(x));
  log.line("%s", outside(x));
  Failure failure(outside(x));
  trace(outside(x));
  trace(outside(x), 1);
  trace("plain");
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:18", "use.cpp:20", "use.cpp:21"});
}

TEST_CASE("inferred-format-string: a wrapper with a fixed parameter list",
          "[check][inferred-format]") {
  const auto found = formats({{"error.h", R"cpp(#pragma once
struct Error {
  Error(const void *at, const char *msg, const char *str = nullptr,
        int pos = 0);
  Error(int code, const char *text = nullptr);
  char message[64];
};
void print_all(const double *values, int n, const char *format);
)cpp"},
                              {"error.cpp", R"cpp(#include "error.h"
#include <cstdio>
Error::Error(const void *, const char *msg, const char *str, int pos) {
  std::snprintf(message, sizeof message, msg, str, pos);
}
void print_all(const double *values, int n, const char *format) {
  for (int i = 0; i < n; ++i) std::printf(format, values[i]);
}
Error::Error(int code, const char *text) {
  std::snprintf(message, sizeof message, "%d %s", code, text);
}
)cpp"},
                              {"use.cpp", R"cpp(#include "error.h"
#include "errors.h"
void calls(int x) {
  Error text_as_format(nullptr, outside(x));
  Error one_argument(nullptr, outside(x), "name");
  Error literal(nullptr, "plain");
  Error not_a_format(1, outside(x));
  double value = 1;
  print_all(&value, 1, outside(x));
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:4"});
}

TEST_CASE("inferred-format-string: every source of an expression counts",
          "[check][inferred-format]") {
  // Two results, two parameters, a result and a parameter.
  const auto found = formats({{"names.c", R"cpp(#include "errors.h"
const char *one(int x) { return x ? "a" : "b"; }
const char *two(int x) { return "c"; }
const char *text(int x) { return outside(x); }
)cpp"},
                              {"use.c", R"cpp(#include "errors.h"
const char *one(int x);
const char *two(int x);
const char *text(int x);
void both_literal(int x) { set_error(x, x ? one(x) : two(x)); }
void second_not(int x) { set_error(x, x ? one(x) : text(x)); }
void first_not(int x) { set_error(x, x ? text(x) : one(x)); }
static void pick(int x, const char *a, const char *b) {
  set_error(x, x ? a : b);
}
static void pick_literal(int x, const char *a, const char *b) {
  set_error(x, x ? a : b);
}
void picks(int x) {
  pick(x, "a", text(x));
  pick_literal(x, "a", one(x));
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.c:6", "use.c:7", "use.c:9"});
}

TEST_CASE("inferred-format-string: two calls one macro makes",
          "[check][inferred-format]") {
  const auto found = formats({{"use.c", R"cpp(#include "errors.h"
#define TWICE(a, b) (set_error(1, outside(a), 2), set_error(2, outside(b)))
void f(int x) { TWICE(x, x + 1); }
)cpp"}});
  CHECK(lines(found) == Lines{"use.c:3"});
}

TEST_CASE("inferred-format-string: a table entry is literal when the table is",
          "[check][inferred-format]") {
  const auto found = formats({{"use.cpp", R"cpp(#include "errors.h"
const char *name() { return "a"; }
struct Entry { int id; const char *text; };
const char *const from_calls[] = {"a", outside(1)};
const char *const from_names[] = {"a", name()};
const char *fixed[] = {"a", "b"};
const char *assigned[] = {"a", "b"};
const char *filled[] = {"a", "b"};
Entry blank = {};
Entry kept = {1, "a"};
void fill(const char **table);
void write(int x) {
  assigned[x] = outside(x);
  blank.text = outside(x);
  fill(filled);
}
void f(int x) {
  set_error(x, from_calls[x]);
  set_error(x, from_names[x]);
  set_error(x, fixed[x]);
  set_error(x, assigned[x]);
  set_error(x, filled[x]);
  set_error(x, blank.text);
  set_error(x, kept.text);
}
)cpp"}});
  CHECK(lines(found) ==
        Lines{"use.cpp:18", "use.cpp:21", "use.cpp:22", "use.cpp:23"});
}

TEST_CASE("inferred-format-string: operators, lambdas and global initializers "
          "call too",
          "[check][inferred-format]") {
  const auto found = formats({{"use.cpp", R"cpp(#include "errors.h"
struct Log {
  void operator()(const char *text) const { set_error(1, text); }
};
struct Failure {
  explicit Failure(const char *text) { set_error(2, text); }
};
void f(int x) {
  Log{}("plain");
  auto relay = [](const char *text) { set_error(3, text); };
  relay(outside(x));
}
Failure failure(outside(1));
struct Holder {
  Failure inner{"plain"};
  Holder() { set_error(4, outside(4)); }
};
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:10", "use.cpp:16", "use.cpp:6"});
  REQUIRE(found.size() == 3);
  CHECK(mentions(found[2], "failure passes it 'outside(1)'"));
}

TEST_CASE("inferred-format-string: text changed through a reference",
          "[check][inferred-format]") {
  const auto found = formats({{"use.cpp", R"cpp(#include "errors.h"
void fill(const char *&text);
void look(const char *const &text);
void filled(int x) { const char *t = "a"; fill(t); set_error(x, t); }
void looked(int x) { const char *t = "a"; look(t); set_error(x, t); }
void bound(int x) {
  const char *t = "a";
  const char *&alias = t;
  alias = outside(x);
  set_error(x, t);
}
void captured(int x) {
  const char *t = "a";
  auto change = [&] { t = outside(x); };
  change();
  set_error(x, t);
}
void captured_only(int x) {
  const char *t = "a";
  auto read = [&] { return t; };
  read();
  set_error(x, t);
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:10", "use.cpp:16", "use.cpp:4"});
}

TEST_CASE("inferred-format-string: a virtual function returns what its "
          "overriders do",
          "[check][inferred-format]") {
  const auto found = formats({{"use.cpp", R"cpp(#include "errors.h"
struct Named {
  virtual ~Named();
  virtual const char *fixed() const { return "a"; }
  virtual const char *varies() const { return "a"; }
  virtual const char *pure() const = 0;
};
void f(const Named &named, int x) {
  set_error(x, named.fixed());
  set_error(x, named.varies());
  set_error(x, named.pure());
}
)cpp"},
                              {"derived.cpp", R"cpp(#include "errors.h"
struct Named {
  virtual ~Named();
  virtual const char *fixed() const { return "a"; }
  virtual const char *varies() const { return "a"; }
  virtual const char *pure() const = 0;
};
struct Derived : Named {
  const char *fixed() const override { return "b"; }
  const char *varies() const override { return outside(2); }
  const char *pure() const override { return "c"; }
};
Named *make() { return new Derived; }
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:10"});
}

TEST_CASE("inferred-format-string: a named parameter after the format is an "
          "argument",
          "[check][inferred-format]") {
  const auto found = formats({{"use.c", R"cpp(#include "errors.h"
#include <stdio.h>
void count(const char *format, int n, ...) { printf(format, n); }
void f(int x) { count(outside(x), 42); }
)cpp"}});
  CHECK(lines(found) == Lines{});
}

TEST_CASE("inferred-format-string: a header's static function is one per TU",
          "[check][inferred-format]") {
  const auto found = formats({{"log.h", R"cpp(#pragma once
#include "errors.h"
#include <stdarg.h>
#include <stdio.h>
static void say(const char *text, ...) {
#ifdef FORMATS
  va_list ap;
  va_start(ap, text);
  vprintf(text, ap);
  va_end(ap);
#else
  puts(text);
#endif
}
static void relay(int x, const char *text) { set_error(x, text); }
static void unused(int x, const char *text) { set_error(x, text); }
)cpp"},
                              {"formats.c", R"cpp(#define FORMATS
#include "log.h"
void f(int x) { say(outside(x)); relay(x, "a"); }
)cpp"},
                              {"prints.c", R"cpp(#include "log.h"
void g(int x) { say(outside(x)); }
)cpp"}});
  // relay's copy in prints.c has no caller, the other a harmless one.
  CHECK(lines(found) == Lines{"formats.c:3", "log.h:16 note"});
}

TEST_CASE("inferred-format-string: a wrapper that drops its arguments",
          "[check][inferred-format]") {
  const auto found = formats({{"use.c", R"cpp(#include "errors.h"
#include <stdarg.h>
void tell(int brief, const char *format, int n) {
  if (brief) set_error(1, format);
  else set_error(1, format, n);
}
void quiet(int brief, const char *format, int n) {
  if (brief) set_error(1, format);
  else set_error(1, format, n);
}
void f(int x) { tell(x, outside(x), 3); quiet(x, "%d items", 3); }
)cpp"}});
  CHECK(lines(found) == Lines{"use.c:4"});
  REQUIRE(found.size() == 1);
  CHECK(mentions(found[0], "f passes it 'outside(x)'"));
}

TEST_CASE("inferred-format-string: generic lambdas and default arguments",
          "[check][inferred-format]") {
  const auto found = formats({{"use.cpp", R"cpp(#include "errors.h"
int note(int x) { set_error(x, "a"); return x; }
int defaulted(int x = (set_error(1, outside(1)), 0));
void f(int x) {
  auto generic = [](auto value) { set_error(1, outside(value)); };
  generic(x);
  auto never = [](auto value) { set_error(1, outside(value)); };
  defaulted();
  defaulted();
  defaulted(note(x));
  auto outer = [](auto value) {
    auto name = [value] { return value ? "one" : "two"; };
    set_error(1, name());
    auto text = [value] { return outside(value); };
    set_error(1, text());
  };
  outer(x);
}
struct Holder { int code = (set_error(1, outside(2)), 0); };
struct First : Holder { First() {} First(int) {} };
template <int N> void inherits(int n = (set_error(1, outside(N)), 0));
template <int N> void inherits(int n) {}
void g() {
  inherits<2>();
  auto lambda = [](auto value, int n = (set_error(1, outside(sizeof(value))),
                                        0)) {};
  lambda(1);
}
const char *table[] = {"plain"};
void change(int n = (table[0] = outside(1), 0));
void h() { change(); set_error(1, table[0]); }
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:15", "use.cpp:19", "use.cpp:21",
                              "use.cpp:25", "use.cpp:31", "use.cpp:3",
                              "use.cpp:5"});
  // The scope is what holds the text, not who uses it.
  for (const Diagnostic &d : found)
    if (mentions(d, "'outside(1)'"))
      CHECK(d.scope.find("defaulted") != std::string::npos);
}

TEST_CASE("inferred-format-string: a buffer is no argument list where va_list "
          "is a char pointer",
          "[check][inferred-format]") {
  // No header: the target has none here.
  const FactFixture files({{"use.cpp", R"cpp(
using va_list = __builtin_va_list;
void make_v(char *out, const char *format, va_list list)
    __attribute__((format(printf, 2, 0)));
void make(char *out, const char *format, ...) {
  va_list list;
  __builtin_va_start(list, format);
  make_v(out, format, list);
  __builtin_va_end(list);
}
void relay(const char *format, va_list list) { make_v(0, format, list); }
extern const char *text;
void f(char *out, va_list list) {
  make(out, text);
  relay(text, list);
}
)cpp"}},
                          {"--target=x86_64-pc-windows-msvc"});
  CHECK(lines(files.run("inferred-format-string")) == Lines{"use.cpp:14"});
}

TEST_CASE("inferred-format-string: either form of a plural translation",
          "[check][inferred-format]") {
  const auto found = formats({{"use.c", R"cpp(#include "errors.h"
char *ngettext(const char *one, const char *many, unsigned long n);
char *dcngettext(const char *domain, const char *one, const char *many,
                 unsigned long n, int category)
    __attribute__((format_arg(2))) __attribute__((format_arg(3)));
void f(int x) {
  set_error(x, ngettext("one", "many", x));
  set_error(x, ngettext("one", outside(x), x));
  set_error(x, dcngettext("d", outside(x), "many", x, 1));
  set_error(x, dcngettext("d", "one", outside(x), x, 1));
  set_error(x, dcngettext("d", "one", "many", x, 1));
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.c:10", "use.c:8", "use.c:9"});
}

TEST_CASE("inferred-format-string: a definition nobody could parse",
          "[check][inferred-format]") {
  const std::map<std::string, std::string> files = {
      {"use.c", R"cpp(#include "errors.h"
const char *name(int x);
const char *text(int x) { return outside(x); }
void f(int x) { set_error(x, name(x)); set_error(x, text(x)); }
)cpp"},
      {"name.c", "int broken( { ;\n"}};
  const auto found = formats(files);
  REQUIRE(found.size() == 2);
  for (const Diagnostic &d : found)
    CHECK(d.note == mentions(d, "'name(x)'"));

  // What another witness proves stays a warning.
  const auto proven = formats({{"use.c", R"cpp(#include "errors.h"
const char *name(int x);
const char *text(int x) { return outside(x); }
static void report(const char *text) { set_error(1, text); }
static void either(int x, const char *text) {
  set_error(1, x ? text : name(x));
}
void f(int x) {
  report("%d");
  report(name(x));
  either(x, text(x));
}
)cpp"},
                               {"name.c", "int broken( { ;\n"}});
  CHECK(lines(proven) == Lines{"use.c:4", "use.c:6"});
}

TEST_CASE("inferred-format-string: a call without arguments says nothing about "
          "one with them",
          "[check][inferred-format]") {
  const auto found = formats({{"use.cpp", R"cpp(#include "errors.h"
void tell(bool brief, const char *format, int n = 0) {
  if (brief) set_error(1, format);
  else set_error(1, format, n);
}
void relay(const char *text) { tell(true, text); }
void with(const char *text) { tell(false, text, 1); }
void report(const char *text) { set_error(1, text); }
void picks(bool brief, const char *format, int n = 0) {
  if (brief) report(format);
  else set_error(1, format, n);
}
void harmless(const char *text) { picks(true, text); }
void f(int x) { relay(outside(x)); with("%d"); harmless("hi"); }
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:6"});
}

TEST_CASE("inferred-format-string: tables that hold parameters and each other",
          "[check][inferred-format]") {
  std::string chain = "#include \"errors.h\"\n"
                      "const char *const t0[] = {outside(1)};\n";
  for (int i = 1; i < 3000; ++i)
    chain += "const char *const t" + std::to_string(i) + "[] = {t" +
             std::to_string(i - 1) + "[0]};\n";
  const auto found = formats({{"chain.cpp",
                               chain + "void c(int x) { "
                                       "set_error(x, t2999[0]); }\n"},
                              {"use.cpp", R"cpp(#include "errors.h"
extern const char *const second[];
const char *const first[] = {outside(1), second[0]};
const char *const second[] = {first[0]};
void other(const char *);
void cycle(int x) { set_error(x, first[x]); set_error(x, second[x]); }
void holds(const char *text) {
  static const char *const table[] = {text};
  other(table[0]);
  auto inner = [](const char *) { set_error(1, table[0]); };
  inner("a");
}
void g(int x) { holds(outside(x)); }
)cpp"}});
  CHECK(lines(found) ==
        Lines{"chain.cpp:3002", "use.cpp:10", "use.cpp:6", "use.cpp:6"});
}

TEST_CASE("inferred-format-string: long chains of assignments stay cheap",
          "[check][inferred-format]") {
  std::string text = "#include \"errors.h\"\nvoid f(int x) {\n"
                     "const char *p0 = outside(x);\n";
  for (int i = 1; i < 200; ++i) {
    const std::string from = "p" + std::to_string(i - 1);
    const std::string to = "p" + std::to_string(i);
    text += "const char *" + to + " = " + from + ";\n";
    for (int j = 0; j < 4; ++j)
      text += to + " = " + from + " + " + std::to_string(j) + ";\n";
  }
  const auto found = formats({{"use.c", text + "set_error(x, p199);\n}\n"}});
  CHECK(found.size() == 1);
}

TEST_CASE("inferred-format-string: the scope of a finding does not depend on "
          "where the project is",
          "[check][inferred-format]") {
  const std::map<std::string, std::string> files = {
      {"use.c", R"cpp(#include "errors.h"
static void hidden(int x) { set_error(x, outside(x)); }
void f(int x) { hidden(x); }
)cpp"}};
  const auto here = formats(files);
  const auto there = formats(files);
  REQUIRE(here.size() == 1);
  REQUIRE(there.size() == 1);
  CHECK(here[0].callLocation != there[0].callLocation);
  CHECK_FALSE(here[0].scope.empty());
  CHECK(here[0].scope == there[0].scope);
}

TEST_CASE("inferred-format-string: annotated functions and functions that "
          "are not wrappers are left alone",
          "[check][inferred-format]") {
  const auto found = formats({{"use.c", R"cpp(#include "errors.h"
#include <stdio.h>
__attribute__((format(printf, 1, 2))) void annotated(const char *f, ...);
void puts_it(const char *text, ...) { fputs(text, stdout); }
void logs(const char *text) { printf("%s", text); }
void two_formats(const char *format) { set_error(1, format, 5); }
void calls(int x) {
  two_formats(outside(x));
  annotated(outside(x));
  puts_it(outside(x));
  logs(outside(x));
  printf(outside(x));
}
)cpp"}});
  CHECK(lines(found) == Lines{});
}

TEST_CASE("inferred-format-string: the checkpoint journal is not used",
          "[check][inferred-format]") {
  FactFixture fixture({{"errors.h", kErrorsHeader},
                       {"errors.c", kErrorsSource},
                       {"use.c", "#include \"errors.h\"\n"
                                 "void f(int x) { set_error(x, outside(x)); }"
                                 "\n"}});
  const std::string journal = fixture.dir + "/run.vycj";
  const Lines expected{"use.c:2"};
  CHECK(lines(fixture.run("inferred-format-string", journal)) == expected);
  CHECK_FALSE(llvm::sys::fs::exists(journal));
  CHECK(lines(fixture.run("inferred-format-string", journal)) == expected);
}


// ---------------------------------------------------------------------------
// void-context-type-mismatch
// ---------------------------------------------------------------------------

namespace {
std::vector<Diagnostic> contexts(const std::map<std::string, std::string> &f) {
  return FactFixture(f).run("void-context-type-mismatch");
}
} // namespace

TEST_CASE("void-context: a registrar's own code pairs function and context",
          "[check][void-context]") {
  // Stores both, relays to a function that stores both, calls directly.
  const auto found = contexts({{"api.h", R"cpp(#pragma once
struct A { int a; };
struct B { long b; };
void on_event(int, void *context);
void store(void *first, void (*fn)(int, void *), void *context);
void relay(void (*fn)(int, void *), void *context);
void call_now(void (*fn)(int, void *), void *context);
void forget(void (*fn)(int, void *), void *context);
)cpp"},
                              {"api.cpp", R"cpp(#include "api.h"
struct Slot { void *other; void (*fn)(int, void *); void *context; };
Slot slot;
void store(void *first, void (*fn)(int, void *), void *context) {
  slot.other = first;
  slot.fn = fn;
  slot.context = context;
}
void relay(void (*fn)(int, void *), void *context) { store(0, fn, context); }
void call_now(void (*fn)(int, void *), void *context) { fn(1, context); }
void fire() {
  auto fn = slot.fn;
  void *context = slot.context;
  fn(2, context);
}
void on_event(int, void *context) { static_cast<A *>(context)->a = 1; }
)cpp"},
                              {"use.cpp", R"cpp(#include "api.h"
void f(A *a, B *b) {
  store(b, on_event, a);
  store(a, on_event, b);
  relay(on_event, b);
  call_now(on_event, b);
  relay(&on_event, a);
  forget(on_event, b);
  relay([](int, void *p) { static_cast<A *>(p)->a = 2; }, b);
}
)cpp"}});
  CHECK(lines(found) ==
        Lines{"use.cpp:4", "use.cpp:5", "use.cpp:6", "use.cpp:9"});
}

TEST_CASE("void-context: types that share an address agree",
          "[check][void-context]") {
  const auto found = contexts({{"use.cpp", R"cpp(
struct Header { int id; };
struct Derived;
struct Expected { Header header; long value; };
struct Outer { Expected first; int more; };
struct Other { long x; };
struct Second { int y; };
struct Many : Second, Other { int z; };
struct Child : Expected {};
union Either { Second second; Expected expected; };
struct Raw { unsigned char bytes[64]; };
struct Peer { Header header; char tail; };
struct Opaque;
struct Named { char name[8]; long rest[4]; };
struct Marked { unsigned char group_begin[0]; long first; };
void takes(void *p) { static_cast<Expected *>(p)->value = 1; }
void takes_other(void *p) { static_cast<Other *>(p)->x = 1; }
void takes_header(void *p) { static_cast<Header *>(p)->id = 1; }
void takes_first(void *p) { (static_cast<Header *>(p) - 1)->id = 1; }
void takes_either(void *p, bool b) {
  if (b) static_cast<Other *>(p)->x = 1;
  else static_cast<Second *>(p)->y = 1;
}
void calls(Outer *outer, Child *child, Either *either, Raw *raw, Peer *peer,
           Opaque *opaque, Expected *expected, Many *many, Second *second,
           Second **seconds) {
  takes(outer); takes(child); takes(either); takes(raw); takes(peer);
  takes(opaque); takes(expected); takes(nullptr);
  takes_header(outer);
  takes_first(second);
  takes_either(expected, true);
  takes(second);
  takes_other(many);
  takes_other(static_cast<Other *>(many));
  takes(seconds);
}
void more(Named *named, Marked *marked) { takes(named); takes(marked); }
)cpp"}});
  // Second and Expected share nothing; Other is not at Many's start.
  CHECK(lines(found) == Lines{"use.cpp:32", "use.cpp:33", "use.cpp:35",
                              "use.cpp:37", "use.cpp:37"});
}

TEST_CASE("void-context: C callbacks, initializers and qsort",
          "[check][void-context]") {
  const auto found = contexts({{"use.c", R"cpp(#include <stdlib.h>
struct item { int key; };
struct list { long n; struct item *items; };
struct ops { void (*run)(void *); void *context; };
static void run_item(void *p) { struct item *i = p; i->key++; }
static void go(struct ops *o) { o->run(o->context); }
static struct item one;
static struct list all;
static struct ops good = {run_item, &one};
static struct ops bad = {.context = &all, .run = run_item};
static int by_key(const void *a, const void *b) {
  const struct item *x = a, *y = b;
  return x->key - y->key;
}
void f(struct list *l) {
  struct item *copies[4];
  qsort(l->items, 4, sizeof(struct item), by_key);
  qsort(copies, 4, sizeof(struct item *), by_key);
  go(&good); go(&bad);
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.c:10", "use.c:18"});
}

TEST_CASE("void-context: a cast another parameter decides is no contract",
          "[check][void-context]") {
  const auto found = contexts({{"use.cpp", R"cpp(
struct A { int a; };
struct B { long b; };
void tagged(int kind, void *p) {
  if (kind == 1) static_cast<A *>(p)->a = 1;
}
void early(int kind, void *p) {
  if (kind != 1) return;
  static_cast<A *>(p)->a = 1;
}
void relayed(int kind, void *p) {
  if (kind == 1) early(1, p);
}
void checked(int kind, void *p) {
  if (!p) return;
  static_cast<A *>(p)->a = kind;
}
void changed(void *p, B *b) {
  p = b;
  static_cast<B *>(p)->b = 1;
}
void f(A *a, B *b) {
  tagged(2, b);
  early(2, b);
  relayed(2, b);
  checked(2, b);
  changed(a, b);
}
int at_start = (checked(1, new B), 0);
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:26", "use.cpp:29"});
}

TEST_CASE("void-context: which writes and values belong together",
          "[check][void-context]") {
  const auto found = contexts({{"use.cpp", R"cpp(
struct A { int x; }; struct B { long y; };
void take_a(void *p) { static_cast<A *>(p)->x = 1; }
void take_b(void *p) { static_cast<B *>(p)->y = 1; }
struct Hook { void (*run)(void *); void *context; };
void fire(Hook *h) { h->run(h->context); }
void branches(Hook *h, A *a, B *b, bool first) {
  if (first) { h->run = take_a; h->context = a; }
  else { h->run = take_b; h->context = b; }
}
void shared(Hook *h, B *b, bool first) {
  if (first) h->run = take_a; else h->run = take_b;
  h->context = b;                       // wrong for take_a
}
void replaced(void *p, void *q) { static_cast<A *>(p)->x = 1; p = q;
                                  static_cast<A *>(p)->x = 1; }
void uses(A *a, B *b) { replaced(a, b); }
void twice(void *p, bool again) {
  static_cast<A *>(p)->x = 1;
  if (again) static_cast<A *>(p)->x = 2;
}
void aliased(void *p, int kind) {
  int is_a = kind;
  if (!is_a) return;
  static_cast<A *>(p)->x = 1;
}
void invoke(void (*fn)(void *), void *context) { (*fn)(context); }
void all(A *a, B *b) {
  twice(b, true);
  aliased(b, 0);
  invoke(take_a, b);
  invoke(take_a, a);
  take_a((B *)nullptr);
  B *none = nullptr;
  take_a(none);
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:13", "use.cpp:29", "use.cpp:31"});
}

TEST_CASE("void-context: calls that are and are not direct",
          "[check][void-context]") {
  const auto found = contexts({{"use.cpp", R"cpp(
struct A { int x; }; struct B { long y; };
void take_a(void *p) { static_cast<A *>(p)->x = 1; }
void take_b(void *p) { static_cast<B *>(p)->y = 1; }
struct Base { virtual void use(void *p) { static_cast<A *>(p)->x = 1; } };
struct Derived : Base { void use(void *p) override { take_b(p); } };
struct Runs { void operator()(void *p) const { static_cast<A *>(p)->x = 1; } };
struct Made { explicit Made(void *p) { static_cast<A *>(p)->x = 1; } };
void again(void *p, bool more) { take_a(p); if (more) take_a(p); }
void f(Base &base, B *b) {
  base.use(b);
  base.Base::use(b);
  Runs{}(b);
  Made made(b);
  again(b, false);
}
)cpp"}});
  CHECK(lines(found) ==
        Lines{"use.cpp:12", "use.cpp:13", "use.cpp:14", "use.cpp:15"});
}

TEST_CASE("void-context: what does not fix a type or a value",
          "[check][void-context]") {
  const auto found = contexts({{"use.cpp", R"cpp(
struct A { int x; }; struct B { long y; };
void take_a(void *p) { static_cast<A *>(p)->x = 1; }
void take_b(void *p) { static_cast<B *>(p)->y = 1; }
struct Hook { void (*run)(void *); void *context; void *indirect; };
void fire(Hook *h) { h->run(h->context); }
void fire_at(Hook *h) { h->run(*static_cast<A **>(h->indirect)); }
void apart(Hook *h, B *b, bool c) { if (c) h->run = take_a; else h->context = b; }
void at(Hook *h, A **a) { h->run = take_a; h->indirect = a; }
void tagged(void *p, int kind) { if (!kind) throw 1; static_cast<A *>(p)->x = 1; }
void before(void *p) { A *a = static_cast<A *>(p); --a; a->x = 1; }
void moved(void *p) { A *a = static_cast<A *>(p); a -= 1; a->x = 1; }
void reg(void (*run)(void *), void *context) { run(context); }
void (*handler)(void *) = take_b;
void later(B *b) { reg(handler, b); handler = take_a; }
struct Small { int data; }; struct Big { int data[32]; };
void big(void *p) { static_cast<Big *>(p)->data[31] = 1; }
struct alignas(16) Unit {};
void give_back(void *p, unsigned long n);
void release(void *p) { give_back(static_cast<Unit *>(p), 1); }
void g(B *b) { release(b); }
void f(B *b, Small *small) { tagged(b, 0); before(b); moved(b); big(small); }
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:22"}); // big(small)
}

TEST_CASE("void-context: a type another TU defines",
          "[check][void-context]") {
  const auto found = contexts(
      {{"cast.cpp", R"cpp(struct A; void work(A *);
void take(void *p) { work(static_cast<A *>(p)); }
)cpp"},
       {"use.cpp", R"cpp(struct A { int x; }; struct B { long y; };
void take(void *);
void work(A *a) { a->x = 1; }
void f(B *b) { take(b); }
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:4"});
}

TEST_CASE("void-context: nested unions and unnamed types",
          "[check][void-context]") {
  std::string deep = "union U0 { int a; long b; };\n";
  for (int i = 1; i < 40; ++i) {
    const std::string at = std::to_string(i);
    const std::string of = "U" + std::to_string(i - 1);
    deep += "union U" + at + " { " + of + " a; " + of + " b; " + of + " c; };";
  }
  const auto probe = [&](const std::string &prefix) {
    return contexts({{"use.cpp", prefix + deep + R"cpp(
struct Expected { char *value; };
void take(void *p) { static_cast<Expected *>(p)->value = nullptr; }
struct Holder { struct { double x; } inner; } holder;
void f(U39 *u) { take(u); take(&holder.inner); }
)cpp"}});
  };
  const auto first = probe(""), moved = probe("// a comment\n");
  REQUIRE(first.size() == 2);
  REQUIRE(moved.size() == 2);
  for (size_t i = 0; i < 2; ++i)
    CHECK(first[i].entities == moved[i].entities);
}

TEST_CASE("void-context: the scope of a finding has no path",
          "[check][void-context]") {
  const auto found = contexts({{"use.c", R"cpp(
struct a { int a; };
struct b { long b; };
static void takes(void *p) { struct a *a = p; a->a = 1; }
static void hidden(struct b *b) { takes(b); }
void f(struct b *b) { hidden(b); }
)cpp"}});
  REQUIRE(found.size() == 1);
  CHECK_FALSE(found[0].scope.empty());
  CHECK(found[0].scope.find('/') == std::string::npos);
}

// ---------------------------------------------------------------------------
// error-pointer-mismatch
// ---------------------------------------------------------------------------

std::vector<Diagnostic>
errorPointers(const std::map<std::string, std::string> &f) {
  return FactFixture(f).run("error-pointer-mismatch");
}

const std::string kErrHeader = R"cpp(
#define NULL ((void *)0)
static inline void *ERR_PTR(long e) { return (void *)e; }
static inline void *ERR_CAST(const void *p) { return (void *)p; }
static inline long PTR_ERR(const void *p) { return (long)p; }
static inline int IS_ERR(const void *p) { return (unsigned long)p >= -4095UL; }
static inline int IS_ERR_OR_NULL(const void *p) { return !p || IS_ERR(p); }
struct s { int x; struct s *next; struct s *kept; };
)cpp";

TEST_CASE("error-pointer: failures travel through returns less what is tested",
          "[check][error-pointer]") {
  const auto found = errorPointers(
      {{"err.h", kErrHeader}, {"a.c", R"cpp(#include "err.h"
static struct s one;
struct s *null_or(int n) { if (n) return NULL; return &one; }
struct s *err_or(int n) { if (n) return ERR_PTR(-5); return &one; }
struct s *cleaned(int n) {
  struct s *p = null_or(n);
  if (!p) return ERR_PTR(-12);
  return p;
}
struct s *passed(int n) {
  struct s *p = err_or(n);
  if (IS_ERR(p)) return p;
  p->x = 1;
  return p;
}
struct s *cast(int n) {
  struct s *p = err_or(n);
  return IS_ERR(p) ? ERR_CAST(p) : p->next;
}
struct s *either(int n) { return n > 3 ? null_or(n) : err_or(n); }
)cpp"},
       {"b.c", R"cpp(#include "err.h"

struct s *null_or(int); struct s *err_or(int); struct s *cleaned(int);
struct s *passed(int); struct s *cast(int); struct s *either(int);
int f1(void) { struct s *p = cleaned(1); if (IS_ERR(p)) return 0; return p->x; }
int f2(void) { struct s *p = cleaned(1); if (!p) return 0; return p->x; }
int f3(void) { struct s *p = passed(1); if (!p) return 0; return p->x; }
int f4(void) { struct s *p = cast(1); if (p == NULL) return 0; return p->x; }
int f5(void) { struct s *p = either(1); if (IS_ERR(p)) return 0; return p->x; }
int f6(void) { struct s *p = either(1); if (IS_ERR_OR_NULL(p)) return 0; return p->x; }
int f7(void) { struct s *p = null_or(1); if (p) return p->x; return 0; }
int f8(void) { struct s *p; if (!(p = err_or(1))) return 0; return p->x; }
int f9(void) { struct s *p = err_or(1); return p->x; }
)cpp"}});
  // f2, f3, f4, f5 and f8.
  CHECK(lines(found) ==
        Lines{"b.c:12", "b.c:6", "b.c:7", "b.c:8", "b.c:9"});
}

TEST_CASE("error-pointer: branches, reassignment and copies",
          "[check][error-pointer]") {
  const auto found = errorPointers(
      {{"err.h", kErrHeader}, {"a.c", R"cpp(#include "err.h"
static struct s one;
struct s *null_or(int n) { if (n) return NULL; return &one; }
struct s *err_or(int n) { if (n) return ERR_PTR(-5); return &one; }
int is_bad(struct s *p) { return IS_ERR(p); }
int reused(void) {
  struct s *p = null_or(1);
  if (!p) return 0;
  p = err_or(2);
  if (IS_ERR(p)) return 0;
  return p->x;
}
int merged(int n) {
  struct s *p;
  if (n) p = null_or(1); else p = err_or(1);
  if (!p) return 0;
  return p->x;
}
int cleared(void) {
  struct s *p = err_or(1);
  if (IS_ERR(p)) p = NULL;
  if (p) return p->x;
  return 0;
}
int elsewhere(void) {
  struct s *p = err_or(1);
  if (!p || is_bad(p)) return 0;
  return p->x;
}
int copied(struct s *to) {
  struct s *p = err_or(1);
  to->kept = p;
  if (IS_ERR(to->kept)) return 0;
  return p->x;
}
int copied_wrong(struct s *to) {
  struct s *p = err_or(1);
  to->kept = p;
  if (!to->kept) return 0;
  return p->x;
}
)cpp"}});
  CHECK(lines(found) == Lines{"a.c:37"});
}

TEST_CASE("error-pointer: dereferenced by a callee or through a member",
          "[check][error-pointer]") {
  const auto found = errorPointers(
      {{"err.h", kErrHeader + "struct dev { struct s *crtc, *optional; };\n"}, {"a.c", R"cpp(#include "err.h"


struct s *null_or(int); void reads(struct s *); void looks(struct s *);
void hands_on(struct s *); void writes(int *);
int bind(struct dev *d) {
  d->crtc = null_or(1);
  if (IS_ERR(d->crtc)) { d->crtc = NULL; return 1; }
  return 0;
}
int bind_optional(struct dev *d) {
  d->optional = null_or(1);
  if (IS_ERR(d->optional)) return 1;
  return 0;
}
void f(void) { struct s *p = null_or(1); if (IS_ERR(p)) return; hands_on(p); }
void h(void) { struct s *p = null_or(1); if (IS_ERR(p)) return; writes(&p->x); }
void g(void) { struct s *p = null_or(1); if (IS_ERR(p)) return; looks(p); }
)cpp"},
       {"b.c", R"cpp(#include "err.h"
static struct s one;

struct s *null_or(int n) { if (n) return NULL; return &one; }
void reads(struct s *p) { p->x = 1; }
void hands_on(struct s *p) { reads(p); }
void writes(int *x) { *x = 1; }
void looks(struct s *p) { if (p) p->x = 1; }
void show(struct dev *d) {
  d->crtc->x = 1;
  if (d->optional) d->optional->x = 1;
}
)cpp"}});
  CHECK(lines(found) == Lines{"a.c:16", "a.c:17", "a.c:7"});
}

TEST_CASE("error-pointer: tables of functions, stubs and mmap",
          "[check][error-pointer]") {
  const auto found = errorPointers(
      {{"a.cpp", R"cpp(#include <sys/mman.h>
#include "stub.h"
struct Ops { int *(*get)(int); int *(*other)(int); };
static int one;
static int *get(int n) { return n ? static_cast<int *>(MAP_FAILED) : &one; }
static int *other(int n) { return n ? nullptr : &one; }
const Ops ops = {get, other};
int f(const Ops *o) { int *p = o->get(1); if (!p) return 0; return *p; }
int g(const Ops *o) { int *p = o->other(1); if (!p) return 0; return *p; }
int h() {
  char *p = static_cast<char *>(mmap(nullptr, 9, PROT_READ, MAP_SHARED, 3, 0));
  if (p == nullptr) return 0;
  return p[0];
}
int i() {
  char *p = static_cast<char *>(mmap(nullptr, 9, PROT_READ, MAP_SHARED, 3, 0));
  if (p == MAP_FAILED) return 0;
  return p[0];
}
int j() { int *p = stub(); if (p == MAP_FAILED) return 0; return *p; }
)cpp"},
       {"stub.h", "inline int *stub() { return nullptr; }\n"}});
  CHECK(lines(found) == Lines{"a.cpp:11", "a.cpp:5"});
}

TEST_CASE("error-pointer: only failures that can still be there",
          "[check][error-pointer]") {
  const auto found = errorPointers(
      {{"err.h", kErrHeader + R"cpp(
struct in { int a[4]; };
struct dev { struct s *p, *q, *r; int on; };
extern struct s one;
struct s *null_or(int); struct s *err_or(int); struct s *both(int);
)cpp"},
       {"lib.c", R"cpp(#include "err.h"
struct s one;
struct s *null_or(int n) { if (n) return NULL; return &one; }
struct s *err_or(int n) { if (n) return ERR_PTR(-5); return &one; }
struct s *both(int n) { if (n) return NULL; return err_or(n); }
)cpp"},
       {"a.c", R"cpp(#include "err.h"
void fill(struct dev *);
int check(const struct s *);
int check_dev(struct dev *);
struct s *again(int n) {
  struct s *p = null_or(n);
  if (!p) { p = null_or(n + 1); if (!p) return ERR_PTR(-12); return p; }
  return p;
}
struct s *mapped(int n) {
  struct s *p = both(n);
  if (IS_ERR_OR_NULL(p)) return p ? p : ERR_PTR(-12);
  return p;
}
struct s *retried(int n) {
  struct s *p = NULL;
  for (;;) { p = err_or(n); if (IS_ERR(p) && n) continue; break; }
  return p;
}
struct s *cased(int n) {
  struct s *p = NULL;
  switch (n) { case 1: p = &one; break; default: p = NULL; return ERR_PTR(-2); }
  return p;
}
struct s *filled(void) { struct dev d; d.p = NULL; fill(&d); return d.p; }
struct s *zero(int n) { if (n) return ERR_PTR(0); return &one; }
struct s *jumped(int n) {
  struct s *p = &one;
  if (n) goto bad;
  p = NULL;
  fill(0);
  return &one;
bad:
  return p;
}
int f1(void) { struct s *p = again(1); if (IS_ERR(p)) return 0; return p->x; }
int f2(void) { struct s *p = mapped(1); if (IS_ERR(p)) return 0; return p->x; }
int f3(void) { struct s *p = retried(1); if (IS_ERR(p)) return 0; return p->x; }
int f4(void) { struct s *p = cased(1); if (IS_ERR(p)) return 0; return p->x; }
int f5(void) { struct s *p = filled(); if (IS_ERR(p)) return 0; return p->x; }
int f6(void) { struct s *p = zero(1); if (!p) return 0; return p->x; }
int f7(void) { struct s *p = jumped(1); if (IS_ERR(p)) return 0; return p->x; }
int f8(void) { struct s *p = null_or(1); if (IS_ERR(p)) return 0; int *x = &p->x; return p ? *x : 0; }
int f9(int n) { struct s *p = null_or(1); if (IS_ERR(p)) return 0; struct s *q = &p[n]; return p ? q->x : 0; }
int g1(void) { struct s *p = err_or(1); int r; if (!p) return 0; r = check(p); if (r) return r; return p->x; }
int g2(struct dev *d) { d->p = err_or(1); if (!d->p) return 0; if (check_dev(d)) return 0; return d->p->x; }
void g3(void) { struct dev d; d.q = null_or(1); if (IS_ERR(d.q)) return; fill(&d); }
int g4(struct dev *d) { return d->q->x; }
int g5(struct dev *d) { if (!d->on) return 0; return d->r->x; }
int g6(struct dev *d) { struct s *p = null_or(1); d->r = p; if (IS_ERR(p)) return 1; d->on = 1; return 0; }
int gate(struct s *p, int n) { if (!n) return 0; return p->x; }
int g7(void) { struct s *p = null_or(1); if (IS_ERR(p)) return 0; return gate(p, p != 0); }
)cpp"}});
  CHECK(lines(found) == Lines{});
}

TEST_CASE("error-pointer: two C files with a struct of one name",
          "[check][error-pointer]") {
  const auto found = errorPointers(
      {{"err.h", kErrHeader + "struct s *null_or(int);\n"},
       {"a.c", R"cpp(#include "err.h"
struct ctx { struct s *p; };
int store(struct ctx *c) { c->p = null_or(1); if (IS_ERR(c->p)) return 1; return 0; }
)cpp"},
       {"b.c", R"cpp(#include "err.h"
struct ctx { struct s *p; };
struct s one;
struct s *null_or(int n) { if (n) return NULL; return &one; }
int show(struct ctx *c) { return c->p->x; }
)cpp"}});
  CHECK(lines(found) == Lines{});
}

TEST_CASE("error-pointer: writes through references and lambdas",
          "[check][error-pointer]") {
  const auto found = errorPointers({{"a.cpp", R"cpp(
struct S { int x; };
extern S one;
S *bad() { return reinterpret_cast<S *>(-1L); }
bool make(S *&out);
template <class F> void run(F f) { f(); }
S *by_ref() { S *p = nullptr; if (!make(p)) return (S *)-1; return p; }
S *by_lambda() { S *p = nullptr; run([&] { p = &one; }); return p; }
S *by_alias() { S *p = nullptr; S *&r = p; r = &one; return p; }
S *once() { static S *p = nullptr; run([] { p = &one; }); return p; }
S *caught() {
  S *p;
  try { p = by_ref(); } catch (...) { p = nullptr; throw; }
  return p;
}
S *err_or(int n) { if (n) return (S *)-1; return &one; }
template <class T, class U> bool ne(const T &a, const U &b) { return a != b; }
int f1() { S *p = by_ref(); if (p == (S *)-1) return 0; return p->x; }
int f2() { S *p = by_lambda(); if (p == (S *)-1) return 0; return p->x; }
int f3() { S *p = by_alias(); if (p == (S *)-1) return 0; return p->x; }
int f4() { S *p = once(); if (p == (S *)-1) return 0; return p->x; }
int f5() { S *p = caught(); if (p == (S *)-1) return 0; return p->x; }
int f6() { S *p = err_or(1); if (!p) return 0; if (!ne(p, (S *)-1)) return 0; return p->x; }
int f7() { while (S *p = err_or(1)) return p->x; return 0; }
struct O { S *(*get)(int); S *(*other)(int) = err_or; O() : get(err_or) {} };
int f8(O &o) { S *p = o.get(1); if (!p) return 0; return p->x; }
)cpp"}});
  CHECK(lines(found) == Lines{"a.cpp:16", "a.cpp:24"});
}

TEST_CASE("error-pointer: names the read the failure reaches, and the caller "
          "that differs from the rest",
          "[check][error-pointer]") {
  std::string deep = "int deep(int a) { return a";
  for (int i = 0; i < 20000; ++i)
    deep += " + a";
  const auto found = errorPointers(
      {{"err.h", kErrHeader}, {"deep.c", deep + "; }\n"},
       {"a.c", R"cpp(#include "err.h"
struct dev { struct s *p; };
struct ops { struct s *(*get)(int); };
static struct s one;
struct s *null_or(int n) { if (n) return NULL; return &one; }
static struct s *get(int n) { if (n) return ERR_PTR(-5); return &one; }
const struct ops o1 = { get };
int guarded(struct dev *d) { if (!d->p) return 0; return d->p->x; }
int bare(struct dev *d) { return d->p->x; }
int store(struct dev *d) { d->p = null_or(1); if (IS_ERR(d->p)) return 1; return 0; }
int g1(const struct ops *o) { struct s *p = o->get(1); if (IS_ERR(p)) return 0; return p->x; }
int g2(const struct ops *o) { struct s *p = o->get(2); if (IS_ERR(p)) return 0; return p->x; }
int bad(const struct ops *o) { struct s *p = o->get(1); if (!p) return 0; return p->x; }
)cpp"}});
  CHECK(lines(found) == Lines{"a.c:10", "a.c:13"});
  REQUIRE(found.size() == 2);
  CHECK(mentions(found[0], "a.c:9:"));
}

TEST_CASE("error-pointer: a table's functions or its callers, whichever are "
          "fewer",
          "[check][error-pointer]") {
  const auto found = errorPointers({{"ops.h", R"cpp(#pragma once
struct Ops { int *(*open)(int); int *(*map)(int); };
inline int *fail() { return (int *)(void *)-1; }
extern int one;
)cpp"},
                                    {"ops.cpp", R"cpp(#include "ops.h"
int one;
static int *open_a(int n) { if (n) return nullptr; return &one; }
static int *open_b(int n) { if (n) return (int *)-1; return &one; }
static int *map_a(int n) { if (n) return (int *)-1; return &one; }
static int *map_b(int n) { if (n) return (int *)-1; return &one; }
extern const Ops a = {open_a, map_a};
extern const Ops b = {open_b, map_b};
)cpp"},
                                    {"use.cpp", R"cpp(#include "ops.h"
static int *open(const Ops &o) { return o.open(1); }
int f(const Ops &o) { int *p = o.open(1); if (!p) return 0; return *p; }
int g(const Ops &o) { int *p = open(o); if (!p) return 0; return *p; }
int h(const Ops &o) { int *p = o.map(1); if (!p) return 0; return *p; }
)cpp"}});
  CHECK(lines(found) == Lines{"ops.cpp:4", "use.cpp:5"});
  REQUIRE(found.size() == 2);
  CHECK(mentions(found[0], "open_b returns an error pointer, but f, which "
                           "calls it through 'open'"));
  CHECK(mentions(found[0], "2 calls through that member do so"));
}


// ---------------------------------------------------------------------------
// allocator-mismatch
// ---------------------------------------------------------------------------

namespace {
std::vector<Diagnostic> allocators(const std::map<std::string, std::string> &f) {
  return FactFixture(f).run("allocator-mismatch");
}
} // namespace

TEST_CASE("allocator-mismatch: a field allocated and released in two TUs",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"buffer.h", R"cpp(#pragma once
struct Buffer {
  char *text;
  int *numbers;
  int *mixed;
  char *given;
  char *escaped;
  char *copied;
};
char *read_text();
int *one_number();
void release_text(char *text);
void fill(char **out);
)cpp"},
                                {"make.cpp", R"cpp(#include "buffer.h"
#include <stdlib.h>
#include <string.h>
void make(Buffer *b, char *from, int n) {
  b->text = strdup(from);
  b->numbers = new int[n];
  if (n) b->mixed = new int[n];
  else b->mixed = (int *)malloc(4);
  b->given = from;
  b->escaped = (char *)malloc(4);
  fill(&b->escaped);
  char *copy = (char *)malloc(n);
  b->copied = copy;
}
char *read_text() { char *t = 0; t = (char *)malloc(9); return t; }
int *one_number() { return new int(3); }
void release_text(char *text) { delete[] text; }
)cpp"},
                                {"drop.cpp", R"cpp(#include "buffer.h"
#include <stdlib.h>
void drop(Buffer *b) {
  free(b->text);
  delete b->numbers;
  delete[] b->mixed;
  free(b->given);
  delete b->escaped;
  delete[] b->copied;
  release_text(b->text);
  delete[] read_text();
  int *one = one_number();
  free(one);
  delete one_number();
}
)cpp"}});
  CHECK(lines(found) == Lines{"drop.cpp:10", "drop.cpp:11", "drop.cpp:13",
                              "drop.cpp:5", "drop.cpp:9"});
}

TEST_CASE("allocator-mismatch: releases that depend, and stores out of sight",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"use.cpp", R"cpp(
#include <stdlib.h>
struct Box { char *a, *b, *c, *d, *e; union { char *f; char *g; }; };
struct Fill { Fill(char *&out); };
struct Base { virtual void take(char *p) { free(p); } };
struct Free { void operator()(char *p) const { if (p) free(p); } };
void by_kind(char *p, int kind) { if (kind) free(p); }
void by_exit(char *p, int kind) { if (!kind) return; free(p); }
void maybe(char *p, int kind) { if (kind) Free{}(p); }
void nonnull(char *p) { if (!p) return; Free{}(p); }
char *&slot(Box &x) { return x.b; }
void set(Box &x) {
  x.a = new char[1]; x.b = new char[1]; x.c = new char[1];
  x.d = new char[1]; x.f = new char[1];
  Fill fill(x.a);
  char *&alias = x.c;
}
void f(Box &x, Base &base) {
  free(x.a); free(x.b); free(x.c); free(x.f);
  by_kind(x.d, 0);
  by_exit(x.d, 0);
  maybe(x.d, 0);
  base.take(x.d);
  nonnull(x.d);
  Free{}(x.d);
  char *local = new char[2];
  auto change = [&local] { local = nullptr; };
  free(local);
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:24", "use.cpp:25"});
}

TEST_CASE("allocator-mismatch: the kernel's families, behind macros",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"mem.h", R"cpp(#pragma once
void *vzalloc_noprof(unsigned long n);
void *kmalloc_noprof(unsigned long n);
#define tagged(call) ({ __typeof__(call) _res; if (profiling()) _res = call; \
                        else _res = call; _res; })
#define vzalloc(n) ({ tagged(vzalloc_noprof(n)); })
#define kmalloc(n) ({ tagged(kmalloc_noprof(n)); })
int profiling();
void kfree(const void *p);
void vfree(const void *p);
void kvfree(const void *p);
struct Adapter { void *hal, *priv; };
)cpp"},
                                {"make.cpp", R"cpp(#include "mem.h"
void make(Adapter *a) { a->hal = vzalloc(8); a->priv = kmalloc(8); }
)cpp"},
                                {"drop.cpp", R"cpp(#include "mem.h"
void good(Adapter *a) { vfree(a->hal); kvfree(a->hal); kfree(a->priv); }
void bad(Adapter *a) {
  if (a->hal)
    kfree(a->hal);
}
)cpp"}});
  CHECK(lines(found) == Lines{"drop.cpp:5"});
}

TEST_CASE("allocator-mismatch: values that arrive another way",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"use.cpp", R"cpp(
#include <cstdlib>
#include <new>
#include <utility>
struct Default { char *data = new char[4]; void set() { data = (char *)malloc(4); }
                 ~Default() { delete[] data; } };
struct Swapped { char *data; };
void set(Swapped &s) { s.data = (char *)malloc(4); }
void drop(Swapped &s) { char *t = new char[3]; std::swap(s.data, t); delete[] s.data; }
struct Exchanged { char *data; };
void set(Exchanged &s) { s.data = (char *)malloc(4); }
void drop(Exchanged &s) { std::exchange(s.data, new char[3]); delete[] s.data; }
struct Library { char *data; };
void set(Library &s) { s.data = (char *)malloc(4); }
void decode(Library *out);
void drop() { Library s; decode(&s); delete[] s.data; }
struct Bound { char *data; int n; };
void set(Bound &s) { s.data = (char *)malloc(4); }
void fill(Bound &s) { auto &[d, n] = s; d = new char[3]; }
void drop(Bound &s) { delete[] s.data; }
struct Pointed { char *data; };
void set(Pointed &s) { s.data = (char *)malloc(4); }
void fill(Pointed &s) { char *Pointed::*m = &Pointed::data; s.*m = new char[3]; }
void drop(Pointed &s) { delete[] s.data; }

struct Node { Node *next; };
void free(Node *n) { delete n; }
void own_free() { Node *n = new Node; free(n); }
static char *strndup(const char *, int n) { return new char[n]; }
struct Name { char *text; };
void own_strndup(Name &n, const char *s) { n.text = strndup(s, 3); delete[] n.text; }

// Found: line 34 on.
struct Seen { char *data = new char[4]; Seen() {} ~Seen() { ::free(data); } };
struct Quiet { char *data; };
void set(Quiet &q) { q.data = new (std::nothrow) char[4]; }
void drop(Quiet &q) { ::free(q.data); }
void release(void *v) { char *p = static_cast<char *>(v); delete[] p; }
void release_and_clear(char *v) { delete[] v; v = nullptr; }
struct Handed { char *data; };
void set(Handed &h) { h.data = (char *)malloc(4); }
void drop(Handed &h) { release(h.data); }
void drop_too(Handed &h) { release_and_clear(h.data); }
)cpp"},
                                 {"replaced.cpp", R"cpp(
#include <cstdlib>
#include <new>
void *operator new(std::size_t n) { return malloc(n); }
void operator delete(void *p) noexcept { free(p); }
struct T { int x; };
void f() { T *t = new T; t->~T(); ::operator delete(t); }
)cpp"}});
  CHECK(lines(found) ==
        Lines{"use.cpp:34", "use.cpp:37", "use.cpp:42", "use.cpp:43"});
}

TEST_CASE("allocator-mismatch: an object given to a virtual function",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"use.cpp", R"cpp(
#include <cstdlib>
struct Seen { char *data; };
struct Hidden { char *data; };
struct Callbacks { virtual void on(Seen *) = 0; virtual void on(Hidden *) = 0; };
struct Middle : Callbacks { void on(Seen *) override = 0; };
struct Mine : Middle { void on(Seen *s) override { s->data = (char *)malloc(4); }
                       void on(Hidden *) override; };
void set(Hidden &h) { h.data = (char *)malloc(4); }
void call(Callbacks &c, Seen *s, Hidden *h) { c.on(s); c.on(h); }
void drop(Seen *s) { delete[] s->data; }
void drop(Hidden *h) { delete[] h->data; }
)cpp"}});
  CHECK(lines(found) == Lines{"use.cpp:11"});
}

TEST_CASE("allocator-mismatch: who else can store to a member",
          "[check][allocator-mismatch]") {
  const std::string start = R"cpp(
#include <cstdlib>
struct Part { int *p; };
struct Box { int *p; void decode(); int size() const; };
struct Big : Box { Part part; };
struct Writer { Writer(Box &); };
void external(Box *); void external(Big *); void look(const Box *);
void set(Box &b) { b.p = new int[3]; }
void set(Part &b) { b.p = new int[3]; }
)cpp";
  const auto find = [&](const std::string &code) {
    return lines(allocators({{"a.cpp", start + code}}));
  };
  const Lines found{"a.cpp:11"};
  const std::string drop = "void drop(Box &b) {\n free(b.p); }\n";
  CHECK(find(drop) == found);
  CHECK(find(drop + "void f(Box &b) { b.size(); look(&b); external((Box "
                    "*)nullptr); }") == found);
  CHECK(find(drop + "void f(Box &b) { b.decode(); }") == Lines{});
  CHECK(find(drop + "void f(Box &b) { Writer w(b); }") == Lines{});
  CHECK(find(drop + "void f(Big &b) { external(&b); }") == Lines{});
  CHECK(find("void drop(Big &b) {\n free(b.part.p); }\n"
             "void f(Big &b) { external(&b); }") == Lines{});
  CHECK(find(drop + "Box library(); void f() { Box b = library(); }") ==
        Lines{});
  CHECK(find(drop + "struct Many { Box all[2]; }; void external(Many &);\n"
                    "void f(Many &m) { external(m); }") == Lines{});
  CHECK(find(drop + "void f(Box &b) { int *&r{b.p}; r = nullptr; }") ==
        Lines{});
  // A body that sees the type only as incomplete is still a body.
  CHECK(lines(allocators({{"a.cpp", start + drop +
                                        "void f(Box &b) { external(&b); }"},
                          {"b.cpp", "struct Box; void external(Box *) {}"}})) ==
        found);
  CHECK(find(drop + "void f(Box &b) { b.decode(); }\n"
                    "void Box::decode() { p = nullptr; }") == found);
}

TEST_CASE("allocator-mismatch: a program's own strndup and free",
          "[check][allocator-mismatch]") {
  const std::string use = R"cpp(
#include <cstdlib>
extern "C" char *strndup(const char *, size_t) noexcept;
void f(const char *s) { char *p = strndup(s, 3); delete[] p; }
void g() { char *p = new char[3]; free(p); }
)cpp";
  CHECK(lines(allocators({{"use.cpp", use}})) ==
        Lines{"use.cpp:4", "use.cpp:5"});
  CHECK(lines(allocators({{"use.cpp", use}, {"own.cpp", R"cpp(
#include <cstddef>
extern "C" char *strndup(const char *, size_t n) noexcept { return new char[n]; }
extern "C" void free(void *p) noexcept { delete[] (char *)p; }
)cpp"}})) == Lines{});
}

TEST_CASE("allocator-mismatch: braces, null results and releases of null",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"a.cpp", R"cpp(
#include <cstdlib>
struct Empty { int *p{}; void make() { p = new int[3]; }
               ~Empty() { free(p); } };
struct Braced { int *p; Braced() : p{new int[3]} {}
                ~Braced() { free(p); } };
int *none() { return nullptr; }
void maybe(bool b) { int *p = b ? new int[2] : none(); free(p); }
void drop_null(int *p) { p = nullptr; free(p); }
void drop_other(int *p) { int *&r = p; r = (int *)malloc(4); free(p); }
void drop_then_null(int *p) { free(p); p = nullptr; }
struct Node { bool slab; int refs; };
void put_slab(Node *n) { if (n->slab && --n->refs == 0) free(n); }
void put(Node *n) { if (n && --n->refs == 0) free(n); }
void a() { int *p = new int; drop_null(p); }
void b() { int *p = new int; drop_other(p); }
void c() { int *p = new int; drop_then_null(p); }
void d() { Node *n = new Node; put_slab(n); }
void e() { Node *n = new Node; put(n); }
)cpp"},
                                 {"k.c", R"cpp(
void *vmalloc_noprof(unsigned long); void *krealloc_noprof(void *, unsigned long, unsigned);
#define krealloc(...) krealloc_noprof(__VA_ARGS__)
void *grow(void) { void *p = vmalloc_noprof(3); return krealloc(p, 4, 0); }
)cpp"}});
  CHECK(lines(found) == Lines{"a.cpp:17", "a.cpp:19", "a.cpp:4", "a.cpp:6",
                              "a.cpp:8", "k.c:4"});
}

TEST_CASE("allocator-mismatch: code that is left out, references, contents",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"a.cpp", R"cpp(
#include <cstdlib>
void left_out() { char *p = new char[3]; if constexpr (sizeof(int) == 1) free(p); else delete[] p; }
void kept() { char *p = new char[3]; if constexpr (sizeof(int) == 4) free(p); else delete[] p; }
void rebound(char *p) { char *&r = p; free(r); r = new char[2]; delete[] r; }
void if_text(char *p) { if (*p) free(p); }
void if_first(char *p) { if (p[0]) free(p); }
void f() { char *p = new char[4]{}; if_text(p); if_first(p); delete[] p; }
struct Transfer { Transfer(char *p) { free(p); } };
void g() { char *p = new char[4]; Transfer t(p); }
)cpp"},
                                 {"b.c", R"cpp(
void *vmalloc(unsigned long); void vfree(void *); void kfree(void *);
struct A { int a; }; void *krealloc_array(void *, unsigned long, unsigned long, int);
#define drop(p) _Generic((p), struct A *: vfree(p), default: kfree(p))
void f(void) { struct A *a = vmalloc(3); drop(a); }
void g(void) { int *a = vmalloc(3); drop(a); }
void *h(void) { int *a = vmalloc(3); return krealloc_array(a, 1, 2, 3); }
)cpp"}});
  CHECK(lines(found) ==
        Lines{"a.cpp:10", "a.cpp:4", "b.c:6", "b.c:7"});
}

TEST_CASE("allocator-mismatch: what decides whether a function releases",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"use.c", R"cpp(
void *vmalloc(unsigned long); void kfree(const void *); void pool_put(void *);
#define USE_POOL 1
struct node { int slab, refs; };
struct holder { struct node *a, *b, *c, *d; struct { int x; } *odd; };
static void put(struct node *n) { if (n->slab) { kfree(n); return; } pool_put(n); }
static void put_configured(struct node *n) { if (USE_POOL) pool_put(n); else kfree(n); }
static void put_counted(struct node *n) { if (!n) return; if (--n->refs == 0) kfree(n); }
void f(struct holder *h) {
  h->a = vmalloc(8); h->b = vmalloc(8); h->c = vmalloc(8); h->odd = vmalloc(8);
  put(h->a);
  put_configured(h->b);
  put_counted(h->c);
  kfree(((__typeof__(h->odd))h->odd));
  kfree(&(*(__typeof__(*h->odd) *)h->odd));
}
)cpp"}});
  CHECK(lines(found) == Lines{"use.c:13", "use.c:14"});
  for (const Diagnostic &diag : found)
    for (const std::string &entity : diag.entities)
      CHECK(entity.find('/') == std::string::npos);
}

TEST_CASE("allocator-mismatch: many locals that hold each other",
          "[check][allocator-mismatch]") {
  std::string text = "#include <cstdlib>\nvoid f(int n) {\n  char *p0 = "
                     "(char *)malloc(1);\n";
  for (int i = 1; i <= 16; ++i) {
    const std::string to = "p" + std::to_string(i),
                      from = "p" + std::to_string(i - 1);
    text += "  char *" + to + " = " + from + ";\n";
    for (int k = 0; k < 5; ++k)
      text += "  if (n) " + to + " = " + from + ";\n";
  }
  const auto found = allocators({{"use.cpp", text + "  delete[] p9;\n}\n"}});
  CHECK(found.size() == 1);
}

TEST_CASE("allocator-mismatch: allocators of a class or a namespace are not "
          "the library's",
          "[check][allocator-mismatch]") {
  const auto found = allocators({{"use.cpp", R"cpp(
#include <stdlib.h>
#include <new>
struct Pooled {
  void *operator new(size_t n) { return malloc(n); }
  void operator delete(void *p) { free(p); }
};
namespace pool { void *malloc(size_t n) { return new char[n]; } }
struct Owner {
  Pooled *pooled;
  char *raw;
  Pooled *placed;
};
void make(Owner &o, void *memory) {
  o.pooled = new Pooled;
  o.raw = static_cast<char *>(pool::malloc(3));
  o.placed = ::new (memory) Pooled;
}
void drop(Owner &o) {
  free(o.pooled);
  delete[] o.raw;
  free(o.placed);
}
)cpp"}});
  CHECK(lines(found) == Lines{});
}


// ---------------------------------------------------------------------------
// uninitialized-callback-field
// ---------------------------------------------------------------------------

namespace {
std::vector<Diagnostic>
callbackFields(const std::map<std::string, std::string> &f) {
  return FactFixture(f).run("uninitialized-callback-field");
}
const char *const kOpsHeader = R"cpp(#pragma once
struct Ops {
  int id;
  void (*open)(int);
  void (*close)(int);
  void (*unused)(int);
};
void do_open(int);
void do_close(int);
void set_close(Ops *ops);
void set_close_deeper(Ops *ops);
void only_reads(const Ops *ops);
void outside(Ops *ops);
Ops *make_and_leave_close();
)cpp";
const char *const kOpsUse = R"cpp(#include "ops.h"
void use(Ops *ops) {
  if (ops->close) ops->close(ops->id);
  ops->open(1);
}
void set_close(Ops *ops) { ops->close = do_close; }
void set_close_deeper(Ops *ops) { set_close(ops); }
void only_reads(const Ops *ops) { if (ops->id) do_open(ops->id); }
)cpp";
} // namespace

TEST_CASE("callback-field: a member no code sets on the returned object",
          "[check][callback-field]") {
  const auto found = callbackFields({{"ops.h", kOpsHeader},
                                     {"use.cpp", kOpsUse},
                                     {"make.cpp", R"cpp(#include "ops.h"
#include <stdlib.h>
#include <string.h>
Ops *left() {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  if (!ops) return 0;
  ops->open = do_open;
  only_reads(ops);
  return ops;
}
Ops *all_here() {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  ops->open = do_open; ops->close = 0;
  return ops;
}
Ops *by_helper() {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  ops->open = do_open; set_close_deeper(ops);
  return ops;
}
Ops *cleared() {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  memset(ops, 0, sizeof(*ops));
  ops->open = do_open;
  return ops;
}
Ops *copied(const Ops &from) {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  *ops = from;
  return ops;
}
Ops *unknown_helper() {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  ops->open = do_open; outside(ops);
  return ops;
}
Ops *from_calloc() {
  Ops *ops = (Ops *)calloc(1, sizeof(Ops));
  ops->open = do_open;
  return ops;
}
)cpp"}});
  CHECK(lines(found) == Lines{"make.cpp:5"});
  REQUIRE(found.size() == 1);
  CHECK(mentions(found[0], "never sets 'close'"));
}

TEST_CASE("callback-field: a caller may finish the object",
          "[check][callback-field]") {
  const auto found = callbackFields({{"ops.h", kOpsHeader},
                                     {"use.cpp", kOpsUse},
                                     {"make.cpp", R"cpp(#include "ops.h"
#include <stdlib.h>
Ops *make_and_leave_close() {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  ops->open = do_open;
  return ops;
}
)cpp"},
                                     {"finish.cpp", R"cpp(#include "ops.h"
Ops *finish() {
  Ops *ops = make_and_leave_close();
  set_close(ops);
  return ops;
}
)cpp"}});
  CHECK(lines(found) == Lines{});
}

namespace {
const std::string kTableHeader = R"cpp(#pragma once
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
typedef struct Ops { int id; void (*open)(int); void (*close)(int); } Ops;
void f1(int);
static inline Ops *incomplete(void) {
  Ops *o = (Ops *)malloc(sizeof(Ops)); o->open = f1; return o; }
void use(Ops *o);
)cpp";
const std::string kTableUse = R"cpp(#include "ops.h"
void f1(int n) {}
void use(Ops *o) { if (o->close) o->close(1); o->open(2); }
)cpp";
} // namespace

TEST_CASE("callback-field: allocators that clear, or that may",
          "[check][callback-field]") {
  const auto found = callbackFields(
      {{"ops.h", kTableHeader}, {"use.c", kTableUse}, {"a.c", R"cpp(#include "ops.h"
#define __GFP_ZERO 0x100u
#define GFP_KERNEL 0x1u
void *kmalloc_noprof(size_t n, unsigned flags); int profiled(void);
#define hook(call) ({ __typeof__(call) res; if (profiled()) res = call; else res = call; res; })
#define kmalloc(...) hook(kmalloc_noprof(__VA_ARGS__))
static inline void *kzalloc(size_t n, unsigned flags) { return kmalloc(n, flags | __GFP_ZERO); }
static void *mixed(size_t n, int zero) { if (zero) return calloc(1, n); return malloc(n); }
static void *cleared(size_t n) { void *p; if (!n) return malloc(1); p = malloc(n); memset(p, 0, n); return p; }
static void *plain(size_t n) { return kmalloc(n, GFP_KERNEL); }
Ops *by_kzalloc(void) { Ops *o = kzalloc(sizeof *o, GFP_KERNEL); o->open = f1; return o; }
Ops *by_flag(void) { Ops *o = kmalloc(sizeof *o, GFP_KERNEL | __GFP_ZERO); o->open = f1; return o; }
Ops *by_mixed(void) { Ops *o = mixed(sizeof *o, 1); o->open = f1; return o; }
Ops *by_cleared(void) { Ops *o = cleared(sizeof *o); o->open = f1; return o; }
Ops *by_kmalloc(void) { Ops *o = kmalloc(sizeof *o, GFP_KERNEL); o->open = f1; return o; }
Ops *by_plain(void) { Ops *o = plain(sizeof *o); o->open = f1; return o; }
Ops *rest(void) { Ops *o = malloc(sizeof *o); o->id = 1;
  memset(&o->open, 0, sizeof *o - offsetof(Ops, open)); return o; }
)cpp"}});
  CHECK(lines(found) == Lines{"a.c:15", "a.c:16", "ops.h:8"});
}

TEST_CASE("callback-field: finished after a wrapper, a store or a copy",
          "[check][callback-field]") {
  const std::pair<std::string, std::string> after[] = {
      {"a wrapper", "Ops *wrap(void) { Ops *o = incomplete(); if (!o) return "
                    "0; return o; }\n"
                    "void g(void) { Ops *o = wrap(); o->close = f1; }\n"},
      {"a store", "struct Own { Ops *ops; };\n"
                  "void init(struct Own *w) { w->ops = incomplete(); }\n"
                  "void attach(struct Own *w) { w->ops->close = f1; }\n"},
      {"a store and a call",
       "struct Own { Ops *ops; };\n"
       "static void finish(Ops *o) { o->close = f1; }\n"
       "void init(struct Own *w) { w->ops = incomplete(); }\n"
       "void attach(struct Own *w) { finish(w->ops); }\n"},
      {"a copy", "extern const Ops standard;\n"
                 "void g(void) { Ops *o = incomplete(); *o = standard; }\n"},
      {"the library", "void ext_finish(Ops *);\n"
                      "void g(void) { Ops *o = incomplete(); ext_finish(o); }\n"},
      {"one TU of two", "void g(void) { Ops *o = incomplete(); o->close = f1; "
                        "use(o); }\n"},
  };
  for (const auto &[how, code] : after) {
    INFO(how);
    CHECK(lines(callbackFields({{"ops.h", kTableHeader},
                                {"use.c", kTableUse},
                                {"a.c", "#include \"ops.h\"\n" + code}})) ==
          Lines{});
  }
  // Without any of them, one finding for the header's function.
  CHECK(lines(callbackFields({{"ops.h", kTableHeader},
                              {"use.c", kTableUse},
                              {"a.c", "#include \"ops.h\"\n"}})) ==
        Lines{"ops.h:8"});
}

TEST_CASE("callback-field: methods, references, unions and guarded reads",
          "[check][callback-field]") {
  const auto found = callbackFields({{"a.cpp", R"cpp(
#include <cstdlib>
void f1(int); bool ok();
struct Method { void (*go)(int); void init() { go = f1; } void other() {} };
void run(Method *t) { t->go(1); }
Method *by_method() { Method *t = new Method; t->init(); return t; }
struct Ref { void (*a)(int); void (*b)(int); };
void put(void (*&slot)(int)) { slot = f1; }
void run(Ref *r) { r->a(1); r->b(1); }
Ref *by_reference() { Ref *r = new Ref; auto &s = r->a; s = f1; put(r->b); return r; }
union Either { void (*a)(int); void (*b)(int); };
void run(Either *u) { u->a(1); u->b(1); }
Either *one_of() { Either *u = new Either; u->a = f1; return u; }
struct Flagged { bool has; void (*cb)(int); };
void run(Flagged *f) { if (f->has) f->cb(1); }
Flagged *without() { Flagged *f = new Flagged; f->has = false; return f; }
struct Bad { void (*go)(int); void other() {} };
void run(Bad *t) { t->go(1); }
Bad *bad() { Bad *t = new Bad; t->other(); if (!ok()) { delete t; return nullptr; } return t; }
)cpp"}});
  CHECK(lines(found) == Lines{"a.cpp:19"});
}

TEST_CASE("callback-field: which factory a caller finishes",
          "[check][callback-field]") {
  const std::string start = R"cpp(
#include <cstdio>
#include <cstdlib>
struct Ops { int id; void (*cb)(); };
void f(); void fill(Ops *o) { o->cb = f; }
void run(Ops *o) { o->cb(); }
Ops *good() { Ops *o = new Ops; o->id = 1; return o; }
)cpp";
  const std::string bad =
      "Ops *bad() { Ops *o = new Ops; printf(\"%d\", o->id); return o; }\n";
  const auto find = [&](const std::string &code) {
    return lines(callbackFields({{"a.cpp", start + code}}));
  };
  // Only the factory that is finished.
  CHECK(find(bad + "void g() { good()->cb = f; }") == Lines{"a.cpp:8"});
  CHECK(find(bad + "void g() { fill(good()); }") == Lines{"a.cpp:8"});
  CHECK(find("extern const Ops standard;\n"
             "void g() { Ops *o = good(); *o = standard; }") == Lines{});
  CHECK(find("void g(bool b) { Ops *o = b ? good() : nullptr; if (o) o->cb = "
             "f; }") == Lines{});
  CHECK(find("void g(Ops *o) { if (!o) o = good(); o->cb = f; }") == Lines{});
  CHECK(find("void g() { Ops *o = good(); Ops *p = o; p->cb = f; run(o); }") ==
        Lines{});
  CHECK(find("void init(Ops &); void g() { Ops *o = good(); init(*o); }") ==
        Lines{});
  CHECK(find("void (*finish)(Ops *) = fill; void g() { finish(good()); }") ==
        Lines{});
  CHECK(find("int finish(Ops *o) { fill(o); return 1; }\n"
             "int at_start = finish(good());") == Lines{});
  CHECK(find("struct Own { Ops *ops; }; void g(Own *w) { w->ops = good(); "
             "Ops *o = w->ops; o->cb = f; }") == Lines{});
  CHECK(find("Ops *wrap() { Ops *a = good(); Ops *b = a; return b; }\n"
             "void g() { wrap()->cb = f; }") == Lines{});
  CHECK(find("void g() { Ops *o = good(); (*o).cb = f; }") == Lines{});
  CHECK(find("struct Init { Init(Ops *o) { o->cb = f; } };\n"
             "void g() { Ops *o = good(); Init i(o); }") == Lines{});
  CHECK(find("struct Init { Init(Ops *o) { o->cb = f; } };\n"
             "void g() { Init i(good()); }") == Lines{});
  CHECK(find("void init(Ops &); void g() { init(*good()); }") == Lines{});
  CHECK(find("struct Base { virtual void init(Ops *) {} };\n"
             "void g(Base &b) { b.init(good()); }") == Lines{});
  CHECK(find("struct Init { void go(Ops *o) { o->cb = f; } };\n"
             "void g(Init *i) { (*i).go(good()); }") == Lines{});
  CHECK(find("struct Own { Ops *ops; }; void (*finish)(Ops *) = fill;\n"
             "void g(Own &w) { w.ops = good(); finish(w.ops); }") == Lines{});
  CHECK(find("void init(Ops **); void g() { Ops *o = good(); init(&o); }") ==
        Lines{});
  CHECK(find("void g() { Ops *o = good(); o[0].cb = f; }") == Lines{});
  // Another object of the type.
  CHECK(find("void g() { fill(new Ops); (new Ops)->cb = f; }") ==
        Lines{"a.cpp:7"});
  CHECK(find("void g(const Ops &); void h() { g(*good()); }") ==
        Lines{"a.cpp:7"});
  // Reached through a pointer or a virtual function: any.
  CHECK(find("Ops *(*make)() = good;\n"
             "void g() { Ops *o = make(); o->cb = f; }") == Lines{});
  CHECK(find("struct Base { virtual Ops *make() = 0; };\n"
             "struct Mine : Base { Ops *make() override { Ops *o = new Ops; "
             "o->id = 1; return o; } };\n"
             "void g(Base &b) { Ops *o = b.make(); fill(o); good()->cb = f; "
             "}") == Lines{});
  CHECK(find("bool h() { Ops *o = new Ops; o->id = 2; return o; }\n"
             "void g() { fill(good()); }") == Lines{});
}

TEST_CASE("callback-field: what is no read, and what allocates",
          "[check][callback-field]") {
  const std::string start = R"cpp(
#include <cstdlib>
struct Ops { int id; void (*cb)(); };
void f(); void fill(Ops *o) { o->cb = f; } void noop(Ops *o) { o->id = 2; }
Ops *make() { Ops *o = new Ops; o->id = 1; return o; }
)cpp";
  const auto find = [&](const std::string &code) {
    return lines(callbackFields({{"a.cpp", start + code}}));
  };
  CHECK(find("") == Lines{});
  CHECK(find("auto slot = &make()->cb;") == Lines{});
  CHECK(find("void g(Ops *o) { (void)o->cb; const auto &r = o->cb; }") ==
        Lines{});
  CHECK(find("void g(Ops *o) { o->cb(); } void h() { fill(make()); }\n"
             "Ops *braced() { Ops *o{new Ops}; Ops *p = o; p->id = 1; "
             "return o; }") == Lines{"a.cpp:7"});
  CHECK(find("struct Self { void (*cb)(Self *); int n; }; struct Own { Self *s; "
             "};\nvoid g(Own &w) { w.s->cb(w.s); }\n"
             "Self *self() { Self *s = new Self; s->n = 1; return s; }") ==
        Lines{"a.cpp:8"});
  CHECK(find("void g(Ops *(&all)[2]) { for (Ops *o : all) o->cb(); }") ==
        Lines{"a.cpp:5"});
  CHECK(find("void g(Ops *o) { o->cb(); } void h() { fill(make()); }\n"
             "void d() { Ops *o = new Ops; o->id = 1; return (void)o; }") ==
        Lines{});
  // Read before the other member is.
  CHECK(find("void g(Ops *o) { if (!o->cb || !o->id) return; o->cb(); }") ==
        Lines{"a.cpp:5"});
  CHECK(find("void g(Ops *o) { if (!o->id || !o->cb) return; o->cb(); }") ==
        Lines{});
  const std::string use = "void g(Ops *o) { o->cb(); }\n";
  CHECK(find(use + "void h() { fill(make()); }\n"
                   "struct A { virtual void *get() { return malloc(16); } };\n"
                   "struct B : A { void *get() override { return calloc(1, 16); "
                   "} };\n"
                   "Ops *from(A &a) { Ops *o = (Ops *)a.get(); o->id = 1; "
                   "return o; }") == Lines{});
  const std::string pick = "void h() { fill(make()); }\n"
                           "template <bool B> Ops *pick() { Ops *o = new Ops; "
                           "if constexpr (B) fill(o); else noop(o); return o; }\n";
  CHECK(find(use + pick + "Ops *a = pick<true>(); Ops *b = pick<false>();") ==
        Lines{"a.cpp:8"});
  CHECK(find(use + pick + "Ops *b = pick<false>(); Ops *a = pick<true>();") ==
        Lines{"a.cpp:8"});
}

TEST_CASE("callback-field: templates, initializers and allocation flags",
          "[check][callback-field]") {
  const std::string make = R"cpp(
#include <cstdlib>
struct Ops { int id; void (*cb)() = nullptr; };
void f();
template <bool Set> Ops *make() {
  Ops *o = (Ops *)malloc(sizeof(Ops)); if constexpr (Set) o->cb = f; o->id = 1; return o; }
)cpp";
  const std::string read = "auto read = make<false>()->cb;\n";
  CHECK(lines(callbackFields({{"a.cpp", make + read + "Ops *t = make<true>();"}})) ==
        Lines{"a.cpp:6"});
  CHECK(lines(callbackFields({{"a.cpp", make + "Ops *t = make<true>();" + read}})) ==
        Lines{"a.cpp:6"});
  const auto found = callbackFields({{"k.c", R"cpp(
#define GFP_KERNEL 1u
#define __GFP_ZERO 2u
void *kmalloc(unsigned long, unsigned); void *kmalloc_node(unsigned long, unsigned, int);
struct ops { int id; void (*cb)(void); };
void run(struct ops *o) { o->cb(); }
struct ops *by_const(void) { const unsigned flags = GFP_KERNEL | __GFP_ZERO;
  struct ops *o = kmalloc(sizeof *o, flags); o->id = 1; return o; }
struct ops *by_macro(void) { struct ops *o = ({ void *p = kmalloc(sizeof *o, GFP_KERNEL);
  __builtin_memset(p, 0, sizeof *o); p; }); o->id = 1; return o; }
struct ops *by_node(int node) {
  struct ops *o = kmalloc_node(sizeof *o, GFP_KERNEL, node); o->id = 1; return o; }
struct ops *by_variable(int z) { unsigned flags = GFP_KERNEL; if (z) flags |= __GFP_ZERO;
  struct ops *o = kmalloc(sizeof *o, flags); o->id = 1; return o; }
)cpp"}});
  CHECK(lines(found) == Lines{"k.c:12"});
}

TEST_CASE("callback-field: two C files with a struct of one name",
          "[check][callback-field]") {
  const auto found = callbackFields({{"a.c", R"cpp(#include <stdlib.h>
struct ctx { int n; void (*cb)(int); };
struct ctx *ctx_new(void) { struct ctx *c = malloc(sizeof *c); c->n = 1; return c; }
)cpp"},
                                     {"b.c", R"cpp(
struct ctx { void (*cb)(int); };
void run(struct ctx *c) { c->cb(1); }
)cpp"}});
  CHECK(lines(found) == Lines{});
}

TEST_CASE("callback-field: a header's function counts once",
          "[check][callback-field]") {
  const std::string header = R"cpp(#pragma once
struct Ops { void (*open)(int); };
void f1(int);
inline Ops *good() { Ops *o = new Ops; o->open = f1; return o; }
)cpp";
  const auto found = callbackFields(
      {{"ops.h", header},
       {"a.cpp", "#include \"ops.h\"\nOps *bad() { Ops *o = new Ops; return o; "
                 "}\nOps *a() { return good(); }\n"},
       {"b.cpp", "#include \"ops.h\"\nvoid run(Ops *o) { o->open(1); }\nOps "
                 "*b() { return good(); }\n"}});
  REQUIRE(lines(found) == Lines{"a.cpp:2"});
  CHECK(mentions(found[0], "1 of the 2 functions"));
}

TEST_CASE("callback-field: new without a constructor leaves the memory",
          "[check][callback-field]") {
  const auto found = callbackFields({{"ops.h", kOpsHeader},
                                     {"use.cpp", kOpsUse},
                                     {"make.cpp", R"cpp(#include "ops.h"
Ops *plain() { Ops *ops = new Ops; ops->open = do_open; return ops; }
Ops *value() { Ops *ops = new Ops(); ops->open = do_open; return ops; }
Ops *braces() { Ops *ops = new Ops{}; ops->open = do_open; return ops; }
struct Built { Built(); void (*run)(int); };
void go(Built *b) { b->run(1); }
Built *built() { Built *b = new Built; return b; }
)cpp"}});
  CHECK(lines(found) == Lines{"make.cpp:2"});
}

TEST_CASE("callback-field: an object finished where it is kept",
          "[check][callback-field]") {
  const auto found = callbackFields({{"ops.h", kOpsHeader},
                                     {"use.cpp", kOpsUse},
                                     {"make.cpp", R"cpp(#include "ops.h"
#include <stdlib.h>
#define MAKE(name) Ops *name() { \
    Ops *ops = (Ops *)malloc(sizeof(Ops)); ops->open = do_open; return ops; }
MAKE(kept)
MAKE(handed)
MAKE(either)
Ops *by_address() {
  Ops *ops = (Ops *)malloc(sizeof(Ops));
  ops->open = do_open;
  void (**slot)(int) = &ops->close;
  *slot = do_close;
  return ops;
}
struct Owner { Ops *ops; };
void own(Owner &o) { o.ops = kept(); o.ops->close = do_close; }
void own2(Owner &o) { o.ops = handed(); set_close(o.ops); }
void own3(bool c) { Ops *ops; if (c) ops = either(); else ops = 0;
                    if (!c) ops = by_address(); ops->close = do_close; }
)cpp"}});
  CHECK(lines(found) == Lines{});
}
