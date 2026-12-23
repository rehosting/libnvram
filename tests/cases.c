/*
 * What programs expect of the NVRAM functions. Each CASE runs in a process of its
 * own, with an empty store, and fails if a CHECK does, if it crashes or if it hangs.
 *
 * Libraries of the same function names behave differently, so what isn't common to
 * all of them is grouped by behaviour. A program needs one of each pair:
 *
 *   one-ok/ or zero-ok/            what set, unset, commit, ... return for success
 *   missing-empty/ or missing-null/    what get returns for a key that isn't set
 *   index-first/, handle-first/    functions with another first argument
 *
 * The other groups hold for every library, unless their name is a library's. Tests
 * outside one-ok/ and zero-ok/ don't assume either value for success. A case with
 * UNCONFIRMED before it is what we believe a library does: no program was found that
 * depends on it.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STORE "/igloo/libnvram_tmpfs"

int nvram_init(void), nvram_reset(void), nvram_clear(void), nvram_close(void), nvram_commit(void);
char *nvram_get(const char *), *nvram_safe_get(const char *), *nvram_default_get(const char *, const char *);
int nvram_get_buf(const char *, char *, size_t), nvram_get_int(const char *), nvram_getall(char *, size_t);
int nvram_set(const char *, const char *), nvram_set_int(const char *, int);
int nvram_unset(const char *), nvram_safe_unset(const char *);
int nvram_match(const char *, const char *), nvram_invmatch(const char *, const char *);
int nvram_list_add(const char *, const char *), nvram_list_del(const char *, const char *);
char *nvram_list_exist(const char *, const char *, int);
int nvram_parse_nvram_from_file(const char *);
int nvram_get_nvramspace(void);
char *nvram_nget(const char *, ...);
int nvram_nset(const char *, const char *, ...), nvram_nset_int(int, const char *, ...);
int nvram_nmatch(const char *, const char *, ...);
int apmib_init(void), apmib_get(int, void *), apmib_set(int, void *);
int WAN_ith_CONFIG_GET(char *, const char *, ...);
int nvram_getall_adv(int, char *, size_t), nvram_set_adv(int, const char *, const char *);
char *nvram_get_adv(int, const char *);
int nvram_state(int, void *, void *), nvram_lock_adv(void), nvram_unlock_adv(void), nvram_check(void);
int envram_commit(void), envram_default(void), envram_load(void), envram_safe_load(void);
int envram_match(const char *, const char *), envram_get(const char *, char *);
int envram_getf(const char *, const char *, ...), envram_setf(const char *, const char *, ...);
int envram_set(const char *, const char *), envram_unset(const char *);
char *nvram_bufget(int, const char *);
int nvram_bufset(int, const char *, const char *);
int acosNvramConfig_read(const char *, char *, int), acosNvramConfig_write(const char *, const char *, int);
int nvram_master_init(void), nvram_loaddefault(void), VCTGetPortAutoNegSetting(char *);
int agApi_fwGetFirstTriggerConf(char *);
extern int acosNvramConfig_readAsInt() __attribute__((weak));
extern int acosNvramConfig_writeAsInt() __attribute__((weak));
extern int acosNvramConfig_readDefault() __attribute__((weak));
extern int acosNvramConfig_exist() __attribute__((weak));

int libinject_strcmp(const char *, const char *) __attribute__((weak));
int libinject_strncmp(const char *, const char *, size_t) __attribute__((weak));
char *libinject_getenv(const char *) __attribute__((weak));
char *libinject_strstr(const char *, const char *) __attribute__((weak));

int vendor_was_called(void);
char *vendor_ctor_value(void);
extern void *vendor_pointers[], *used_pointers[];
extern const char *used_names[];
int nvram_vendor_copy(const char *, const char *);
char *user_get(const char *);
int user_set(const char *, const char *);

/* --- Helpers --- */

static char *early_value;
__attribute__((constructor)) static void program_ctor(void) { early_value = nvram_get("ctor_key"); }

#define FAIL(...) do { \
    char m_[600]; int n_ = snprintf(m_, 100, "line %d: ", __LINE__); \
    snprintf(m_ + n_, sizeof(m_) - n_, __VA_ARGS__); fail(m_); } while (0)
#define CHECK(x) do { if (!(x)) FAIL("%s", #x); } while (0)
#define INT(x, want) do { long r_ = (x); if (r_ != (want)) FAIL("%s is %ld, not %ld", #x, r_, (long)(want)); } while (0)
#define STR(x, want) do { const char *r_ = (x), *w_ = (want); \
    if (!r_) FAIL("%s is NULL, not \"%.80s\"", #x, w_); \
    if (strcmp(r_, w_)) FAIL("%s is \"%.80s\", not \"%.80s\"", #x, r_, w_); } while (0)

static int out_fd = 1;
static void fail(const char *msg) {
    write(out_fd, msg, strlen(msg));
    _exit(1);
}

static int success; /* what set returns if it works */

static void put_data(const char *key, const void *data, size_t len) {
    char path[600];
    int fd;
    snprintf(path, sizeof(path), STORE "/%s", key);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, data, len) != (ssize_t)len) FAIL("can't write %s", path);
    close(fd);
}
static void put(const char *key, const char *val) { put_data(key, val, strlen(val)); }

/* The stored value, as another process would see it. */
static char *stored(const char *key) {
    static char buf[70000];
    char path[600];
    ssize_t n;
    int fd;
    snprintf(path, sizeof(path), STORE "/%s", key);
    fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    n = read(fd, buf, sizeof(buf) - 1);
    buf[n < 0 ? 0 : n] = 0;
    close(fd);
    return buf;
}

static char *filled(size_t len, char c) {
    char *s = malloc(len + 1);
    memset(s, c, len);
    s[len] = 0;
    return s;
}

