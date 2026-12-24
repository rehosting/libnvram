Introduction
============

This is a library that emulates the behavior of the NVRAM peripheral, by
storing key-value pairs into a `tmpfs` mounted at `MOUNT_POINT` (default:
`/firmadyne/libnvram`).

Upon first access of a NVRAM-related function, the emulated peripheral is
initialized as follows:

1. The NVRAM filesystem is mounted
2. Built-in default values are loaded from the `NVRAM_DEFAULTS` macro
3. A built-in list of system-specific default value sources, defined by
   the `NVRAM_DEFAULTS_PATH` macro, is iteratively checked and loaded. This
   includes native functions (`NATIVE()` macro), text files on the filesystem
   (`PATH()` macro), and loaded symbols of type `char *[]` (`TABLE()` macro).
4. System-specific override values are loaded from keys located at
   `OVERRIDE_POINT` (default: `/firmadyne/libnvram.override`)

The library is preloaded into every program of a firmware, so it can't rely on
the firmware's C runtime library (libc). A function that one libc lacks can stop
a program from starting, and libcs differ in the layout of structures such as
`struct dirent`. The library makes its own system calls (`libinject_syscall.h`)
and has the few string and file functions it needs (`libinject_libc.h`).

What belongs to the program still comes from its libc: `malloc`, as the program
frees what `nvram_get` returns, `vsnprintf` and `vsscanf` for the program's own
format strings, and `environ`. These are weak symbols: without one, the functions
that need it fail and the rest work.

Only `libinject_*` functions are exported. Penguin adds the names that a
firmware's own library would have, such as `nvram_get`, when it links the library.

Usage
=====

Build the library, and copy it into the firmware image:

`cp libnvram.so /firmadyne/libnvram.so`

Create the NVRAM storage directories on the filesystem:

`mkdir -p /firmadyne/libnvram/`
`mkdir -p /firmadyne/libnvram.override/`

This will be automatically loaded by the instrumented kernel through
`LD_PRELOAD` by modifications to `init/main.c`.

Notes
=====

This library is alpha quality. In particular, memory safety of string
operations has not been checked, there may be concurrency bugs, and it uses
some nasty hacks. Additionally, various firmware have different calling
semantics for NVRAM-related functions, which may not be supported by this
library, or may be mutually incompatible with other devices.

A failing NVRAM function typically causes the `init` process to crash during
system startup, potentially with a NULL pointer dereference. This is because
some firmware assume that NVRAM-related functions will never
return NULL, making it difficult to debug. Resolving this typically requires
manual reverse engineering to identify the crashing function, and modifying
the NVRAM library by defining a default value, adding a source of default
values, or writing a shim function to call into this library to perform a
NVRAM-related operation.

Tests
-----

`tests/run.py` builds the library for every ABI and runs it under QEMU user
mode with glibc, musl and uClibc (the machine's own ABI directly). It says what it needs with `--help`. Failures
that are known are in `tests/expected-failures.txt`, with the reason.

Pull requests are greatly appreciated!
