#ifndef LIBNVRAM_LIBINJECT_LIBC_H
#define LIBNVRAM_LIBINJECT_LIBC_H

/*
 * The few libc functions that lib_inject needs, written on top of
 * libinject_syscall6 so that nothing is imported from the target's libc.
 *
 * Calling the target's would need its libc to have the function, and to agree
 * with the musl headers this is built with. Neither holds everywhere: uClibc
 * can be cut down to what one firmware uses, and struct dirent differs between
 * libcs.
 *
 * Everything here is static, returns -errno for an error, and leaves the
 * program's errno alone. libc is still right for what belongs to the program:
 * memory it will free(), and its own format strings. See LIBINJECT_OPTIONAL.
 */

#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>

#include "libinject_syscall.h"

/* Declares a libc function or variable that the target may not have. Its
 * address is NULL then, so check before using it. */
#define LIBINJECT_OPTIONAL(name) extern __typeof(name) name __attribute__((weak))

#define LIBINJECT_FN static __attribute__((unused))

/* Hides a pointer's value from the compiler. Without it, clang turns the loops
 * below into calls to the libc functions they replace. */
#define LIBINJECT_OPAQUE(p) __asm__("" : "+r"(p))

#define LIBINJECT_ENOENT 2
#define LIBINJECT_EINTR 4
#define LIBINJECT_EISDIR 21

/* Strings */

LIBINJECT_FN size_t libinject_strlen(const char *s) {
    const char *p = s;
    while (*p) {
        p++;
        LIBINJECT_OPAQUE(p);
    }
    return p - s;
}

LIBINJECT_FN void libinject_memzero(void *dst, size_t n) {
    char *p = dst;
    for (; n && (uintptr_t)p % sizeof(long); n--) {
        *p++ = 0;
        LIBINJECT_OPAQUE(p);
    }
    for (; n >= sizeof(long); n -= sizeof(long)) {
        /* volatile: the memory's real type is the caller's */
        *(volatile long *)p = 0;
        p += sizeof(long);
        LIBINJECT_OPAQUE(p);
    }
    for (; n; n--) {
        *p++ = 0;
        LIBINJECT_OPAQUE(p);
    }
}

LIBINJECT_FN void libinject_memcpy(void *dst, const void *src, size_t n) {
    char *d = dst;
    const char *s = src;
    for (; n; n--) {
        *d++ = *s++;
        LIBINJECT_OPAQUE(d);
    }
}

/* Appends src to the string dst, a buffer of size bytes. Always terminates it.
 * Returns 0 if src had to be cut. */
LIBINJECT_FN int libinject_append(char *dst, size_t size, const char *src) {
    size_t len = libinject_strlen(dst), n = libinject_strlen(src);
    int fits = n < size - len;
    if (!fits) n = size - len - 1;
    libinject_memcpy(dst + len, src, n);
    dst[len + n] = '\0';
    return fits;
}

/* "%d". No division: 32-bit Arm calls a libgcc function for it. */
LIBINJECT_FN void libinject_itoa(char out[12], int val) {
    static const unsigned int powers[] = {
        1000000000, 100000000, 10000000, 1000000, 100000, 10000, 1000, 100, 10, 1
    };
    unsigned int u = val, i = 0;
    if (val < 0) {
        *out++ = '-';
        u = -u;
    }
    while (i < 9 && u < powers[i]) i++;
    for (; i < 10; i++) {
        char digit = '0';
        while (u >= powers[i]) {
            u -= powers[i];
            digit++;
        }
        *out++ = digit;
    }
    *out = '\0';
}

/* strtol(s, end, 10), without errno. */
LIBINJECT_FN long libinject_strtol(const char *s, const char **end) {
    const char *p = s;
    unsigned long val = 0, limit = LONG_MAX;
    int neg = 0;
    *end = s;
    while (*p == ' ' || (*p >= '\t' && *p <= '\r')) p++;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    limit += neg;
    for (; *p >= '0' && *p <= '9'; *end = ++p) {
        unsigned long digit = *p - '0';
        if (val > LONG_MAX / 10 || val * 10 > limit - digit) val = limit;
        else val = val * 10 + digit;
    }
    return neg ? -val : val;
}

/* Files */

LIBINJECT_FN int libinject_open(const char *path, int flags) {
    return libinject_syscall6(SYS_openat, AT_FDCWD, (long)path, flags | O_CLOEXEC, 0666, 0, 0);
}

LIBINJECT_FN void libinject_close(int fd) {
    libinject_syscall6(SYS_close, fd, 0, 0, 0, 0, 0);
}

/* flock(), again if a signal interrupts it. */
LIBINJECT_FN int libinject_flock(int fd, int op) {
    int ret;
    do ret = libinject_syscall6(SYS_flock, fd, op, 0, 0, 0, 0); while (ret == -LIBINJECT_EINTR);
    return ret;
}

