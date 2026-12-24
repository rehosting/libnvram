#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>

#include "nvram.h"
#include "config.h"
#include "libinject_libc.h"
#include "portalcall.h"
#include "strings.h"

/* What nvram_get returns is freed by the program, so it has to come from the
 * program's own malloc. The program's format strings and va_lists go to its own
 * libc too. A program without one of these can't use the functions that need
 * it: they fail. */
LIBINJECT_OPTIONAL(malloc);
LIBINJECT_OPTIONAL(vsnprintf);
LIBINJECT_OPTIONAL(vsscanf);

/* Debugging only: DEBUG=1 makes lib_inject need the target's stderr and fprintf. */
#define PRINT_MSG(fmt, ...) do { if (DEBUG) { fprintf(stderr, "%s: "fmt, __FUNCTION__, __VA_ARGS__); } } while (0)

/* A key is one file name, so a longer one can't exist. */
#define KEY_PATH_SIZE (sizeof(MOUNT_POINT) + NAME_MAX)

/* Global variables */
static int init = 0;
/* Bitmask of which nvram ops to report to the host (0 = none). */
#define NVRAM_LOG_GET 1   /* get hit/miss (107/108) */
#define NVRAM_LOG_SET 2   /* set/clear    (109/110) */
static volatile int logging_enabled = 0;
#define FIRMAE_NVRAM 1

// The program's signal mask, while this process has the lock.
static libinject_sigset saved_signals;

// Signals wait until the lock is released. A handler that uses NVRAM would
// otherwise wait forever for the call that it interrupted.
// Returns -1 if there is no lock to take.
static int _libinject_dir_lock() {
    libinject_sigset signals;
    int dirfd;
    // If not initialized, check for existing mount before triggering NVRAM init
    if (!init) {
        PRINT_MSG("%s\n", "Triggering NVRAM initialization!");
        libinject_nvram_init();
    }

    dirfd = libinject_open(MOUNT_POINT, O_DIRECTORY | O_RDONLY);
    if(dirfd < 0) {
       PRINT_MSG("Couldn't open %s\n", MOUNT_POINT);
       return -1;
    }
    libinject_block_signals(&signals);
    if(libinject_flock(dirfd, LOCK_EX) < 0) {
       PRINT_MSG("Couldn't lock %s\n", MOUNT_POINT);
       libinject_restore_signals(&signals);
       libinject_close(dirfd);
       return -1;
    }
    saved_signals = signals; // The lock protects it from other threads
    return dirfd;
}

static void _libinject_dir_unlock(int dirfd) {
    libinject_sigset signals = saved_signals;
    if (dirfd < 0) return;
    if(libinject_flock(dirfd, LOCK_UN) < 0) {
       PRINT_MSG("Couldn't unlock %s\n", MOUNT_POINT);
    }
    libinject_close(dirfd);
    libinject_restore_signals(&signals);
}

// Sets path to key's file. Returns 0 if key is too long to be a file name, or has
// a "/../" in it, which would lead out of the store.
static int _libinject_key_path(char path[KEY_PATH_SIZE], const char *key) {
    const char *p;
    path[0] = '\0';
    libinject_append(path, KEY_PATH_SIZE, MOUNT_POINT);
    if (!libinject_append(path, KEY_PATH_SIZE, key)) return 0;
    for (p = path; *p; p++) {
        if (p[0] == '/' && p[1] == '.' && p[2] == '.' && (p[3] == '/' || !p[3])) return 0;
    }
    return 1;
}

// Tells the host about an access, if it asked for that kind (an NVRAM_LOG_*).
static void _libinject_report(int kind, unsigned long op, const char *path, const char *val) {
    if (!(logging_enabled & kind)) return;
    while ((int)portal_call2(op, (unsigned long)path,
                             val ? (unsigned long)val : libinject_strlen(path)) == 1) {
        PAGE_IN(path);
        if (val) PAGE_IN(val);
    }
}

