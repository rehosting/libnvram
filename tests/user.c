/* A library that uses NVRAM functions, and isn't linked with the library that has them. */
char *nvram_get(const char *key);
int nvram_set(const char *key, const char *val);

char *user_get(const char *key) { return nvram_get(key); }
int user_set(const char *key, const char *val) { return nvram_set(key, val); }