LIBINJECT_FN int libinject_exists(const char *path) {
    return libinject_syscall6(SYS_faccessat, AT_FDCWD, (long)path, 0, 0, 0, 0) == 0;
}

LIBINJECT_FN int libinject_unlink(const char *path) {
    return libinject_syscall6(SYS_unlinkat, AT_FDCWD, (long)path, 0, 0, 0, 0);
}

/* A signal mask, as the kernel has it: 128 signals on MIPS, 64 elsewhere. */
#ifdef __mips__
typedef struct { unsigned long bits[16 / sizeof(long)]; } libinject_sigset;
#else
typedef struct { unsigned long bits[8 / sizeof(long)]; } libinject_sigset;
#endif

LIBINJECT_FN void libinject_block_signals(libinject_sigset *old) {
    libinject_sigset all;
    size_t i;
    for (i = 0; i < sizeof(all.bits) / sizeof(long); i++) all.bits[i] = -1UL;
    libinject_syscall6(SYS_rt_sigprocmask, SIG_SETMASK, (long)&all, (long)old, sizeof(all), 0, 0);
}

LIBINJECT_FN void libinject_restore_signals(const libinject_sigset *old) {
    libinject_syscall6(SYS_rt_sigprocmask, SIG_SETMASK, (long)old, 0, sizeof(*old), 0, 0);
}

/* Reads until buf is full or the file ends. Returns the number of bytes read,
 * or an error if there were none. */
LIBINJECT_FN long libinject_read(int fd, void *buf, size_t size) {
    size_t done = 0;
    while (done < size) {
        long n = libinject_syscall6(SYS_read, fd, (long)buf + done, size - done, 0, 0, 0);
        if (n == -LIBINJECT_EINTR) continue;
        if (n < 0 && !done) return n;
        if (n <= 0) break;
        done += n;
    }
    return done;
}

/* Writes all of buf. Returns 0 or an error. */
LIBINJECT_FN int libinject_write(int fd, const void *buf, size_t size) {
    while (size) {
        long n = libinject_syscall6(SYS_write, fd, (long)buf, size, 0, 0, 0);
        if (n == -LIBINJECT_EINTR) continue;
        if (n < 0) return n;
        buf = (const char *)buf + n;
        size -= n;
    }
    return 0;
}

/* Replaces what is in the file path with the size bytes of val. If they don't fit
 * on the file system, what was there stays. Returns 0 or an error.
 * Needs a lock against other writers. */
LIBINJECT_FN int libinject_replace(const char *path, const char *val, size_t size) {
    /* The smallest page. A file that isn't empty has one, so this much always fits. */
    enum { PAGE = 4096 };
    int flags = O_WRONLY | (size <= PAGE ? O_TRUNC : 0);
    int created = 0, ret;
    long old = 0;
    int fd = libinject_open(path, flags);

    if (fd == -LIBINJECT_ENOENT) {
        created = 1;
        fd = libinject_open(path, flags | O_CREAT);
    }
    if (fd < 0) return fd;

    if (size > PAGE && !created) {
        old = libinject_syscall6(SYS_lseek, fd, 0, SEEK_END, 0, 0, 0);
        if (old < 0) old = 0; /* Not a regular file */
    }
    /* First the part that needs more space */
    ret = size > (size_t)old ? libinject_write(fd, val + old, size - old) : 0;
    if (ret == 0 && old) {
        libinject_syscall6(SYS_lseek, fd, 0, SEEK_SET, 0, 0, 0);
        ret = libinject_write(fd, val, size < (size_t)old ? size : (size_t)old);
        if (size < (size_t)old) old = size;
        else old = 0;
    }
    if (ret < 0 || old) libinject_syscall6(SYS_ftruncate, fd, old, 0, 0, 0, 0);
    libinject_close(fd);
    if (ret < 0 && created) libinject_unlink(path);
    return ret;
}

/* A directory listing. Close fd when done. */
typedef struct {
    int fd;
    int pos, len;
    /* The kernel fills this with struct linux_dirent64. */
    char buf[1024] __attribute__((aligned(8)));
} libinject_dir;

LIBINJECT_FN int libinject_opendir(libinject_dir *dir, const char *path) {
    dir->pos = dir->len = 0;
    dir->fd = libinject_open(path, O_DIRECTORY | O_RDONLY);
    return dir->fd >= 0;
}

/* The next name, or NULL. Valid until the next call. */
LIBINJECT_FN const char *libinject_readdir(libinject_dir *dir) {
    enum { RECLEN = 16, NAME = 19 };
    char *entry;
    if (dir->pos >= dir->len) {
        dir->pos = 0;
        dir->len = libinject_syscall6(SYS_getdents64, dir->fd, (long)dir->buf,
                                      sizeof(dir->buf), 0, 0, 0);
        if (dir->len <= 0) return NULL;
    }
    entry = dir->buf + dir->pos;
    dir->pos += *(uint16_t *)(entry + RECLEN);
    return entry + NAME;
}

#endif