// Formats into a buffer of BUFFER_SIZE bytes. Returns 0 if the program has no vsnprintf.
static int _libinject_format(char *buf, const char *fmt, va_list va) {
    if (!vsnprintf) return 0;
    vsnprintf(buf, BUFFER_SIZE, fmt, va);
    return 1;
}

// A copy of s that the program can free().
static char *_libinject_strdup(const char *s) {
    size_t size = libinject_strlen(s) + 1;
    char *copy = malloc ? malloc(size) : NULL;
    if (copy) libinject_memcpy(copy, s, size);
    return copy;
}

int libinject_ret_1() {
    return E_SUCCESS; // 1
}

int libinject_ret_0() {
    return E_FAILURE; // 0
}

int libinject_ret_1_arg(char* a1) {
    return E_SUCCESS; //1
}

int libinject_ret_0_arg(char* a1) {
    return E_FAILURE; // 0
}


int libinject_nvram_init(void) {
    if (!init) {
        // If we haven't initialized yet, check if we should be logging events
        logging_enabled = portal_call2(111, 0, 0);
    }
    init = 1;
    return E_SUCCESS;
}

int libinject_nvram_reset(void) {
    PRINT_MSG("%s\n", "Reseting NVRAM...");

    if (libinject_nvram_clear() != E_SUCCESS) {
        PRINT_MSG("%s\n", "Unable to clear NVRAM!");
        return E_FAILURE;
    }
    return E_SUCCESS;
}

int libinject_nvram_clear(void) {
    char path[KEY_PATH_SIZE];
    const char *name;
    libinject_dir dir;
    int ret = E_SUCCESS;
    int dirfd;
    int rv;

    PRINT_MSG("%s\n", "Clearing NVRAM...");

    dirfd = _libinject_dir_lock();

    if (!libinject_opendir(&dir, MOUNT_POINT)) {
        _libinject_dir_unlock(dirfd);
        PRINT_MSG("Unable to open directory %s!\n", MOUNT_POINT);
        return E_FAILURE;
    }

    while ((name = libinject_readdir(&dir))) {
        if (name[0] == '.') {
            PRINT_MSG("Skipping %s\n", name);
            continue;
        }

        _libinject_key_path(path, name);
        PRINT_MSG("%s\n", path);

        rv = libinject_unlink(path);
        if (rv < 0 && rv != -LIBINJECT_ENOENT) {
            PRINT_MSG("Unable to unlink %s!\n", path);
            ret = E_FAILURE;
            continue;
        }
        // Clear is really a bunch of unsets
        _libinject_report(NVRAM_LOG_SET, 110, path, NULL);
    }

    libinject_close(dir.fd);
    _libinject_dir_unlock(dirfd);
    return ret;
}

int libinject_nvram_close(void) {
    PRINT_MSG("%s\n", "Closing NVRAM...");
    return E_SUCCESS;
}

// Finds an entry in a list, or returns NULL.
static char *_libinject_list_find(char *list, const char *val) {
    char *end;
    for (; *list; list = *end ? end + 1 : end) {
        char separator;
        int differs;
        for (end = list; *end && *end != LIST_SEP[0]; end++);
        if (end == list) continue;
        separator = *end;
        *end = '\0';
        differs = libinject_strcmp(list, val);
        *end = separator;
        if (!differs) return list;
    }
    return NULL;
}

int libinject_nvram_list_add(const char *key, const char *val) {
    char temp[BUFFER_SIZE];

    PRINT_MSG("%s + %s\n", key, val);

    if (libinject_nvram_get_buf(key, temp, BUFFER_SIZE) != E_SUCCESS) {
        return libinject_nvram_set(key, val);
    }

    if (!key || !val) {
        return E_FAILURE;
    }

    if (libinject_strlen(temp) + 1 + libinject_strlen(val) + 1 > BUFFER_SIZE) {
        return E_FAILURE;
    }

    if (_libinject_list_find(temp, val)) {
        return E_SUCCESS;
    }

    // Replace terminating NULL of list with LIST_SEP
    if (temp[0]) {
        libinject_append(temp, BUFFER_SIZE, LIST_SEP);
    }
    libinject_append(temp, BUFFER_SIZE, val);

    return libinject_nvram_set(key, temp);
}

