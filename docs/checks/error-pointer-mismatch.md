# error-pointer-mismatch

**Default:** off · **Severity:** warning · **Groups:** none

A function that returns a pointer reports failure with a null pointer, or
with an error pointer: a small negative number made into one, as
`ERR_PTR(-ENOMEM)` in the Linux kernel, or `MAP_FAILED`. The type is the
same, so nothing stops a caller from testing for the wrong one. The check
reports a result that is tested for one kind only, can be the other, and is
then dereferenced.

```c
/* crtc.c */
struct crtc *crtc_create(struct device *dev) {
  planes = planes_create(dev);
  if (IS_ERR(planes))
    return NULL;
  crtc = kzalloc(sizeof(*crtc), GFP_KERNEL);
  if (!crtc)
    return ERR_PTR(-ENOMEM);
  ...
}

/* bind.c */
crtc = crtc_create(dev);
if (IS_ERR(crtc))
  return PTR_ERR(crtc);
crtc->port = port;
```

```bash
vycor-cpp check --build-path build --source-list sources.txt \
  --checks=-all,error-pointer-mismatch
```

```
bind.c:2:8: [error-pointer-mismatch] A failure is not recognized: bind tests
the result of crtc_create only for an error pointer, but it can be a null
pointer (crtc_create, crtc.c:5:5), which is then dereferenced at bind.c:5:7.
```

## What a function returns

A function can return null when one of its return statements holds a null
constant, and an error pointer when one holds `ERR_PTR(...)`,
`ERR_CAST(...)` of a pointer that can be one, or `(void *)-1`. `mmap`,
`mremap`, `shmat` and `sbrk` are known to return the last. A result of
another function that is returned brings that function's failures along,
less those tested for before: after `if (!p) return ERR_PTR(-ENOMEM);`,
`return p` is not null.

A call through a member that holds a function can return what any function
stored to that member returns. Either side may then be the one that is
wrong. The finding is at one driver's `return ERR_PTR(...)` when most callers
of the member test for null and there are no fewer of them than functions
that return one, and at the callers otherwise.

A function of a header that is a single `return NULL;` or
`return ERR_PTR(...);` stands for a feature that is not compiled in, and
does not count.

## What a caller tests

`!p`, `if (p)` and comparisons with null test for null. `IS_ERR(p)`,
`PTR_ERR_OR_ZERO(p)` and comparisons with `(void *)-1` test for an error
pointer. `IS_ERR_OR_NULL(p)`, a conversion to an integer, a comparison with
another pointer, and passing the pointer to a function whose integer result
is used, or that is called within a condition, count as a test for both.

The result is dereferenced when the caller does so (`p->x`, `*p`, `p[i]`),
passes it to a function that dereferences that parameter without a test of
its own, or leaves it in a member that some function dereferences without
one. A dereference that depends on something else the caller can know, a
parameter or a member, as in `if (!d->ready) return;`, does not count for
those two.

## Limits

- A result that is never tested is not reported.
- Whether the caller can reach the failing return is not known: a function
  that returns null only for an argument the caller never passes is
  reported.
- Tests are read in source order. A value is unknown after two branches
  that leave different ones, after a loop without a condition or a `switch`
  that assigns it, and at a label that only a `goto` reaches: a function
  whose failures all leave through `goto out;` returns nothing that is known.
- Virtual calls are not followed.
- Enabling the check turns `--checkpoint` off for the whole run. It adds no
  parse.
