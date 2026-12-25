# uninitialized-callback-field

**Default:** off · **Severity:** warning, note when a TU failed to parse ·
**Groups:** none

Reports a function that allocates an object, leaves the memory as the
allocator gave it, and returns the object without setting a
function-pointer member that other code reads. The reader's null check does
not help: the member holds whatever was in the memory before.

```c
/* kem_ntru.c */
KEM *kem_ntru_new(void) {
  KEM *kem = malloc(sizeof(KEM));
  kem->encaps = ntru_encaps;
  kem->decaps = ntru_decaps;
  return kem;                 /* encaps_derand was added to KEM later */
}

/* kem.c */
if (kem->encaps_derand == NULL) return ERROR;
return kem->encaps_derand(ct, ss, pk, seed);
```

It happens when a member is added to a table that many files fill in, so no
single file looks wrong.

```bash
vycor-cpp check --build-path build --source-list sources.txt \
  --checks=-all,uninitialized-callback-field
```

```
kem_ntru.c:2:14: [uninitialized-callback-field] A function pointer is left
uninitialized: kem_ntru_new returns a 'KEM' from memory that is not cleared
and never sets 'encaps_derand', which kem_encaps_derand reads at
kem.c:2:10. 31 of the 32 functions that allocate one set it.
```

The fix is to set the member, to null if the function has none, or to
allocate cleared memory.

## What is reported

A function that

- holds, in a local variable with one value, memory from `malloc`,
  `kmalloc` or another allocator that does not clear it, from a function
  that only returns such memory, or from `new T` for a `T` without a
  constructor;
- returns that variable; and
- never sets the member: not itself, not in a function it hands the
  pointer to, at any depth and in any TU, and not in a caller that sets it
  on the result, nor where the program keeps such an object
  (`owner->ops->close = f`).

A member nothing reads is not reported, nor one that is read only after a
member of any object was tested, as in `if (ops->has_close) ops->close();`.
An allocation with `__GFP_ZERO` among its flags, or with flags from a
variable that is not constant, counts as cleared.

## What counts as setting every member

`memset`, also of the part that starts at a member, `*p = value`, and
handing the pointer to a function without an indexed body, through a
function pointer, or to anything the check does not follow. In all these
cases nothing is reported for the object.

## Limits

- Paths are not followed. A member set on one branch only counts as set.
- Only function-pointer members are considered. A plain member may be
  meant to stay unset until used; a function pointer that is read is
  called.
- An object stored elsewhere rather than returned is not examined, nor is
  a table of function pointers that is embedded in another object.
- A member that is set through a pointer kept in another object, or returned
  by a virtual function or a function pointer, counts as set for every object
  of the type.
- Memory that is held as `void *` before it gets its type is not followed.
- Enabling the check turns `--checkpoint` off for the whole run. It adds no
  parse.