char *libinject_nvram_list_exist(const char *key, const char *val, int magic) {
    // Static, as the result points into it.
    static char match[BUFFER_SIZE];
    char temp[BUFFER_SIZE];

    if (libinject_nvram_get_buf(key, temp, BUFFER_SIZE) != E_SUCCESS) {
        return (magic == LIST_MAGIC) ? NULL : (char *)E_FAILURE;
    }

    PRINT_MSG("%s ?in %s (%s)\n", val, key, temp);

    if (!val) {
        return (magic == LIST_MAGIC) ? NULL : (char *) E_FAILURE;
    }

    if (!_libinject_list_find(temp, val)) {
        return (magic == LIST_MAGIC) ? NULL : (char *) E_FAILURE;
    }
    if (magic != LIST_MAGIC) return (char *) E_SUCCESS;
    match[0] = '\0';
    libinject_append(match, sizeof(match), val);
    return match;
}

int libinject_nvram_list_del(const char *key, const char *val) {
    char temp[BUFFER_SIZE];
    char *pos;
    const char *rest;

    if (libinject_nvram_get_buf(key, temp, BUFFER_SIZE) != E_SUCCESS) {
        return E_SUCCESS;
    }

    PRINT_MSG("%s = %s - %s\n", key, temp, val);

    if (!val) {
        return E_FAILURE;
    }

    if (!(pos = _libinject_list_find(temp, val))) {
        return E_SUCCESS;
    }
    rest = pos + libinject_strlen(val);
    if (*rest) {
        rest++; // The separator after it
    } else if (pos != temp) {
        pos--; // The last entry: the separator before it
    }
    libinject_memcpy(pos, rest, libinject_strlen(rest) + 1);

    return libinject_nvram_set(key, temp);
}

char *libinject_nvram_get(const char *key) {
// Some routers pass the key as the second argument, instead of the first.
// We attempt to fix this directly in assembly for MIPS if the key is NULL.
#if defined(mips)
    if (!key) {
        asm ("move %0, $a1" :"=r"(key));
    }
#endif
    char temp[BUFFER_SIZE];
    return libinject_nvram_get_buf(key, temp, BUFFER_SIZE) == E_SUCCESS ? _libinject_strdup(temp) : NULL;
}

char *libinject_nvram_safe_get(const char *key) {
    char* ret = libinject_nvram_get(key);
    return ret ? ret : _libinject_strdup("");
}

char *libinject_nvram_default_get(const char *key, const char *val) {
    char *ret = libinject_nvram_get(key);

    PRINT_MSG("%s = %s || %s\n", key, ret, val);

    if (ret) {
        return ret;
    }

    if (val && libinject_nvram_set(key, val)) {
        return libinject_nvram_get(key);
    }

    return NULL;
}

