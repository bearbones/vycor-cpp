# allocator-mismatch

**Default:** off · **Severity:** warning, note when a TU failed to parse ·
**Groups:** none

Reports memory released by a function of another family than the one that
allocated it: `malloc` released with `delete`, `new[]` with `delete` or
`free`, the kernel's `vmalloc` with `kfree`. Compilers and the Clang static
analyzer see such a pair inside one function. This check joins the two over
the whole program, when the memory passes through a member, a function's
result or a function that releases its parameter.

```cpp
// load.cpp
image->pixels = static_cast<uint8_t *>(malloc(size));

// image.cpp
Image::~Image() { delete[] pixels; }
```

```bash
vycor-cpp check --build-path build --source-list sources.txt \
  --checks=-all,allocator-mismatch
```

```
image.cpp:3:19: [allocator-mismatch] Memory is released by another family
than allocated it: Image::~Image passes 'pixels' to delete[], but it comes
from malloc (load at load.cpp:12:44), and no allocation that reaches it is
one delete[] accepts.
```

## Families

| Allocated by | Released by |
|---|---|
| `malloc`, `calloc`, `realloc`, `strdup`, `aligned_alloc`, ... | `free`, `realloc` |
| `new` | `delete` |
| `new[]` | `delete[]` |
| `kmalloc`, `kzalloc`, `kstrdup`, `kmemdup`, ... | `kfree`, `krealloc`, `kvfree` |
| `vmalloc`, `vzalloc`, ... | `vfree`, `kvfree` |
| `kvmalloc`, `kvzalloc`, ... | `kvfree` |

A class's own `operator new`, placement `new` other than `std::nothrow`,
direct calls of `operator new` and `operator delete`, and functions of the
same names in a namespace, with C++ linkage or with a body among the sources
belong to none.

## What is reported

A release whose value is known: every value the member, local variable or
function result can take, over the whole program, is null or an allocation
of a family the release does not accept. One value of unknown origin, or
one the release accepts, is enough to stay silent. A member's value becomes
unknown when its address is taken, it is bound to a non-const reference, or
its object is given, by a pointer or reference that is not const, to a
function, a method or a constructor whose body is not indexed, or is
returned by one. For a virtual function, the body of one overrider is
enough.

A function releases its parameter when it does so on every path, or only
tests that parameter, or a count it holds (`if (--n->refs == 0)`), first.
One that another parameter, a member or a constant decides has no family.

## Limits

- A member that is allocated by two families and released by one of them is
  not reported. Which one it holds usually depends on a flag beside it.
- Members of unions are not tracked.
- Wrappers whose body is not indexed are unknown.
- A call through a pointer to a function is taken to reach a function whose
  body is indexed.
- Stores through `memcpy`, or by a function that takes the object as
  `void *`, are not seen. When such a store is the only one of another
  family, a release that is right is reported.
- Enabling the check turns `--checkpoint` off for the whole run. It adds no
  parse.
