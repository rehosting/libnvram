/* A firmware's own NVRAM library: vendor_names.c defines every name that the
 * preloaded library replaces. None of those may ever be called. */
__attribute__((visibility("hidden"))) int vendor_called;
int vendor_was_called(void) { return vendor_called; }

char *nvram_get(const char *key);
int nvram_set(const char *key, const char *val);

/* The vendor's functions that nobody replaces use the replaced ones. */
int nvram_vendor_copy(const char *to, const char *from) {
    char *val = nvram_get(from);
    return val ? nvram_set(to, val) : -1;
}

/* Vendor libraries read settings before main(). */
static char *ctor_value;
char *vendor_ctor_value(void) { return ctor_value; }
__attribute__((constructor)) static void vendor_ctor(void) {
    ctor_value = nvram_get("ctor_key");
}