int libinject_nvram_get_buf(const char *key, char *buf, size_t sz) {
    char path[KEY_PATH_SIZE];
    size_t len;
    long got;
    int fd;
    int dirfd;

    if (!buf) {
        PRINT_MSG("NULL output buffer, key: %s!\n", key);
        return E_FAILURE;
    }
    libinject_memzero(buf, sz);

    if (!key) {
        PRINT_MSG("NULL input key, buffer: %s!\n", buf);
#ifdef FIRMAE_NVRAM
            return E_SUCCESS;
#else
            return E_FAILURE;
#endif
    }

    PRINT_MSG("%s\n", key);

    // Before taking the lock, check if the key exists, if not bail
    if (!_libinject_key_path(path, key) || !libinject_exists(path)) {
        if (!init) {
            libinject_nvram_init();
        }
        _libinject_report(NVRAM_LOG_GET, 107, path, NULL);
#ifdef FIRMAE_NVRAM
        // Key doesn't exist, so the value is empty, as buf is now
        return E_SUCCESS;
#else
        return E_FAILURE;
#endif
    }

    dirfd = _libinject_dir_lock();

    if ((fd = libinject_open(path, O_RDONLY)) < 0) {
        // We just checked without the lock, but it's empty after we took the lock
        // Someone must have just deleted it. Slow path but not wrong.
        _libinject_dir_unlock(dirfd);
        PRINT_MSG("Unable to open key: %s! Set default value to \"\"\n", path);
        _libinject_report(NVRAM_LOG_GET, 107, path, NULL);
#ifdef FIRMAE_NVRAM
            //If key value is not found, make the default value to ""
            //if (!strcmp(key, "noinitrc")) // Weird magic constant from FirmAE
            //    return E_FAILURE;
            return E_SUCCESS;
#else
            return E_FAILURE;
#endif
    }

    PRINT_MSG("\n\n[NVRAM] %d %s\n\n", (int)libinject_strlen(key), key);
    _libinject_report(NVRAM_LOG_GET, 108, path, NULL);

    if (sz > 1 && (got = libinject_read(fd, buf, sz - 1)) > 0) {
        // The value is a string: clear anything after its end.
        len = libinject_strlen(buf);
        libinject_memzero(buf + len, got - len);
    }

    libinject_close(fd);
    _libinject_dir_unlock(dirfd);
    PRINT_MSG("= \"%s\"\n", buf);

    return E_SUCCESS;
}

int libinject_nvram_get_int(const char *key) {
    char path[KEY_PATH_SIZE];
    char buf[32]; // The integer's ASCII representation, or its bytes
    const char *endptr;
    int ret = 0;
    int dirfd;
    int fd;
    long got, val;

    if (!key) {
        PRINT_MSG("%s\n", "NULL key!");
        return E_FAILURE;
    }

    PRINT_MSG("%s\n", key);

    // Before taking the lock, check if the key exists, if not bail
    if (!_libinject_key_path(path, key) || !libinject_exists(path)) {
        return E_FAILURE;
    }

    dirfd = _libinject_dir_lock();

    if ((fd = libinject_open(path, O_RDONLY)) < 0) {
        PRINT_MSG("Unable to open key: %s!\n", path);
        _libinject_dir_unlock(dirfd);
        return E_FAILURE;
    }
    got = libinject_read(fd, buf, sizeof(buf) - 1);
    libinject_close(fd);
    _libinject_dir_unlock(dirfd);

    if (got <= 0) {
        PRINT_MSG("Unable to read key: %s!\n", path);
        return E_FAILURE;
    }
    buf[got] = '\0';

    // Attempt to convert the read string to an integer
    val = libinject_strtol(buf, &endptr);
    if ((endptr != buf && *endptr == '\n') || *endptr == '\0') {
        ret = (int)val; // Successfully converted ASCII to integer
    } else if (got >= (long)sizeof(ret)) {
        libinject_memcpy(&ret, buf, sizeof(ret)); // A binary integer
    } else {
        PRINT_MSG("Unable to read key as binary int: %s!\n", path);
        return E_FAILURE;
    }

    PRINT_MSG("= %d\n", ret);
    return ret;
}

