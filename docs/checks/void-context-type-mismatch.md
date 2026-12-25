# void-context-type-mismatch

**Default:** off · **Severity:** warning · **Groups:** none

Reports an object handed through a `void *` to a function that casts it to
an unrelated type. C callback interfaces carry a context this way, so the
compiler cannot compare the type a caller passes with the type the
callback expects, and the two are usually written in different files.

```c
/* irq.c */
static irqreturn_t handle_rx(int irq, void *data) {
  struct engine *eng = data;
  ...
}

/* probe.c */
request_irq(irq, handle_rx, 0, name, dev);  /* dev is a net_device * */
```

```bash
vycor-cpp check --build-path build --source-list sources.txt \
  --checks=-all,void-context-type-mismatch
```

```
probe.c:12:3: [void-context-type-mismatch] An object is read as an unrelated
type through a void pointer: probe passes a 'struct net_device *' as the
context of handle_rx, which casts it to 'struct engine *' at irq.c:3:24.
Neither type holds the other at its start.
```

## What a function expects

A function expects a type for a `void *` parameter when every cast of the
parameter in its body is to a pointer to that one record type (a class,
struct or union), or a pointer to such pointers. A parameter it only
hands on to other functions gets what they expect. Nothing is expected of
a parameter that is assigned, offset (`(struct header *)p - 1`), cast to
several types, or cast only under a condition: another parameter may then
say what it is.

## Which function receives an object

- **A direct call:** the object is the argument. A virtual call that an
  override may answer is not followed.
- **A registration:** a call passes the function and the object together.
  The library functions that do this are known (`pthread_create`, `qsort`,
  `bsearch`, `sqlite3_exec`, the kernel's `request_irq` family and a few
  more). For any other function the check reads its body: it must call the
  function with the object, store the two in members that some function
  later calls one with the other (`s->handler(irq, s->data)`), or pass
  both to a function that does.
- **A pair of members:** the function and the object are stored to such
  members of one object, by assignment or in an initializer.

A registration whose path to the call is not found is not reported. When a
function stores several functions and several objects to the same members,
which belong together is not known, and none is reported.

## Which types agree

Two types can share an address, and are not reported, when

- they are the same type;
- one is the other's base class, first member, or union member, to any
  depth, and lies at offset zero. A base class at another offset is
  reported: the cast from `void *` does not adjust the pointer;
- both start with a member of the same name and type (a common header);
- either is raw storage: an array of bytes at its start makes up at least
  half of it, or it has no members, as the unit an allocator counts in;
- the definition of one of them is not known: no TU that casts, passes or
  takes it as a parameter in its own source file sees the definition.

## Limits

- Objects of non-record types (`int *`, `char *`) are not compared.
- The object's type is the one its pointer has at the call. A pointer that
  was already a `void *` has none.
- Enabling the check turns `--checkpoint` off for the whole run. It adds no
  parse.