/* A buffer whose last byte is just before memory that can't be touched. */
static char *guarded(size_t size) {
    size_t page = sysconf(_SC_PAGESIZE), pages = size / page + 1;
    char *p = mmap(0, (pages + 1) * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    mprotect(p + pages * page, page, PROT_NONE);
    memset(p, 0xff, pages * page);
    return p + pages * page - size;
}

/* Finds an entry in getall's output. The output is n entries, each with its NUL. */
static int has_entry(const char *buf, int n, const char *entry) {
    for (; n--; buf += strlen(buf) + 1)
        if (!strcmp(buf, entry)) return 1;
    return 0;
}

static int count_fds(void) {
    int i, n = 0;
    for (i = 0; i < 256; i++) n += fcntl(i, F_GETFD) >= 0;
    return n;
}

static int lock_is_free(void) {
    int fd = open(STORE, O_RDONLY | O_DIRECTORY), r = flock(fd, LOCK_EX | LOCK_NB);
    close(fd);
    return !r;
}

/* Reading a key that is a FIFO holds the lock until something is written to it. */
static void make_fifo(void) { CHECK(!mkfifo(STORE "/fifo", 0600)); }
static void wait_until_held(void) {
    int i;
    for (i = 0; i < 4000 && lock_is_free(); i++) usleep(5000);
    if (i == 4000) FAIL("nothing took the lock");
}
static void release_fifo(void) {
    int fd = open(STORE "/fifo", O_WRONLY);
    write(fd, "x", 1);
    close(fd);
}
static pid_t start_holder(void) {
    pid_t p;
    make_fifo();
    if (!(p = fork())) {
        nvram_get("fifo");
        _exit(0);
    }
    wait_until_held();
    return p;
}
static void *get_fifo_thread(void *arg) { return nvram_get("fifo"); }

/* Runs fn in another process and returns whether it returned 1. */
static int other_process(int (*fn)(void)) {
    int st;
    pid_t p = fork();
    if (!p) _exit(fn() ? 0 : 1);
    waitpid(p, &st, 0);
    return st == 0;
}

typedef struct { const char *name; void (*fn)(void); int secs, unconfirmed; } test_case;
#define TESTS_MAX 400
static test_case tests[TESTS_MAX];
static int n_tests;
#define CASE_(id, name, secs, unc) CASE__(id, name, secs, unc)
#define CASE__(id, name, secs, unc) \
    static void id(void); \
    __attribute__((constructor)) static void id##_reg(void) { tests[n_tests++] = (test_case){name, id, secs, unc}; } \
    static void id(void)
#define CAT_(a, b) a##b
#define CAT(a, b) CAT_(a, b)
#define CASE(name) CASE_(CAT(t_, __LINE__), name, 60, 0)
#define UNCONFIRMED_CASE(name) CASE_(CAT(t_, __LINE__), name, 60, 1)
/* Hangs if it fails */
#define CASE_MAY_HANG(name) CASE_(CAT(t_, __LINE__), name, 10, 0)

/* --- Plain use --- */

CASE("basic/set_get") {
    nvram_set("key", "value");
    STR(nvram_get("key"), "value");
    STR(stored("key"), "value");
}
CASE("basic/set_again_shorter") {
    nvram_set("key", "a long value");
    nvram_set("key", "b");
    STR(nvram_get("key"), "b");
}
CASE("basic/get_without_init") { put("key", "v"); STR(nvram_get("key"), "v"); }
CASE("basic/init_with_any_argument") {
    ((int (*)(int))nvram_init)(1);
    ((int (*)(void *))nvram_init)(NULL);
    nvram_init();
    put("key", "v");
    STR(nvram_get("key"), "v");
}
CASE("basic/unset_is_like_never_set") {
    char *never = nvram_get("key"), *after;
    nvram_set("key", "v");
    nvram_unset("key");
    after = nvram_get("key");
    CHECK(!never == !after);
    if (never) STR(after, never);
    CHECK(!stored("key"));
}
CASE("basic/unset_missing") { nvram_unset("missing"); nvram_safe_unset("missing"); CHECK(!stored("missing")); }
CASE("basic/safe_unset") { put("key", "v"); nvram_safe_unset("key"); CHECK(!stored("key")); }
CASE("basic/empty_value_is_stored") {
    nvram_set("key", "");
    STR(stored("key"), "");
    STR(nvram_get("key"), "");
}
CASE("basic/safe_get") { put("key", "v"); STR(nvram_safe_get("key"), "v"); STR(nvram_safe_get("missing"), ""); }
CASE("basic/match") {
    put("key", "value");
    put("empty", "");
    INT(nvram_match("key", "value"), 1);
    INT(nvram_match("key", "valu"), 0);
    INT(nvram_match("key", "value2"), 0);
    INT(nvram_match("empty", ""), 1);
    INT(nvram_match("missing", "x"), 0);
    INT(nvram_invmatch("key", "value"), 0);
    INT(nvram_invmatch("key", "other"), 1);
    INT(nvram_invmatch("empty", "x"), 1);
    INT(nvram_invmatch("missing", ""), 0);
}
CASE("basic/match_long_value") {
    char *a = filled(4000, 'a'), *b = filled(4000, 'a');
    b[3999] = 'b';
    put("key", a);
    INT(nvram_match("key", a), 1);
    INT(nvram_match("key", b), 0);
}
CASE("basic/clear") {
    char *v;
    put("a", "1");
    put("b", "2");
    nvram_clear();
    CHECK(!stored("a"));
    CHECK(!stored("b"));
    v = nvram_get("a");
    CHECK(!v || !*v);
    nvram_set("a", "3");
    STR(nvram_get("a"), "3");
}
CASE("basic/clear_many") {
    char key[20];
    int i;
    for (i = 0; i < 300; i++) { snprintf(key, 20, "key_%d", i); put(key, "v"); }
    nvram_clear();
    for (i = 0; i < 300; i++) { snprintf(key, 20, "key_%d", i); if (stored(key)) FAIL("%s is left", key); }
}
CASE("basic/reset_clears") { put("a", "1"); nvram_reset(); CHECK(!stored("a")); }
CASE("basic/commit_and_close_keep_values") {
    nvram_set("a", "1");
    nvram_commit();
    nvram_close();
    STR(nvram_get("a"), "1");
}
CASE("basic/default_get") {
    put("key", "v");
    STR(nvram_default_get("key", "other"), "v");
}
CASE("basic/formatted_names") {
    nvram_nset("val", "wl%d_%s", 1, "ssid");
    STR(stored("wl1_ssid"), "val");
    STR(nvram_nget("wl%d_%s", 1, "ssid"), "val");
    INT(nvram_nmatch("val", "wl%d_%s", 1, "ssid"), 1);
    INT(nvram_nmatch("other", "wl%d_%s", 1, "ssid"), 0);
    nvram_nset_int(-7, "wl%d_n", 2);
    STR(stored("wl2_n"), "-7");
}
CASE("basic/formatted_name_with_64bit_argument") {
    nvram_nset("v", "k%d_%lld_%s", 1, 0x100000002LL, "x");
    STR(stored("k1_4294967298_x"), "v");
}
CASE("basic/percent_in_value") {
    nvram_nset("%s%n%d", "key");
    STR(nvram_get("key"), "%s%n%d");
    nvram_set("%s%n", "v");
    STR(nvram_get("%s%n"), "v");
}
CASE("basic/nvramspace") { CHECK(nvram_get_nvramspace() > 0); }

/* --- Success is 1, or 0 --- */

CASE("one-ok/set_unset_commit") {
    INT(nvram_init(), 1);
    INT(nvram_set("k", "v"), 1);
    INT(nvram_set_int("n", 1), 1);
    INT(nvram_unset("k"), 1);
    INT(nvram_unset("k"), 1);
    INT(nvram_commit(), 1);
    INT(nvram_clear(), 1);
    INT(nvram_close(), 1);
}
CASE("one-ok/getall") {
    char buf[200];
    put("k", "v");
    INT(nvram_getall(buf, sizeof(buf)), 1);
}
CASE("one-ok/failures") {
    INT(nvram_set(NULL, "v"), 0);
    INT(nvram_set("k", NULL), 0);
    INT(nvram_unset("no/such/directory") == 1, 1);
    INT(nvram_getall(NULL, 10), 0);
}
CASE("one-ok/fixed_answers") {
    INT(apmib_init(), 1);
    INT(nvram_loaddefault(), 1);
    INT(nvram_check(), 1);
    INT(agApi_fwGetFirstTriggerConf(NULL), 1);
    INT(nvram_master_init(), 0);
    INT(VCTGetPortAutoNegSetting(NULL), 0);
}
CASE("zero-ok/set") { INT(nvram_set("k", "v"), 0); }
CASE("zero-ok/unset") { put("k", "v"); INT(nvram_unset("k"), 0); }
CASE("zero-ok/commit") { INT(nvram_commit(), 0); }
CASE("zero-ok/bufset") { INT(nvram_bufset(0, "k", "v"), 0); }
CASE("zero-ok/getall") { char b[99]; put("k", "v"); INT(nvram_getall(b, 99), 0); }
UNCONFIRMED_CASE("zero-ok/init") { INT(nvram_init(), 0); }
CASE("common/failure_is_not_success") {
    char *big = filled(300, 'k');
    CHECK(nvram_set(NULL, "v") != success);
    CHECK(nvram_set(big, "v") != success);
}

/* --- A missing key --- */

CASE("missing-null/get") { put("empty", ""); CHECK(!nvram_get("missing")); STR(nvram_get("empty"), ""); }
CASE("missing-null/count_entries_loop") {
    int i;
    put("rule_0", "a"); put("rule_1", "b"); put("rule_2", "");
    for (i = 0; i < 1000 && nvram_nget("rule_%d", i); i++);
    INT(i, 3);
}
CASE("missing-null/write_defaults_loop") {
    static const char *defaults[][2] = {{"have", "x"}, {"lack", "default"}, {"have_empty", "y"}};
    int i;
    put("have", "mine"); put("have_empty", "");
    for (i = 0; i < 3; i++) if (!nvram_get(defaults[i][0])) nvram_set(defaults[i][0], defaults[i][1]);
    STR(nvram_get("have"), "mine");
    STR(nvram_get("have_empty"), "");
    STR(nvram_get("lack"), "default");
}
CASE("missing-null/default_get_uses_second_argument") {
    STR(nvram_default_get("missing", "def"), "def");
}
CASE("missing-empty/get") {
    STR(nvram_get("missing"), "");
    STR(nvram_get("missing2"), "");
    INT(atoi(nvram_get("missing")), 0);
}
CASE("common/get_buf_missing") {
    char buf[8] = "old";
    nvram_get_buf("missing", buf, sizeof(buf));
    STR(buf, "");
}
UNCONFIRMED_CASE("defined-only/match_missing_and_empty") { INT(nvram_match("missing", ""), 0); }
CASE("defined-only/invmatch_missing") { INT(nvram_invmatch("missing", "x"), 0); }

/* --- Other arguments for the same names --- */

typedef int (*set_i)(int, const char *, const char *);
typedef char *(*get_i)(int, const char *);
CASE("index-first/set_0") { ((set_i)nvram_set)(0, "key", "v"); STR(stored("key"), "v"); }
CASE("index-first/set_1") { ((set_i)nvram_set)(1, "key", "v"); STR(stored("key"), "v"); }
CASE("index-first/set_returns_0") { INT(((set_i)nvram_set)(0, "key", "v"), 0); STR(stored("key"), "v"); }
CASE("index-first/get_0") { put("key", "v"); STR(((get_i)nvram_get)(0, "key"), "v"); }
CASE("index-first/get_n") {
    put("key", "v");
    STR(((get_i)nvram_get)(1, "key"), "v");
    STR(((get_i)nvram_get)(3, "key"), "v");
    STR(((get_i)nvram_get)(4, "key"), "v");
}
CASE("index-first/library_with_both_forms") {
    /* get, set, bufget, bufset, init, commit, close and clear take an index. The rest don't. */
    ((int (*)(int))nvram_init)(2);
    ((set_i)nvram_set)(2, "key", "5");
    STR(((get_i)nvram_get)(2, "key"), "5");
    STR(nvram_safe_get("key"), "5");
    INT(nvram_match("key", "5"), 1);
    INT(nvram_invmatch("key", "5"), 0);
    INT(nvram_get_int("key"), 5);
    ((int (*)(int))nvram_commit)(2);
    ((int (*)(int))nvram_close)(2);
    nvram_unset("key");
    CHECK(!stored("key"));
}
CASE("index-first/bufset_bufget") {
    nvram_bufset(0, "key", "v");
    STR(nvram_bufget(0, "key"), "v");
    STR(nvram_bufget(0, "missing"), "");
}
CASE("index-first/two_indexes_two_values") {
    nvram_bufset(1, "key", "one");
    nvram_bufset(2, "key", "two");
    STR(nvram_bufget(1, "key"), "one");
    STR(nvram_bufget(2, "key"), "two");
}
CASE("handle-first/set_get_unset") {
    int handle[8] = {0x7f7f7f7f, 1};
    ((int (*)(void *, const char *, const char *))nvram_set)(handle, "key", "v");
    STR(((char *(*)(void *, const char *))nvram_get)(handle, "key"), "v");
    ((int (*)(void *, const char *))nvram_unset)(handle, "key");
    CHECK(!stored("key"));
}
CASE("handle-first/commit_close") {
    int handle[8] = {0x7f7f7f7f, 1};
    ((int (*)(void *))nvram_commit)(handle);
    ((int (*)(void *))nvram_close)(handle);
}
UNCONFIRMED_CASE("handle-first/getall_returns_a_list") {
    struct tuple { char *name, *value; struct tuple *next; } *t;
    int handle[64] = {0x7f7f7f7f, 1};
    put("key", "v");
    t = ((struct tuple *(*)(void *))nvram_getall)(handle);
    if ((uintptr_t)t < 4096) FAIL("not a pointer: %p", t);
    STR(t->name, "key");
    STR(t->value, "v");
    CHECK(!t->next);
}
/* One argument: the second is whatever the register had, here not a pointer. */
CASE("factory-default/default_get_ignores_second_argument") {
    ((char *(*)(const char *, long))nvram_default_get)("missing", 7);
}
CASE("factory-default/default_get_ignores_current_value") {
    char *v;
    put("key", "changed");
    v = ((char *(*)(const char *, long))nvram_default_get)("key", 0);
    if (v) FAIL("there is no default, but it returned \"%s\"", v);
}
UNCONFIRMED_CASE("out-pointer/get_int") {
    int out = -1;
    put("key", "42");
    INT(((int (*)(const char *, int *, int))nvram_get_int)("key", &out, 10), 0);
    INT(out, 42);
}

/* --- Returned strings --- */

CASE("strings/result_survives_later_calls") {
    char *a, *b;
    int i;
    put("a", "first"); put("b", "second");
    a = nvram_get("a");
    for (i = 0; i < 100; i++) b = nvram_get("b");
    nvram_set("a", "changed");
    STR(a, "first");
    STR(b, "second");
}
CASE("strings/result_can_be_changed") {
    char *v;
    put("key", "a,b,c");
    v = nvram_get("key");
    STR(strtok(v, ","), "a");
    STR(nvram_get("key"), "a,b,c");
    v = nvram_get("missing");
    if (v) { *v = 0; v = nvram_get("missing"); STR(v, ""); }
}
CASE("strings/result_can_be_freed") {
    int i;
    put("key", "value");
    for (i = 0; i < 50; i++) {
        free(nvram_get("key"));
        free(nvram_safe_get("key"));
        free(nvram_safe_get("missing"));
        free(nvram_nget("k%s", "ey"));
        free(nvram_default_get("key", "x"));
        free(nvram_bufget(0, "key"));
        free(nvram_get_adv(0, "key"));
    }
}
CASE("strings/set_from_get") {
    put("a", "value");
    nvram_set("b", nvram_get("a"));
    nvram_set("a", nvram_get("a"));
    STR(stored("b"), "value");
    STR(stored("a"), "value");
}
UNCONFIRMED_CASE("strings/polling_does_not_use_up_memory") {
    long before, after;
    char line[100];
    int i, fd, n;
    put("key", filled(4000, 'v'));
    for (i = 0; i < 3000; i++) {
        if (i == 200 || i == 2999) {
            fd = open("/proc/self/statm", O_RDONLY);
            n = read(fd, line, 99);
            line[n > 0 ? n : 0] = 0;
            close(fd);
            sscanf(line, "%*d %ld", i == 200 ? &before : &after);
        }
        nvram_get("key");
    }
    /* 2800 values of 4000 bytes are 2700 pages of 4 KB */
    if (after - before > 1300) FAIL("%ld more pages in use", after - before);
}

/* --- Lengths --- */

static void get_buf_size(size_t vlen, size_t size) {
    char *val = filled(vlen, 'v'), *buf = guarded(size);
    size_t want = vlen < size ? vlen : size - 1;
    put("key", val);
    nvram_get_buf("key", buf, size);
    if (strlen(buf) != want) FAIL("a value of %zu in a buffer of %zu gives %zu", vlen, size, strlen(buf));
    CHECK(!memcmp(buf, val, want));
}
CASE_MAY_HANG("limits/get_buf_fits") { get_buf_size(9, 11); get_buf_size(9, 10); get_buf_size(0, 1); }
CASE_MAY_HANG("limits/get_buf_too_small") { get_buf_size(10, 10); get_buf_size(100, 10); get_buf_size(5000, 4096); }
CASE_MAY_HANG("limits/get_buf_size_1") { get_buf_size(10, 1); }
CASE("limits/get_buf_size_0") {
    char *end = guarded(1);
    put("key", "value");
    nvram_get_buf("key", end + 1, 0);
}
CASE("limits/get_buf_size_0_missing") { nvram_get_buf("missing", guarded(1) + 1, 0); }
CASE("limits/get_buf_lines_too_small") {
    char *buf = guarded(8);
    put("key", "abc\ndefg\nhijkl\nmnop\n");
    nvram_get_buf("key", buf, 8);
    STR(buf, "abc\ndef");
}
CASE("limits/get_buf_big_buffer") {
    char *buf = guarded(60000);
    put("key", "value");
    nvram_get_buf("key", buf, 60000);
    STR(buf, "value");
}
CASE("limits/get_4095") {
    char *v = filled(4095, 'v');
    nvram_set("key", v);
    STR(nvram_get("key"), v);
}
UNCONFIRMED_CASE("limits/get_longer_than_4095") {
    char *v = filled(20000, 'v');
    nvram_set("key", v);
    INT(strlen(stored("key")), 20000);
    INT(strlen(nvram_get("key")), 20000);
}
CASE("limits/get_after_long_value_no_crash") {
    put("key", filled(20000, 'v'));
    CHECK(strlen(nvram_get("key")) >= 4095);
    CHECK(strlen(nvram_safe_get("key")) >= 4095);
}
CASE("limits/lines_longer_than_4096_no_crash") {
    char *v = filled(9000, 'v');
    v[4000] = v[8000] = '\n';
    put("key", v);
    CHECK(strlen(nvram_get("key")) >= 4095);
}
CASE("limits/key_255") {
    char *k = filled(255, 'k');
    nvram_set(k, "v");
    STR(nvram_get(k), "v");
    nvram_unset(k);
    CHECK(!stored(k));
}
static void long_key(size_t len) {
    char *k = filled(len, 'k'), buf[10], *v;
    CHECK(nvram_set(k, "v") != success);
    v = nvram_get(k);
    CHECK(!v || !*v);
    nvram_get_buf(k, buf, 10);
    STR(buf, "");
    nvram_get_int(k);
    nvram_match(k, "x");
    nvram_unset(k);
    nvram_list_add(k, "x");
    nvram_nget("%s", k);
    k[255] = 0;
    CHECK(!stored(k));
}
CASE("limits/key_256") { long_key(256); }
CASE("limits/key_5000") { long_key(5000); }
CASE("limits/key_70000") { long_key(70000); }
CASE("limits/key_that_fills_the_path") { long_key(4096 - 23); long_key(4096 - 22); long_key(4096 - 21); long_key(4096); }

/* --- Characters --- */

CASE("characters/keys") {
    static const char *keys[] = {"0:name", "a-b", "a.b", "a b", "a=b", "name", "NAME", "Name", "a%d", "\xc3\xa9", "[x]", "a\\b", "*", "~", "-x"};
    char val[20];
    unsigned i;
    for (i = 0; i < sizeof(keys) / sizeof(*keys); i++) { snprintf(val, 20, "%u", i); nvram_set(keys[i], val); }
    for (i = 0; i < sizeof(keys) / sizeof(*keys); i++) { snprintf(val, 20, "%u", i); STR(nvram_get(keys[i]), val); }
}
CASE("characters/values") {
    static const char *vals[] = {"<a>b>1;c,d", "x=y=z", " space", "space ", "\ttab\t", "cr\r", "nl\n", "\n", "a\nb\nc", "a\r\nb\r\n",
        "\"q'`$HOME", "#(x){y}~%", "\xc3\xa9\xff\x80", "\x01\x02", " "};
    unsigned i;
    for (i = 0; i < sizeof(vals) / sizeof(*vals); i++) {
        nvram_set("key", vals[i]);
        STR(nvram_get("key"), vals[i]);
        STR(stored("key"), vals[i]);
        INT(nvram_match("key", vals[i]), 1);
    }
}
CASE("characters/slash_in_key") {
    nvram_set("aa/1/name", "v");
    nvram_set("bbb/1/1/name", "w");
    STR(nvram_get("aa/1/name"), "v");
    STR(nvram_get("bbb/1/1/name"), "w");
    nvram_unset("aa/1/name");
    CHECK(!*nvram_safe_get("aa/1/name"));
}
CASE("characters/slash_in_key_and_getall") {
    char buf[200];
    nvram_set("aa/1/name", "v");
    memset(buf, 0, sizeof(buf));
    nvram_getall(buf, sizeof(buf));
    STR(buf, "aa/1/name=v");
}
CASE("characters/key_cannot_leave_the_store") {
    nvram_set("../escaped", "v");
    CHECK(access(STORE "/../escaped", F_OK));
    CHECK(!mkdir(STORE "/dir", 0755));
    nvram_set("dir/../../escaped", "v");
    CHECK(access(STORE "/../escaped", F_OK));
    CHECK(nvram_set("..name", "v") == success);
    STR(nvram_get("..name"), "v");
}
CASE("characters/key_outside_the_store") {
    int fd = open(STORE "/../outside", O_WRONLY | O_CREAT, 0644);
    char buf[20];
    CHECK(write(fd, "5", 1) == 1);
    close(fd);
    nvram_get_buf("../outside", buf, 20);
    STR(buf, "");
    INT(nvram_get_int("../outside"), 0);
    nvram_unset("../outside");
    CHECK(!access(STORE "/../outside", F_OK));
}
CASE("characters/dots_as_key") {
    char *v;
    nvram_set(".", "v"); nvram_set("..", "v");
    v = nvram_get("."); CHECK(!v || !*v || !strcmp(v, "v"));
    v = nvram_get(".."); CHECK(!v || !*v || !strcmp(v, "v"));
    nvram_unset("."); nvram_unset("..");
    CHECK(!access(STORE, F_OK));
}
UNCONFIRMED_CASE("characters/empty_key") {
    char buf[20], *v;
    CHECK(nvram_set("", "v") != success);
    v = nvram_get("");
    CHECK(!v || !*v);
    nvram_get_buf("", buf, 20);
    STR(buf, "");
    INT(nvram_get_int(""), 0);
    nvram_unset("");
    CHECK(!access(STORE, F_OK));
    memset(buf, 0, 20);
    nvram_getall(buf, 20);
    STR(buf, "");
}
UNCONFIRMED_CASE("characters/key_starting_with_dot") {
    char buf[50];
    nvram_set(".hidden", "v");
    STR(nvram_get(".hidden"), "v");
    memset(buf, 0, 50);
    nvram_getall(buf, 50);
    STR(buf, ".hidden=v");
}
CASE("characters/nul_in_stored_value") { put_data("key", "ab\0cd\nef", 8); STR(nvram_get("key"), "ab"); }

/* --- NULL --- */

CASE("null/set") {
    put("key", "old");
    CHECK(nvram_set(NULL, "v") != success);
    CHECK(nvram_set(NULL, NULL) != success);
}
UNCONFIRMED_CASE("null/set_null_value_unsets") { put("key", "old"); nvram_set("key", NULL); CHECK(!stored("key")); }
CASE("null/set_null_value_no_crash") { put("key", "old"); nvram_set("key", NULL); }
CASE("null/get_key") { char *v = ((char *(*)(const char *, const char *))nvram_get)(NULL, NULL); CHECK(!v || !*v); }
CASE("null/get_other_functions") {
    char buf[10] = "x";
    nvram_safe_get(NULL);
    nvram_get_buf(NULL, buf, 10);
    INT(nvram_get_int(NULL), 0);
    nvram_match(NULL, "x");
    nvram_invmatch(NULL, "x");
    nvram_set_int(NULL, 1);
    nvram_default_get(NULL, NULL);
}
CASE("null/get_buf_buffer") { put("key", "v"); nvram_get_buf("key", NULL, 10); nvram_get_buf("missing", NULL, 10); }
CASE("null/getall") { char b[9]; CHECK(nvram_getall(NULL, 10) != success); CHECK(nvram_getall(b, 0) != success); }
CASE("null/unset") { nvram_unset(NULL); }
CASE("null/safe_unset") { nvram_safe_unset(NULL); }
CASE("null/match_value") { put("key", "v"); INT(nvram_match("key", NULL), 0); }
CASE("null/invmatch_value") { put("key", "v"); INT(nvram_invmatch("key", NULL), 0); }
CASE("null/lists") {
    put("key", "v");
    nvram_list_add("key", NULL); nvram_list_del("key", NULL); nvram_list_exist("key", NULL, 0);
    nvram_list_add(NULL, "v"); nvram_list_del(NULL, "v"); nvram_list_exist(NULL, "v", 0);
}

/* --- Integers --- */

CASE("int/set_int") {
    static const int n[] = {0, 1, -1, 9, 10, -10, 99, 100, 65535, 1000000000, 2147483647, -2147483647, -2147483647 - 1};
    char want[20];
    unsigned i;
    for (i = 0; i < sizeof(n) / sizeof(*n); i++) {
        nvram_set_int("key", n[i]);
        snprintf(want, 20, "%d", n[i]);
        STR(nvram_get("key"), want);
        INT(nvram_get_int("key"), n[i]);
    }
}
CASE("int/get_int") {
    put("a", "42"); INT(nvram_get_int("a"), 42);
    put("a", "42\n"); INT(nvram_get_int("a"), 42);
    put("a", " 42"); INT(nvram_get_int("a"), 42);
    put("a", "+42"); INT(nvram_get_int("a"), 42);
    put("a", "-42"); INT(nvram_get_int("a"), -42);
    put("a", "007"); INT(nvram_get_int("a"), 7);
}
CASE("int/get_int_missing_or_empty") { put("a", ""); INT(nvram_get_int("a"), 0); INT(nvram_get_int("missing"), 0); }
CASE("int/get_int_stops_at_other_text") {
    put("a", "192.168.1.2"); INT(nvram_get_int("a"), 192);
    put("a", "10 minutes"); INT(nvram_get_int("a"), 10);
}
UNCONFIRMED_CASE("int/get_int_of_text_is_0") { put("a", "auto"); INT(nvram_get_int("a"), 0); }
UNCONFIRMED_CASE("int/get_int_of_hex_is_0") { put("a", "0x10"); INT(nvram_get_int("a"), 0); }
CASE("int/get_int_too_big_no_crash") { put("a", "99999999999999999999999999999999999999999999"); nvram_get_int("a"); }
/* What nvram_set_int used to store. Conflicts with get_int_of_text_is_0. */
CASE("int/get_int_binary") { int n = 0x01020304; put_data("a", &n, 4); INT(nvram_get_int("a"), n); }

/* --- getall --- */

CASE("getall/entries") {
    char *buf = filled(5000, 0);
    put("a", "1"); put("b", "x=y"); put("empty", ""); put("c", "two words\nand lines");
    nvram_getall(buf, 5000);
    CHECK(has_entry(buf, 4, "a=1"));
    CHECK(has_entry(buf, 4, "b=x=y"));
    CHECK(has_entry(buf, 4, "empty="));
    CHECK(has_entry(buf, 4, "c=two words\nand lines"));
}
CASE("getall/ends_with_empty_string") {
    char *buf = guarded(5000), *p;
    int n = 0;
    put("a", "1"); put("b", "2"); put("c", "3");
    nvram_getall(buf, 5000);
    for (p = buf; *p && n < 10; p += strlen(p) + 1, n++);
    INT(n, 3);
}
CASE("getall/empty_store") { char buf[9]; memset(buf, 0xff, 9); nvram_getall(buf, 9); INT(buf[0], 0); }
CASE("getall/sizes_programs_use") {
    static const int sizes[] = {0x10000, 0x1f000, 0x20000, 0x30000, 0x40000, 0x80000};
    char key[20], *val = filled(180, 'v');
    unsigned i;
    for (i = 0; i < 300; i++) { snprintf(key, 20, "key_%d", i); put(key, val); }
    for (i = 0; i < 6; i++) {
        char *buf = calloc(1, sizes[i]), *p;
        int n = 0;
        nvram_getall(buf, sizes[i]);
        for (p = buf; *p; p += strlen(p) + 1) n++;
        INT(n, 300);
        free(buf);
    }
}
CASE("getall/too_small_for_value") { put("key", filled(100, 'v')); CHECK(nvram_getall(guarded(50), 50) != success); }
CASE("getall/too_small_for_key") { put("a_long_key", "v"); CHECK(nvram_getall(guarded(5), 5) != success); }
CASE("getall/too_small_for_second") {
    put("k1", "0123456789"); put("k2", "0123456789");
    CHECK(nvram_getall(guarded(14), 14) != success);
    CHECK(nvram_getall(guarded(15), 15) != success);
}
CASE("getall/long_values") {
    char *buf = calloc(1, 80000);
    put("key", filled(60000, 'v'));
    nvram_getall(buf, 80000);
    INT(strlen(buf), 60004);
}
CASE("getall/skips_a_directory") {
    char *buf = calloc(1, 500);
    put("a", "1"); put("z", "2");
    CHECK(!mkdir(STORE "/dir", 0755));
    nvram_getall(buf, 500);
    CHECK(has_entry(buf, 3, "a=1"));
    CHECK(has_entry(buf, 3, "z=2"));
    INT(nvram_getall(buf, 500), success);
    CHECK(!has_entry(buf, 3, "dir="));
}

/* --- Lists --- */

#define SEP "\xff"
CASE("list/add") {
    nvram_list_add("l", "one");
    STR(stored("l"), "one");
    nvram_list_add("l", "two");
    STR(stored("l"), "one" SEP "two");
}
CASE("list/add_existing") { put("l", "one" SEP "two"); nvram_list_add("l", "two"); STR(stored("l"), "one" SEP "two"); }
CASE("list/add_tail_of_existing") { put("l", "xone"); nvram_list_add("l", "one"); STR(stored("l"), "xone" SEP "one"); }
CASE("list/add_too_long") {
    char *v = filled(4090, 'v');
    put("l", v);
    CHECK(nvram_list_add("l", "too long") != success);
    STR(stored("l"), v);
}
CASE("list/exist") {
    put("l", "one" SEP "two");
    CHECK(nvram_list_exist("l", "one", 0));
    CHECK(nvram_list_exist("l", "two", 0));
    CHECK(!nvram_list_exist("l", "three", 0));
}
CASE("list/exist_whole_entries_only") { put("l", "xone"); CHECK(!nvram_list_exist("l", "one", 0)); CHECK(!nvram_list_exist("l", "xon", 0)); }
CASE("list/exist_returns_entry") {
    char *p;
    put("l", "xone" SEP "one");
    p = nvram_list_exist("l", "one", 0xdeadbeef);
    CHECK(p);
    free(malloc(4096));
    memset(malloc(4096), 'z', 4096);
    STR(p, "one");
}
CASE("list/del") {
    put("l", "one" SEP "two" SEP "three");
    nvram_list_del("l", "two");
    CHECK(!strstr(stored("l"), "two"));
    CHECK(!nvram_list_exist("l", "two", 0));
    CHECK(strstr(stored("l"), "one"));
    CHECK(strstr(stored("l"), "three"));
}
static void del(const char *list, const char *val, const char *want) {
    put("l", list);
    nvram_list_del("l", val);
    STR(stored("l"), want);
}
CASE("list/del_leaves_the_others") {
    del("one" SEP "two" SEP "three", "one", "two" SEP "three");
    del("one" SEP "two" SEP "three", "two", "one" SEP "three");
    del("one" SEP "two" SEP "three", "three", "one" SEP "two");
    del("one", "one", "");
    del("xone" SEP "onex", "one", "xone" SEP "onex");
    nvram_list_del("missing", "one");
    CHECK(!stored("missing"));
}
CASE("list/del_missing") { put("l", "one"); nvram_list_del("l", "two"); STR(stored("l"), "one"); }

/* --- Files of defaults --- */

static void parse(const char *data, size_t len) {
    int fd = open("/tmp/defaults", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(write(fd, data, len) == (ssize_t)len);
    close(fd);
    nvram_parse_nvram_from_file("/tmp/defaults");
}
CASE("file/entries") {
    static const char d[] = "a=1\0empty=\0eq=x=y\0last=two words";
    parse(d, sizeof(d));
    STR(stored("a"), "1");
    STR(stored("empty"), "");
    STR(stored("eq"), "x=y");
    STR(stored("last"), "two words");
}
CASE("file/last_entry_wins") { static const char d[] = "a=1\0a=2"; parse(d, sizeof(d)); STR(stored("a"), "2"); }
CASE("file/no_final_nul") { static const char d[] = "a=1\0b=2"; parse(d, sizeof(d) - 1); STR(stored("a"), "1"); STR(stored("b"), "2"); }
CASE("file/missing") { nvram_parse_nvram_from_file("/tmp/no_such_file"); }
CASE("file/empty") { parse("", 0); }
CASE("file/value_longer_than_1024") {
    char *d = filled(3000, 'v');
    memcpy(d, "a=", 2);
    parse(d, 3001);
    CHECK(strlen(stored("a")) >= 1023);
}
CASE("file/key_longer_than_1024") {
    char *d = filled(3000, 'k');
    memcpy(d + 2990, "=v\0b=2\0\0\0", 10);
    parse(d, 2997);
    STR(stored("b"), "2");
}

/* --- Families without a program to check with --- */

UNCONFIRMED_CASE("apmib/set_get") {
    int in = 1234, out = -1;
    apmib_set(10, &in);
    CHECK(apmib_get(10, &out));
    INT(out, 1234);
}
UNCONFIRMED_CASE("apmib/get_zero") {
    int in = 0, out = -1;
    apmib_set(10, &in);
    CHECK(apmib_get(10, &out));
    INT(out, 0);
}
UNCONFIRMED_CASE("apmib/missing_leaves_buffer") { int out = 77; INT(apmib_get(11, &out), 0); INT(out, 77); }
UNCONFIRMED_CASE("envram/zero_is_success") {
    INT(envram_set("k", "v"), 0);
    INT(envram_match("k", "v"), 0);
    INT(envram_match("k", "x"), 1);
    INT(envram_commit(), 0);
    INT(envram_load(), 0);
    INT(envram_safe_load(), 0);
    INT(envram_default(), 0);
    INT(envram_unset("k"), 0);
    CHECK(!stored("k"));
    INT(envram_setf("k", "%d-%s", 5, "x"), 0);
    STR(stored("k"), "5-x");
}
UNCONFIRMED_CASE("envram/get") {
    char buf[64];
    put("k", "v");
    INT(envram_get("k", buf), 0);
    STR(buf, "v");
}
UNCONFIRMED_CASE("envram/get_value_over_64_bytes") {
    char *buf = guarded(64);
    put("k", filled(200, 'v'));
    envram_get("k", buf);
    INT(strlen(buf), 63);
}
UNCONFIRMED_CASE("envram/getf") {
    int n = 0;
    char s[10];
    put("k", "12 abc");
    envram_getf("k", "%d %9s", &n, s);
    INT(n, 12);
    STR(s, "abc");
}
UNCONFIRMED_CASE("acos/config_get") {
    char *buf = guarded(64);
    put("wan1_ip", "1.2.3.4");
    WAN_ith_CONFIG_GET(buf, "wan%d_%s", 1, "ip");
    STR(buf, "1.2.3.4");
    put("wan1_ip", filled(200, 'v'));
    WAN_ith_CONFIG_GET(buf, "wan%d_%s", 1, "ip");
    INT(strlen(buf), 63);
}
UNCONFIRMED_CASE("acos/read_returns_0") { char b[9]; put("k", "v"); INT(acosNvramConfig_read("k", b, 9), 0); STR(b, "v"); }
UNCONFIRMED_CASE("acos/write_with_third_argument") { acosNvramConfig_write("k", "v", 1); STR(stored("k"), "v"); }
UNCONFIRMED_CASE("acos/all_functions_exist") {
    CHECK(acosNvramConfig_readAsInt);
    CHECK(acosNvramConfig_writeAsInt);
    CHECK(acosNvramConfig_readDefault);
    CHECK(acosNvramConfig_exist);
}
UNCONFIRMED_CASE("adv/values") {
    char *buf = calloc(1, 100);
    nvram_set_adv(1, "k", "v");
    STR(nvram_get_adv(1, "k"), "v");
    INT(nvram_getall_adv(1, buf, 100), 0);
    STR(buf, "k=v");
    INT(nvram_state(0, NULL, NULL), 0);
}
UNCONFIRMED_CASE("adv/lock_returns_0") { INT(nvram_lock_adv(), 0); INT(nvram_unlock_adv(), 0); }

/* --- The program's own state --- */

CASE("state/errno_is_kept") {
    char buf[100];
    errno = 1234;
    nvram_set("k", "v"); INT(errno, 1234);
    nvram_get("k"); INT(errno, 1234);
    nvram_get("missing"); INT(errno, 1234);
    nvram_getall(buf, 100); INT(errno, 1234);
    nvram_unset("k"); nvram_unset("k"); INT(errno, 1234);
}
CASE("state/strtok_is_kept") {
    char s[] = "a,b,c";
    put("l", "one" SEP "two");
    STR(strtok(s, ","), "a");
    nvram_list_exist("l", "two", 0);
    nvram_list_add("l", "three");
    STR(strtok(NULL, ","), "b");
}
/* Every function, for the two cases below */
static void call_everything(void) {
    char *buf = malloc(5000);
    int n = 1;
    nvram_init(); nvram_set("k", "v"); nvram_set_int("n", 5); nvram_get("k"); nvram_get("missing"); nvram_safe_get("k");
    nvram_default_get("d", "x"); nvram_get_buf("k", buf, 5000); nvram_get_int("n"); nvram_get_int("missing");
    put("bin", "\x01\x02\x03"); nvram_get_int("bin"); put("e", ""); nvram_get_int("e"); nvram_getall(buf, 5000); nvram_getall(buf, 3);
    nvram_list_add("l", "a"); nvram_list_add("l", "b"); nvram_list_exist("l", "b", 0); nvram_list_del("l", "a");
    nvram_match("k", "v"); nvram_invmatch("k", "v"); nvram_nset("v", "k%d", 1); nvram_nget("k%d", 1); nvram_nmatch("v", "k%d", 1);
    nvram_nset_int(3, "k%d", 1); apmib_set(3, &n); apmib_get(3, &n); WAN_ith_CONFIG_GET(buf, "k%d", 1); envram_get("k", buf);
    envram_getf("k", "%d", &n); envram_setf("k", "%d", 1); nvram_bufset(1, "k", "v"); nvram_bufget(1, "k"); nvram_set("a/b", "v");
    mkdir(STORE "/dir", 0755); nvram_get("dir"); nvram_getall(buf, 5000); nvram_unset("dir"); rmdir(STORE "/dir");
    parse("a=1\0b=2", 8); nvram_parse_nvram_from_file("/no/such/file"); nvram_commit(); nvram_unset("k"); nvram_safe_unset("n"); nvram_clear(); nvram_reset(); nvram_close();
    free(buf);
}
CASE("state/no_file_is_left_open") { int before = count_fds(); call_everything(); INT(count_fds(), before); }
CASE_MAY_HANG("state/lock_is_released") { call_everything(); CHECK(lock_is_free()); call_everything(); }
CASE("state/environment_functions") {
    if (!libinject_getenv) return;
    STR(libinject_getenv("TEST_ENV"), "from_env");
    CHECK(!libinject_getenv("TEST_EN"));
    CHECK(!libinject_getenv("TEST_ENV2"));
    setenv("TEST_NEW", "new", 1);
    STR(libinject_getenv("TEST_NEW"), "new");
    setenv("TEST_NEW", "", 1);
    STR(libinject_getenv("TEST_NEW"), "");
    unsetenv("TEST_NEW");
    CHECK(!libinject_getenv("TEST_NEW"));
}
CASE("state/getenv_after_clearenv") {
    clearenv();
    CHECK(!libinject_getenv("TEST_ENV"));
    nvram_set("k", "v");
    STR(nvram_get("k"), "v");
    setenv("A", "b", 1);
    STR(libinject_getenv("A"), "b");
}
#define SIGN(x) (((x) > 0) - ((x) < 0))
CASE("state/string_functions") {
    static const char *s[] = {"", "a", "ab", "b", "abc", "DYNVALDYNVALDYNVAL", "DYNVAL"};
    int i, j, n;
    for (i = 0; i < 7; i++) for (j = 0; j < 7; j++) {
        INT(SIGN(libinject_strcmp(s[i], s[j])), SIGN(strcmp(s[i], s[j])));
        for (n = 0; n < 5; n++) INT(SIGN(libinject_strncmp(s[i], s[j], n)), SIGN(strncmp(s[i], s[j], n)));
    }
    STR(libinject_strstr("hello world", "o w"), "o world");
    STR(libinject_strstr("aaab", "aab"), "aab");
    STR(libinject_strstr("abc", ""), "abc");
    CHECK(!libinject_strstr("abc", "abcd"));
    CHECK(!libinject_strstr("", "a"));
}
CASE("state/strcmp_bytes_over_127") {
    CHECK(libinject_strcmp("\xc3", "a") > 0);
    CHECK(libinject_strcmp("a", "\xff") < 0);
    CHECK(libinject_strncmp("\xc3", "a", 1) > 0);
}
CASE("state/strstr_empty_in_empty") { STR(libinject_strstr("", ""), ""); }

/* --- The store's file system --- */

static void remount(const char *opts, int ro) {
    CHECK(!umount2(STORE, MNT_DETACH));
    CHECK(!mount("tmpfs", STORE, "tmpfs", 0, opts));
}
static void fill(void) {
    static char page[4096];
    int fd = open(STORE "/filler", O_WRONLY | O_CREAT | O_APPEND, 0644);
    while (write(fd, page, sizeof(page)) > 0);
    close(fd);
}
CASE("store/full_set_fails") {
    remount("size=64k", 0);
    fill();
    CHECK(nvram_set("key", "value") != success);
    CHECK(lock_is_free());
}
CASE("store/full_big_set_fails") {
    remount("size=64k", 0);
    CHECK(nvram_set("key", filled(100000, 'v')) != success);
}
CASE("store/full_set_keeps_old_value") {
    remount("size=64k", 0);
    put("key", "old");
    fill();
    nvram_set("key", filled(9000, 'n'));
    STR(stored("key"), "old");
}
CASE("store/full_set_keeps_old_big_value") {
    char *old = filled(9000, 'o');
    remount("size=64k", 0);
    put("key", old);
    fill();
    CHECK(nvram_set("key", filled(20000, 'n')) != success);
    STR(stored("key"), old);
    /* What needs no more space works */
    INT(nvram_set("key", filled(9000, 'n')), success);
    STR(stored("key"), filled(9000, 'n'));
    INT(nvram_set("key", filled(5000, 'm')), success);
    STR(stored("key"), filled(5000, 'm'));
    INT(nvram_set("key", "small"), success);
    STR(stored("key"), "small");
}
CASE("store/full_set_makes_no_key") {
    remount("size=64k", 0);
    fill();
    nvram_set("small", "v"); nvram_set("big", filled(9000, 'n'));
    CHECK(!stored("small"));
    CHECK(!stored("big"));
    remount("size=64k", 0);
    put("empty", "");
    nvram_set("empty", filled(100000, 'n'));
    STR(stored("empty"), "");
}
CASE("store/sizes") {
    static const int sizes[] = {0, 1, 4095, 4096, 4097, 9000, 8192, 20000, 4097, 5000, 100, 6000, 0};
    unsigned i;
    for (i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
        char *v = filled(sizes[i], 'a' + i);
        INT(nvram_set("key", v), success);
        STR(stored("key"), v);
    }
}
CASE("store/full_then_freed") {
    remount("size=64k", 0);
    fill();
    nvram_set("key", "value");
    unlink(STORE "/filler");
    INT(nvram_set("key", "value"), success);
    STR(nvram_get("key"), "value");
}
CASE("store/no_inodes") {
    remount("nr_inodes=3", 0);
    put("a", "1"); put("b", "2");
    CHECK(nvram_set("c", "3") != success);
    INT(nvram_set("a", "4"), success);
    STR(nvram_get("a"), "4");
}
CASE("store/read_only") {
    char buf[50] = "", *v;
    put("key", "old");
    CHECK(!mount(NULL, STORE, NULL, MS_REMOUNT | MS_RDONLY, NULL));
    CHECK(nvram_set("key", "new") != success);
    CHECK(nvram_unset("key") != success);
    CHECK(nvram_clear() != success);
    STR(nvram_get("key"), "old");
    v = nvram_get("missing");
    CHECK(!v || !*v);
    INT(nvram_getall(buf, 50), success);
    STR(buf, "key=old");
    nvram_commit();
    CHECK(lock_is_free());
}
static void drop_root(void) {
    unsigned header[2] = {0x20080522, 0}, none[6] = {0};
    CHECK(!syscall(SYS_capset, header, none));
}
CASE("store/no_permission") {
    char *v;
    put("readable", "r"); put("private", "p");
    chmod(STORE "/readable", 0444);
    chmod(STORE "/private", 0);
    chmod(STORE, 0555);
    drop_root();
    CHECK(nvram_set("new", "v") != success);
    CHECK(nvram_set("readable", "v") != success);
    CHECK(nvram_unset("readable") != success);
    STR(nvram_get("readable"), "r");
    v = nvram_get("private");
    CHECK(!v || !*v);
    CHECK(lock_is_free());
}
CASE_MAY_HANG("store/missing") {
    char buf[20], *v;
    CHECK(!umount2(STORE, MNT_DETACH));
    CHECK(!rmdir(STORE));
    CHECK(nvram_set("key", "v") != success);
    v = nvram_get("key");
    CHECK(!v || !*v);
    CHECK(nvram_getall(buf, 20) != success);
    CHECK(nvram_clear() != success);
    nvram_unset("key"); nvram_commit(); nvram_get_int("key"); nvram_reset();
}
CASE("store/chroot") {
    put("key", "v");
    mkdir("/tmp/jail", 0755);
    CHECK(!chroot("/tmp/jail"));
    CHECK(!chdir("/"));
    STR(nvram_get("key"), "v");
}
CASE("store/chroot_no_crash") {
    char buf[20], *v;
    int before = count_fds();
    put("key", "v");
    nvram_get("key");
    mkdir("/tmp/jail", 0755);
    CHECK(!chroot("/tmp/jail"));
    v = nvram_get("key");
    CHECK(!v || !*v || !strcmp(v, "v"));
    nvram_set("key", "w"); nvram_getall(buf, 20); nvram_clear(); nvram_commit(); nvram_unset("key");
    INT(count_fds(), before);
}
CASE("store/directory_as_key") {
    char *v, buf[20] = "x";
    CHECK(!mkdir(STORE "/dir", 0755));
    v = nvram_get("dir");
    CHECK(!v || !*v);
    nvram_get_buf("dir", buf, 20);
    STR(buf, "");
    INT(nvram_get_int("dir"), 0);
    CHECK(nvram_set("dir", "v") != success);
    CHECK(nvram_unset("dir") != success);
    CHECK(lock_is_free());
}
CASE("store/clear_with_a_directory") { mkdir(STORE "/dir", 0755); put("a", "1"); put("z", "2"); nvram_clear(); CHECK(!stored("a")); CHECK(!stored("z")); }
CASE("store/links") {
    char *v;
    CHECK(!symlink("/no/such/file", STORE "/dangling"));
    put("target", "t");
    CHECK(!symlink("target", STORE "/link"));
    v = nvram_get("dangling");
    CHECK(!v || !*v);
    STR(nvram_get("link"), "t");
    nvram_clear();
    CHECK(access(STORE "/target", F_OK));
}
CASE("store/getall_with_a_dangling_link") {
    char *buf = calloc(1, 200);
    symlink("/no/such/file", STORE "/dangling");
    put("a", "1"); put("z", "2");
    nvram_getall(buf, 200);
    CHECK(has_entry(buf, 3, "a=1"));
    CHECK(has_entry(buf, 3, "z=2"));
}

/* --- No resources --- */

/* Leaves room for this many more open files. */
static void use_up_fds(int leave) {
    int fds[1024], n = 0;
    struct rlimit r = {200, 200};
    CHECK(!setrlimit(RLIMIT_NOFILE, &r));
    while (n < 1024 && (fds[n] = dup(0)) >= 0) n++;
    CHECK(n > 0 && n < 1024);
    while (leave--) close(fds[--n]);
}
CASE_MAY_HANG("resources/no_free_fd") {
    char *v, buf[20];
    put("key", "v");
    use_up_fds(0);
    CHECK(nvram_set("key", "w") != success);
    v = nvram_get("key");
    CHECK(!v || !*v);
    CHECK(nvram_getall(buf, 20) != success);
    CHECK(nvram_clear() != success);
    close(150); close(151); close(152);
    INT(nvram_set("key", "w"), success);
    STR(nvram_get("key"), "w");
}
CASE_MAY_HANG("resources/one_free_fd") {
    char *v;
    int before;
    put("key", "v");
    use_up_fds(1);
    before = count_fds();
    CHECK(nvram_set("key", "w") != success);
    v = nvram_get("key");
    CHECK(!v || !*v);
    nvram_get_int("key");
    INT(count_fds(), before);
    CHECK(lock_is_free());
}
CASE("resources/standard_files_closed") {
    out_fd = fcntl(1, F_DUPFD, 50);
    close(0); close(1); close(2);
    nvram_set("key", "value");
    nvram_commit();
    STR(nvram_get("key"), "value");
    STR(stored("key"), "value");
    INT(open("/dev/null", O_RDONLY), 0);
}
CASE("resources/small_thread_stack") {
    pthread_t t;
    pthread_attr_t a;
    size_t size = 32768;
    extern void *small_stack_thread(void *);
#ifdef PTHREAD_STACK_MIN
    if (PTHREAD_STACK_MIN > size) size = PTHREAD_STACK_MIN;
#endif
    pthread_attr_init(&a);
    CHECK(!pthread_attr_setstacksize(&a, size));
    CHECK(!pthread_create(&t, &a, small_stack_thread, NULL));
    CHECK(!pthread_join(t, NULL));
}
void *small_stack_thread(void *arg) {
    static char buf[5000];
    int n = 1;
    nvram_set("k", "v"); nvram_get("k"); nvram_list_add("l", "a"); nvram_list_add("l", "b"); nvram_list_del("l", "b");
    nvram_getall(buf, 5000); nvram_nset("v", "k%d", 1); nvram_nget("k%d", 1); nvram_match("k", "v"); apmib_set(3, &n);
    parse("a=1", 4); nvram_unset("k"); nvram_clear();
    return NULL;
}

/* --- Processes, threads and signals --- */

static int set_from_child(void) { nvram_set("child", "c"); return !strcmp(nvram_get("parent"), "p"); }
CASE("process/fork") {
    nvram_set("parent", "p");
    CHECK(other_process(set_from_child));
    STR(nvram_get("child"), "c");
}
static int set_only(void) { nvram_set("key", "new"); return 1; }
CASE("process/seen_without_commit") { nvram_set("key", "old"); nvram_get("key"); other_process(set_only); STR(nvram_get("key"), "new"); }
static void at_exit(void) { nvram_set("exit", "e"); }
static int exits(void) { atexit(at_exit); exit(0); }
CASE("process/atexit_handler") { other_process(exits); STR(stored("exit"), "e"); }
static int daemonizes(void) {
    if (fork()) _exit(0);
    setsid();
    close(0); close(1); close(2);
    nvram_set("daemon", nvram_get("key"));
    _exit(0);
}
CASE("process/daemon") {
    int i;
    nvram_set("key", "v");
    other_process(daemonizes);
    for (i = 0; i < 4000 && (!stored("daemon") || !*stored("daemon")); i++) usleep(5000);
    STR(stored("daemon"), "v");
}
CASE_MAY_HANG("process/killed_with_the_lock") {
    pid_t p = start_holder();
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    nvram_set("key", "v");
    STR(nvram_get("key"), "v");
}
/* A thread holds the lock while another one starts a program: a daemon, say. */
CASE_MAY_HANG("process/killed_with_the_lock_leaves_a_child") {
    pthread_t t;
    pid_t p;
    make_fifo();
    if (!(p = fork())) {
        pthread_create(&t, NULL, get_fifo_thread, NULL);
        wait_until_held();
        if (!fork()) { for (;;) pause(); }
        kill(getpid(), SIGKILL);
    }
    waitpid(p, NULL, 0);
    nvram_set("key", "v");
}
CASE("process/lock_is_not_inherited_by_programs") {
    pthread_t t;
    int i, before[256];
    for (i = 0; i < 256; i++) before[i] = fcntl(i, F_GETFD);
    make_fifo();
    pthread_create(&t, NULL, get_fifo_thread, NULL);
    wait_until_held();
    for (i = 0; i < 256; i++)
        if (before[i] < 0 && fcntl(i, F_GETFD) >= 0 && !(fcntl(i, F_GETFD) & FD_CLOEXEC)) FAIL("a program would inherit file %d", i);
}
static void *set_key_thread(void *arg) { nvram_set("key", "new"); return NULL; }
CASE("thread/waits_for_the_lock") {
    pthread_t a, b;
    int i;
    make_fifo();
    put("key", "old");
    pthread_create(&a, NULL, get_fifo_thread, NULL);
    wait_until_held();
    pthread_create(&b, NULL, set_key_thread, NULL);
    for (i = 0; i < 40; i++) { usleep(5000); STR(stored("key"), "old"); }
    release_fifo();
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    STR(stored("key"), "new");
}
static volatile int stop;
static void *whole_values_thread(void *arg) {
    while (!stop) {
        char *v = nvram_get("key");
        size_t n = strlen(v);
        if (n != 3000 || strspn(v, *v == 'a' ? "a" : "b") != n) return v;
        free(v);
    }
    return NULL;
}
CASE("thread/values_are_whole") {
    char *a = filled(3000, 'a'), *b = filled(3000, 'b');
    pthread_t t[3];
    void *r;
    int i;
    put("key", a);
    for (i = 0; i < 3; i++) CHECK(!pthread_create(&t[i], NULL, whole_values_thread, NULL));
    for (i = 0; i < 150; i++) nvram_set("key", i % 2 ? a : b);
    stop = 1;
    for (i = 0; i < 3; i++) { pthread_join(t[i], &r); if (r) FAIL("read %d bytes, %.10s..., which nobody set", (int)strlen(r), (char *)r); }
}
static void *own_key_thread(void *arg) {
    char key[20], val[20];
    int i;
    for (i = 0; i < 40; i++) {
        snprintf(key, 20, "key_%ld", (long)arg);
        snprintf(val, 20, "%d", i);
        nvram_set(key, val);
        if (atoi(nvram_get(key)) != i || nvram_get_int(key) != i) return arg;
        nvram_unset(key);
    }
    return NULL;
}
CASE("thread/own_keys") {
    pthread_t t[4];
    void *r;
    long i;
    for (i = 0; i < 4; i++) CHECK(!pthread_create(&t[i], NULL, own_key_thread, (void *)(i + 1)));
    for (i = 0; i < 4; i++) { pthread_join(t[i], &r); CHECK(!r); }
}
static void get_in_handler(int sig) {
    char *v = nvram_get("key");
    _exit(v && !strcmp(v, "v") ? 0 : 1);
}
CASE("signal/handler_uses_nvram") {
    pid_t p;
    int st;
    put("key", "v");
    if (!(p = fork())) { signal(SIGUSR1, get_in_handler); nvram_get("key"); raise(SIGUSR1); _exit(2); }
    waitpid(p, &st, 0);
    INT(st, 0);
}
/* The signal arrives while the program is in nvram_get, with the lock. */
CASE_MAY_HANG("signal/handler_uses_nvram_during_a_call") {
    pid_t p;
    int st;
    put("key", "v");
    make_fifo();
    if (!(p = fork())) {
        struct sigaction sa = {.sa_handler = get_in_handler, .sa_flags = SA_RESTART};
        sigaction(SIGUSR1, &sa, NULL);
        nvram_get("fifo");
        _exit(2);
    }
    wait_until_held();
    kill(p, SIGUSR1);
    usleep(50000);
    release_fifo(); /* So that nvram_get can end: the handler may wait for that */
    waitpid(p, &st, 0);
    INT(st, 0);
}
CASE("signal/mask_is_kept") {
    sigset_t set, now;
    char buf[50];
    int i;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    sigaddset(&set, 40);
    CHECK(!sigprocmask(SIG_SETMASK, &set, NULL));
    nvram_set("key", "v"); nvram_get("key"); nvram_get_int("key"); nvram_getall(buf, 50); nvram_getall(buf, 2);
    nvram_unset("key"); nvram_commit(); nvram_clear();
    CHECK(!sigprocmask(SIG_SETMASK, NULL, &now));
    for (i = 1; i < 64; i++) if (i != 32 && i != 33) INT(sigismember(&now, i) == 1, i == SIGUSR2 || i == 40);
}
static void do_nothing(int sig) {}
CASE("signal/does_not_break_the_lock") {
    pid_t holder, setter;
    int i;
    put("key", "old");
    holder = start_holder();
    if (!(setter = fork())) {
        struct sigaction sa = {.sa_handler = do_nothing};
        sigaction(SIGUSR1, &sa, NULL);
        put("ready", "");
        nvram_set("key", "new");
        _exit(0);
    }
    for (i = 0; i < 4000 && !stored("ready"); i++) usleep(5000);
    for (i = 0; i < 100; i++) {
        usleep(5000);
        kill(setter, SIGUSR1);
        if (strcmp(stored("key"), "old")) FAIL("set wrote while another process had the lock");
    }
    kill(setter, SIGKILL);
    kill(holder, SIGKILL);
}

/* --- Loading --- */

CASE("load/replaces_every_name") {
    int i;
    for (i = 0; used_pointers[i]; i++) if (used_pointers[i] == vendor_pointers[i]) FAIL("%s is the firmware's", used_names[i]);
}
CASE("load/vendor_function_uses_replaced_ones") {
    put("a", "v");
    nvram_vendor_copy("b", "a");
    STR(stored("b"), "v");
}
CASE("load/library_without_the_dependency") { user_set("k", "v"); STR(user_get("k"), "v"); STR(stored("k"), "v"); }
CASE("load/constructors") { STR(early_value, "early"); STR(vendor_ctor_value(), "early"); }

/* --- Running them --- */

/* A process for each case, with its own mounts. */
typedef struct { test_case *t; pid_t pid; int out; struct timespec start; } running;

static void start(running *r, test_case *t) {
    int fd[2];
    pipe(fd);
    fcntl(fd[0], F_SETFL, O_NONBLOCK);
    fcntl(fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(fd[1], F_SETFD, FD_CLOEXEC);
    r->t = t;
    r->out = fd[0];
    clock_gettime(CLOCK_MONOTONIC, &r->start);
    if ((r->pid = fork())) {
        close(fd[1]);
        return;
    }
    setpgid(0, 0);
    out_fd = fd[1];
    if (unshare(CLONE_NEWNS) || mount("tmpfs", "/tmp", "tmpfs", 0, NULL) || mount("tmpfs", "/igloo", "tmpfs", 0, NULL) ||
        mkdir(STORE, 0755) || mount("tmpfs", STORE, "tmpfs", 0, NULL))
        FAIL("can't mount: %s", strerror(errno));
    success = nvram_set("probe", "1");
    unlink(STORE "/probe");
    t->fn();
    if (vendor_was_called()) fail("the firmware's own function was called");
    _exit(0);
}

static int hangs;

/* Returns 1 if it's done. */
static int check(running *r) {
    char msg[700], line[900];
    struct timespec now;
    int st = 0, n, i, hang = 0;
    if (!waitpid(r->pid, &st, WNOHANG)) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - r->start.tv_sec <= r->t->secs) return 0;
        hang = 1;
    }
    kill(-r->pid, SIGKILL);
    hangs += hang;
    if (hang) waitpid(r->pid, NULL, 0);
    n = read(r->out, msg, sizeof(msg) - 1);
    msg[n > 0 ? n : 0] = 0;
    for (i = 0; msg[i]; i++) if (msg[i] < ' ' || msg[i] > '~') msg[i] = '.';
    close(r->out);
    /* In one write, or a message from QEMU could end up in the middle */
    n = snprintf(line, sizeof(line), "\nRESULT %s %s %s%s\n", r->t->name,
           hang ? "hang" : WIFSIGNALED(st) ? "crash" : WEXITSTATUS(st) ? "fail" : "pass",
           r->t->unconfirmed ? "(unconfirmed) " : "",
           hang ? "" : WIFSIGNALED(st) ? strsignal(WTERMSIG(st)) : msg);
    write(1, line, n);
    return 1;
}

int main(int argc, char **argv) {
    enum { AT_ONCE = 6 };
    running r[AT_ONCE];
    int i, n = 0, next = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (next < n_tests || n) {
        if (hangs > 20) { puts("too many tests hang"); return 1; }
        while (n < AT_ONCE && next < n_tests) {
            test_case *t = &tests[next++];
            if (!fnmatch(argc > 1 ? argv[1] : "*", t->name, 0)) start(&r[n++], t);
        }
        for (i = 0; i < n; i++) if (check(&r[i])) r[i--] = r[--n];
        usleep(2000);
    }
    puts("END");
    return 0;
}