int libinject_nvram_getall(char *buf, size_t len) {
    char path[KEY_PATH_SIZE];
    const char *name;
    libinject_dir dir;
    size_t pos = 0, start;
    long got;
    int ret = E_SUCCESS;
    int dirfd;
    int fd;

    if (!buf || !len) {
        PRINT_MSG("%s\n", "NULL buffer or zero length!");
        return E_FAILURE;
    }

    dirfd = _libinject_dir_lock();

    if (!libinject_opendir(&dir, MOUNT_POINT)) {
        _libinject_dir_unlock(dirfd);
        PRINT_MSG("Unable to open directory %s!\n", MOUNT_POINT);
        return E_FAILURE;
    }

    while (ret == E_SUCCESS && (name = libinject_readdir(&dir))) {
        if (name[0] == '.') {
            continue;
        }

        start = pos;
        // Each entry is "key=value", with a NUL
        if (pos >= len) {
            ret = E_FAILURE;
            break;
        }
        buf[pos] = '\0';
        if (!libinject_append(buf + pos, len - pos, name) ||
            !libinject_append(buf + pos, len - pos, "=")) {
            PRINT_MSG("Unable to append key %s!\n", buf + pos);
            ret = E_FAILURE;
            break;
        }
        pos += libinject_strlen(buf + pos);

        _libinject_key_path(path, name);
        if ((fd = libinject_open(path, O_RDONLY)) < 0) {
            PRINT_MSG("Unable to open key: %s!\n", path);
            ret = E_FAILURE;
            break;
        }
        got = libinject_read(fd, buf + pos, len - pos);
        if (got == -LIBINJECT_EISDIR) {
            pos = start;
            buf[pos] = '\0';
        } else if (got < 0 || (size_t)got == len - pos) {
            PRINT_MSG("Unable to read key: %s!\n", path);
            buf[pos] = '\0';
            ret = E_FAILURE;
        } else {
            buf[pos + got] = '\0';
            pos += got + 1;
        }
        libinject_close(fd);
    }

    libinject_close(dir.fd);
    _libinject_dir_unlock(dirfd);
    return ret;
}

int libinject_nvram_set(const char *key, const char *val) {
    char path[KEY_PATH_SIZE];
    size_t len;
    int fits;
    int dirfd;
    int rv;

    if (!key || !val) {
        PRINT_MSG("%s\n", "NULL key or value!");
        return E_FAILURE;
    }

    PRINT_MSG("%s = \"%s\"\n", key, val);

    len = libinject_strlen(val); // Now, so that a bad pointer crashes without the lock
    fits = _libinject_key_path(path, key);

    if (!init) {
        libinject_nvram_init();
    }

    if (!fits) {
        PRINT_MSG("Not a file name: %s!\n", key);
        return E_FAILURE;
    }

    dirfd = _libinject_dir_lock();

    rv = libinject_replace(path, val, len);
    // With the lock held, so the host sees changes in the order they're made
    if (rv == 0) _libinject_report(NVRAM_LOG_SET, 109, path, val);
    _libinject_dir_unlock(dirfd);
    if (rv < 0) {
        PRINT_MSG("Unable to write value: %s to key: %s!\n", val, path);
        return E_FAILURE;
    }
    PRINT_MSG("Wrote value: %s to key: %s!\n", val, path);
    return E_SUCCESS;
}

int libinject_nvram_set_int(const char *key, const int val) {
    // Store ints as their decimal string, like vendor libnvram does
    // ("%d" + nvram_set). nvram_get/get_buf/match/getall return the
    // stored bytes verbatim, so a raw binary int reads back as garbage
    // through every string accessor; nvram_get_int parses the text.
    char buf[12];

    if (!key) {
        PRINT_MSG("%s\n", "NULL key!");
        return E_FAILURE;
    }

    libinject_itoa(buf, val);
    return libinject_nvram_set(key, buf);
}

int libinject_nvram_unset(const char *key) {
    char path[KEY_PATH_SIZE];
    int fits;
    int dirfd;
    int rv;

    if (!key) {
        PRINT_MSG("%s\n", "NULL key!");
        return E_FAILURE;
    }

    PRINT_MSG("%s\n", key);

    fits = _libinject_key_path(path, key);

    if (!init) {
        libinject_nvram_init();
    }

    if (!fits) {
        PRINT_MSG("Not a file name: %s!\n", key);
        return E_FAILURE;
    }

    dirfd = _libinject_dir_lock();
    rv = libinject_unlink(path);
    if (rv == 0 || rv == -LIBINJECT_ENOENT) _libinject_report(NVRAM_LOG_SET, 110, path, NULL);
    _libinject_dir_unlock(dirfd);
    if (rv < 0 && rv != -LIBINJECT_ENOENT) {
        PRINT_MSG("Unable to unlink %s!\n", path);
        return E_FAILURE;
    }
    return E_SUCCESS;
}

