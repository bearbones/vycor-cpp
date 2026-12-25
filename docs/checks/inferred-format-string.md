# inferred-format-string

**Default:** off · **Severity:** warning, note when not proven ·
**Groups:** none

Reports text that is not a literal passed as the format of a printf-style
wrapper that does not carry `__attribute__((format))`, with no argument
after it. A `%` in the text then reads arguments that were never passed,
and `%n` writes through one.

The compiler's `-Wformat-security` reports the same mistake only for
functions declared with the attribute. A project's own error or log
function often has none, and the forwarding that shows what it is usually
sits in another file. This check infers the wrappers over the whole
program instead. [CVE-2026-63073](https://github.com/openssl/openssl/commit/0cc20b322639919aa423e90799d9a57c3b4b76ca)
in OpenSSL is one such call:

```c
/* err_blocks.c: no attribute, forwards to BIO_vsnprintf */
void ERR_set_error(int lib, int reason, const char *fmt, ...);

/* cmp_vfy.c: str is a name from the peer's certificate */
ERR_raise_data(ERR_LIB_CMP, CMP_R_UNEXPECTED_SENDER,
               str != NULL ? str : "<unknown>");
```

```bash
vycor-cpp check --build-path build --source-list sources.txt \
  --checks=-all,inferred-format-string
```

```
cmp_vfy.c:736:13: [inferred-format-string] Text that is not a literal is
used as a format string: ossl_cmp_msg_check_update passes 'str != ((void
*)0) ? str : "<unknown>"' to ERR_set_error, which hands it to a
printf-style function as the format, and no argument follows it. ...
```

The fix is to pass `"%s"` and the text. Declaring the wrapper with
`__attribute__((format(printf, N, M)))` lets the compiler check every call
of it, and this check then leaves those calls to the compiler.

## What is a wrapper

A function that passes its own character-pointer parameter as a format,
together with arguments of its own. Those are a variable argument list
(`...`, a `va_list`, or a template parameter pack), or later parameters, as
in `Error(const char *msg, const char *str = nullptr, int pos = 0)`, whose
body formats `msg` with `str` and `pos`. The format must be that of

- a function the compiler knows as printf-style: the C library's
  functions, or any declared with the attribute; or
- another wrapper, in any TU.

A method that a wrapper overrides counts as one, so a call through the
base class is seen. The parameter must reach the format directly or
through a local variable; one copied into a buffer first does not count.

## What is reported

A call of a wrapper that writes no argument after the format, where the
format can be something other than literal text. Parameters left to their
defaults are not written. Literal text is

- a string literal, a null pointer, `__func__`;
- either side of `?:` being such, or a local pointer only ever given such;
- a `const` variable, or an element of a global table initialized with
  literals that no function in the TU writes to;
- the result of a function that returns only literals, in any TU (for a
  virtual function, of every overrider too), or of `strerror` and its
  relatives;
- a `gettext`-style translation of literal text.

A function whose definition no TU holds may return anything. When a TU
failed to parse, it may have held the definition, and the finding is a
note.

When the format is the caller's own parameter
(`void report(const char *m) { set_error(1, m); }`), its callers decide,
those of a method it overrides included:

| Its callers pass | Result |
|---|---|
| text that is not a literal | a warning at the inner call, naming one such caller |
| only literals, one with a `%` | a warning at the inner call |
| only literals without a `%` | nothing |
| (none is indexed) | a note |

When that caller is itself a wrapper, as in
`if (brief) log(format); else log(format, n);`, only text passed to it
directly, with arguments and not a literal, counts: a `%` in a literal is
expected there, and a call without arguments is reported on its own.

A `static` function in a header is a separate function in each TU that
includes it. The worst of the copies is reported, once.

## Limits

- A call that passes arguments after a format that is not a literal is
  not reported: a format chosen at run time is common and usually comes
  from a table.
- A function whose last parameter is the format, as in
  `print(values, count, format)`, formats something else it was given and is
  not reported.
- A table that another TU writes to is taken for its initializer.
- The check does not know where text comes from. A finding whose text
  cannot hold a `%`, such as an algorithm's name, is not exploitable, but
  it is the same mistake and has the same fix.
- A wrapper reached only through a function pointer is not a call of a
  known function and is not seen.
- Functions declared in system headers are not wrappers unless they carry
  the attribute.
- The facts come from fresh parses. Enabling the check turns
  `--checkpoint` off for the whole run.

The wrappers and the calls are collected per TU in phase 1 and joined once
after it, so the check adds no parse and works with `--isolate-workers`.
