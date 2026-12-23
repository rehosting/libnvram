/* A program that needs very little of its libc, to run with parts of it missing. */
#include <unistd.h>

int nvram_set(const char *key, const char *val);
int nvram_set_int(const char *key, int val);
int nvram_get_int(const char *key);
int nvram_get_buf(const char *key, char *buf, unsigned long size);
int nvram_match(const char *key, const char *val);
int nvram_getall(char *buf, unsigned long size);
int nvram_unset(const char *key);
int nvram_clear(void);
char *nvram_safe_get(const char *key);

/* This program has its own function of that name. The library must not use it. */
char *nvram_get(const char *key) { return "tiny's own"; }

static int same(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

#define CHECK(x) do { if (!(x)) { write(1, "TINY FAILED " #x "\n", sizeof("TINY FAILED " #x "\n") - 1); _exit(1); } } while (0)

int main(int argc, char **argv) {
    static char buf[4096];
    if (argc > 1) {
        write(1, "TINY ALONE\n", 11);
        _exit(0);
    }
    nvram_clear();
    nvram_set("key", "value");
    nvram_get_buf("key", buf, sizeof(buf));
    CHECK(same(buf, "value"));
    CHECK(same(nvram_safe_get("key"), "value"));
    CHECK(same(nvram_get("key"), "tiny's own"));
    CHECK(nvram_match("key", "value"));
    CHECK(!nvram_match("key", "other"));
    nvram_getall(buf, sizeof(buf));
    CHECK(same(buf, "key=value"));
    nvram_set_int("key", -12);
    CHECK(nvram_get_int("key") == -12);
    nvram_unset("key");
    nvram_get_buf("key", buf, sizeof(buf));
    CHECK(same(buf, ""));
    write(1, "TINY OK\n", 8);
    _exit(0);
}