int libinject_nvram_safe_unset(const char *key) {
    char temp[BUFFER_SIZE];
    if (libinject_nvram_get_buf(key, temp, BUFFER_SIZE) == E_SUCCESS) {
      libinject_nvram_unset(key);
    }
    return E_SUCCESS;
}

int libinject_nvram_match(const char *key, const char *val) {
    char temp[BUFFER_SIZE];
    if (!key || !val) {
        PRINT_MSG("%s\n", "NULL key or value!");
        return E_FAILURE;
    }

    if (libinject_nvram_get_buf(key, temp, BUFFER_SIZE) != E_SUCCESS) {
        return E_FAILURE;
    }

    PRINT_MSG("%s (%s) ?= \"%s\"\n", key, temp, val);

    // Not a plain comparison: this one reports what a key set to TARGET_VALUE is
    // compared with.
    if (libinject_strncmp(temp, val, BUFFER_SIZE)) {
        PRINT_MSG("%s\n", "false");
        return E_FAILURE;
    }

    PRINT_MSG("%s\n", "true");
    return E_SUCCESS;
}

int libinject_nvram_invmatch(const char *key, const char *val) {
    if (!key || !val) {
        PRINT_MSG("%s\n", "NULL key or value!");
        return E_FAILURE;
    }

    PRINT_MSG("%s ~?= \"%s\"\n", key, val);
    return !libinject_nvram_match(key, val);
}

int libinject_nvram_commit(void) {
    int dirfd;
    dirfd = _libinject_dir_lock();
    libinject_syscall6(SYS_sync, 0, 0, 0, 0, 0, 0);
    _libinject_dir_unlock(dirfd);

    return E_SUCCESS;
}

int libinject_parse_nvram_from_file(const char *file)
{
    #define LEN 1024
    char chunk[256];
    char key[LEN + 1], val[LEN + 1];
    int i, j=0, k=0, left=1;
    long got;
    int fd = libinject_open(file, O_RDONLY);

    if (fd < 0) {
        PRINT_MSG("Unable to open file: %s!\n", file);
        return E_FAILURE;
    }

    /* The file is a list of "key=value", each with its null byte */
    while ((got = libinject_read(fd, chunk, sizeof(chunk))) > 0) {
        for (i = 0; i < got; i++) {
            char c = chunk[i];

            if (left && c == '=') {
                left = 0;
            } else if (c == '\0') {
                key[j] = val[k] = '\0';
                libinject_nvram_set(key, val);
                j = k = 0;
                left = 1;
            } else if (left && j < LEN) {
                key[j++] = c;
            } else if (!left && k < LEN) {
                val[k++] = c;
            }
        }
    }
    if (!left) {
        // The last entry, if the file doesn't end with a null byte
        key[j] = val[k] = '\0';
        libinject_nvram_set(key, val);
    }
    libinject_close(fd);
    return got < 0 ? E_FAILURE : E_SUCCESS;
}

/* Atheros/Broadcom NVRAM */

int libinject_nvram_get_nvramspace(void) {
    return NVRAM_SIZE;
}


char *libinject_nvram_nget(const char *fmt, ...) {
    va_list va;
    char temp[BUFFER_SIZE];
    int ok;
    va_start(va, fmt);
    ok = _libinject_format(temp, fmt, va);
    va_end(va);
    return ok ? libinject_nvram_get(temp) : NULL;
}

int libinject_nvram_nset(const char *val, const char *fmt, ...) {
    va_list va;
    char temp[BUFFER_SIZE];
    int ok;
    va_start(va, fmt);
    ok = _libinject_format(temp, fmt, va);
    va_end(va);
    return ok ? libinject_nvram_set(temp, val) : E_FAILURE;
}

int libinject_nvram_nset_int(const int val, const char *fmt, ...) {
    va_list va;
    char temp[BUFFER_SIZE];
    int ok;
    va_start(va, fmt);
    ok = _libinject_format(temp, fmt, va);
    va_end(va);
    return ok ? libinject_nvram_set_int(temp, val) : E_FAILURE;
}

int libinject_nvram_nmatch(const char *val, const char *fmt, ...) {
    va_list va;
    char temp[BUFFER_SIZE];
    int ok;
    va_start(va, fmt);
    ok = _libinject_format(temp, fmt, va);
    va_end(va);
    return ok ? libinject_nvram_match(temp, val) : E_FAILURE;
}

/* Realtek */
int libinject_apmib_get(const int key, void *buf) {
    char temp[12];
    int res;
    libinject_itoa(temp, key);
    if ((res = libinject_nvram_get_int(temp))) {
        (*(int32_t *) buf) = res;
    }
    return res;
}

int libinject_apmib_set(const int key, void *buf) {
    char temp[12];
    libinject_itoa(temp, key);
    return libinject_nvram_set_int(temp, ((int32_t *) buf)[0]);
}

/* Netgear ACOS */

int libinject_WAN_ith_CONFIG_GET(char *buf, const char *fmt, ...) {
    va_list va;
    char temp[BUFFER_SIZE];
    int ok;
    va_start(va, fmt);
    ok = _libinject_format(temp, fmt, va);
    va_end(va);
    return ok ? libinject_nvram_get_buf(temp, buf, USER_BUFFER_SIZE) : E_FAILURE;
}

/* ZyXel / Edimax */
// many functions expect the opposite return values: (0) success, failure (1/-1)

int libinject_nvram_getall_adv(int unk, char *buf, size_t len) {
    return libinject_nvram_getall(buf, len) == E_SUCCESS ? E_FAILURE : E_SUCCESS;
}

char *libinject_nvram_get_adv(int unk, const char *key) {
    return libinject_nvram_get(key);
}

int libinject_nvram_set_adv(int unk, const char *key, const char *val) {
    return libinject_nvram_set(key, val);
}

int libinject_nvram_state(int unk1, void *unk2, void *unk3) {
    return E_FAILURE;
}

int libinject_envram_commit(void) {
    return !libinject_nvram_commit();
}

int libinject_envram_default(void) {
    return E_FAILURE;
}

int libinject_envram_load(void)  {
    return !libinject_nvram_init();
}

int libinject_envram_safe_load(void)  {
    return !libinject_nvram_init();
}

int libinject_envram_match(const char *key, const char *val)  {
    return !libinject_nvram_match(key, val);
}

int libinject_envram_get(const char* key, char *buf) {
    // may be incorrect
    return !libinject_nvram_get_buf(key, buf, USER_BUFFER_SIZE);
}

int libinject_envram_getf(const char* key, const char *fmt, ...) {
    va_list va;
    char val[BUFFER_SIZE];

    if (!vsscanf || libinject_nvram_get_buf(key, val, BUFFER_SIZE) != E_SUCCESS) {
        return !E_SUCCESS;
    }

    va_start(va, fmt);
    vsscanf(val, fmt, va);
    va_end(va);

    return !E_FAILURE;
}

int libinject_envram_set(const char *key, const char *val) {
    return !libinject_nvram_set(key, val);
}

int libinject_envram_setf(const char* key, const char* fmt, ...) {
    va_list va;
    char temp[BUFFER_SIZE];
    int ok;
    va_start(va, fmt);
    ok = _libinject_format(temp, fmt, va);
    va_end(va);
    return ok ? !libinject_nvram_set(key, temp) : !E_FAILURE;
}

int libinject_envram_unset(const char *key) {
    return !libinject_nvram_unset(key);
}

/* Ralink */

char *libinject_nvram_bufget(int idx, const char *key) {
    return libinject_nvram_safe_get(key);
}

int libinject_nvram_bufset(int idx, const char *key, const char *val) {
    return libinject_nvram_set(key, val);
}

// Hack to use static variables in shared library
#include "strings.c"
