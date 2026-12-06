/*
 * Warm H5Mget benchmark for genuine datatype conversion. This is not part of
 * the HDF5 build. See conversion-fallback-report.md and conversion_fallback.py.
 *
 * build FILE ENTRIES CASE
 * lookup FILE ENTRIES CASE both|value LOOKUPS PASSES
 *
 * Values and keys have independent, explicit expected representations. All
 * expected bytes, lookup keys and result buffers are prepared before timing.
 * Every entry is read and verified before measuring; every measured result is
 * verified after its pass. File/map opening, warming and checking are excluded.
 * "both" converts the key and value; "value" uses an unchanged stored key.
 * The "identical" case is a separate control with no genuine conversion.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <valgrind/callgrind.h>

#include "hdf5.h"

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED %s line %d\n", #c, __LINE__);                                            \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)

#define CAP 64

typedef enum { IDENTICAL, INTEGER_ENDIAN, INTEGER_WIDTH, FLOAT_WIDTH, STRING_PADDING, STRING_WIDTH } case_t;

typedef struct {
    case_t kind;
    hid_t  stored, memory;
    size_t stored_size, memory_size;
} types_t;

typedef struct {
    unsigned char stored_key[CAP], memory_key[CAP], stored_value[CAP], memory_value[CAP];
} sample_t;

static const char *case_names[] = {"identical",   "integer_endian", "integer_width",
                                   "float_width", "string_padding", "string_width"};

static double
now(clockid_t clock_id)
{
    struct timespec ts;
    CHECK(clock_gettime(clock_id, &ts) == 0);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t
mix(uint64_t x)
{
    x += UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static hid_t
string_type(size_t size, H5T_str_t padding)
{
    hid_t type = H5Tcopy(H5T_C_S1);
    CHECK(type >= 0 && H5Tset_size(type, size) >= 0 && H5Tset_strpad(type, padding) >= 0);
    return type;
}

static types_t
make_types(const char *name)
{
    types_t  t = {IDENTICAL, H5I_INVALID_HID, H5I_INVALID_HID, 0, 0};
    unsigned i;
    for (i = 0; i < sizeof(case_names) / sizeof(case_names[0]); i++)
        if (!strcmp(name, case_names[i]))
            break;
    CHECK(i < sizeof(case_names) / sizeof(case_names[0]));
    t.kind = (case_t)i;
    switch (t.kind) {
        case IDENTICAL:
            t.stored = H5Tcopy(H5T_STD_I32LE);
            t.memory = H5Tcopy(H5T_STD_I32LE);
            break;
        case INTEGER_ENDIAN:
            t.stored = H5Tcopy(H5T_STD_I32BE);
            t.memory = H5Tcopy(H5T_STD_I32LE);
            break;
        case INTEGER_WIDTH:
            t.stored = H5Tcopy(H5T_STD_I64LE);
            t.memory = H5Tcopy(H5T_STD_I32LE);
            break;
        case FLOAT_WIDTH:
            /* Explicitly bounded host assumption, never a silent native-layout oracle. */
            CHECK(sizeof(float) == 4 && sizeof(double) == 8);
            CHECK(H5Tequal(H5T_NATIVE_FLOAT, H5T_IEEE_F32LE) > 0);
            CHECK(H5Tequal(H5T_NATIVE_DOUBLE, H5T_IEEE_F64LE) > 0);
            t.stored = H5Tcopy(H5T_IEEE_F64LE);
            t.memory = H5Tcopy(H5T_IEEE_F32LE);
            break;
        case STRING_PADDING:
            t.stored = string_type(32, H5T_STR_NULLPAD);
            t.memory = string_type(32, H5T_STR_SPACEPAD);
            break;
        case STRING_WIDTH:
            t.stored = string_type(32, H5T_STR_NULLPAD);
            t.memory = string_type(64, H5T_STR_NULLPAD);
            break;
    }
    CHECK(t.stored >= 0 && t.memory >= 0);
    t.stored_size = H5Tget_size(t.stored);
    t.memory_size = H5Tget_size(t.memory);
    CHECK(t.stored_size > 0 && t.stored_size <= CAP && t.memory_size > 0 && t.memory_size <= CAP);
    CHECK(H5Tequal(t.stored, t.memory) == (t.kind == IDENTICAL ? 1 : 0));
    return t;
}

static void
encode_integer(unsigned char *out, uint64_t value, size_t size, int big_endian)
{
    for (size_t i = 0; i < size; i++)
        out[big_endian ? size - 1 - i : i] = (unsigned char)(value >> (8 * i));
}

static sample_t
make_sample(types_t t, size_t index)
{
    sample_t s     = {{0}, {0}, {0}, {0}};
    int64_t  value = (int64_t)(mix(index + 101) % UINT64_C(2000001)) - INT64_C(1000000);

    if (t.kind <= INTEGER_WIDTH) {
        int be = t.kind == INTEGER_ENDIAN;
        encode_integer(s.stored_key, index + 1, t.stored_size, be);
        encode_integer(s.memory_key, index + 1, t.memory_size, 0);
        encode_integer(s.stored_value, (uint64_t)value, t.stored_size, be);
        encode_integer(s.memory_value, (uint64_t)value, t.memory_size, 0);
    }
    else if (t.kind == FLOAT_WIDTH) {
        double dk = (double)(index + 1), dv = (double)value / 8.0;
        float  fk = (float)dk, fv = (float)dv;
        CHECK((double)fk == dk && (double)fv == dv);
        memcpy(s.stored_key, &dk, 8);
        memcpy(s.memory_key, &fk, 4);
        memcpy(s.stored_value, &dv, 8);
        memcpy(s.memory_value, &fv, 4);
    }
    else {
        char key[32], val[32];
        int  nk = snprintf(key, sizeof(key), "key-%08zu", index + 1);
        int  nv = snprintf(val, sizeof(val), "val-%08lld", (long long)value);
        CHECK(nk > 0 && nk < 32 && nv > 0 && nv < 32);
        if (t.kind == STRING_PADDING) {
            memset(s.memory_key, ' ', t.memory_size);
            memset(s.memory_value, ' ', t.memory_size);
        }
        memcpy(s.stored_key, key, (size_t)nk);
        memcpy(s.memory_key, key, (size_t)nk);
        memcpy(s.stored_value, val, (size_t)nv);
        memcpy(s.memory_value, val, (size_t)nv);
    }
    return s;
}

/* Check the independent byte expectations against the public conversion API too. */
static void
check_sample(types_t t, const sample_t *s)
{
    unsigned char buf[CAP] = {0}, bkg[CAP] = {0};
    memcpy(buf, s->memory_key, t.memory_size);
    CHECK(H5Tconvert(t.memory, t.stored, 1, buf, bkg, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(buf, s->stored_key, t.stored_size));
    memset(buf, 0, sizeof(buf));
    memcpy(buf, s->stored_value, t.stored_size);
    CHECK(H5Tconvert(t.stored, t.memory, 1, buf, bkg, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(buf, s->memory_value, t.memory_size));
}

static hid_t
make_fapl(void)
{
    H5AC_cache_config_t cfg;
    hid_t               fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(fapl >= 0 && H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    memset(&cfg, 0, sizeof(cfg));
    cfg.version = H5AC__CURR_CACHE_CONFIG_VERSION;
    CHECK(H5Pget_mdc_config(fapl, &cfg) >= 0);
    cfg.set_initial_size = 1;
    cfg.initial_size = cfg.min_size = cfg.max_size = 64 * 1024 * 1024;
    cfg.incr_mode                                  = H5C_incr__off;
    cfg.flash_incr_mode                            = H5C_flash_incr__off;
    cfg.decr_mode                                  = H5C_decr__off;
    CHECK(H5Pset_mdc_config(fapl, &cfg) >= 0);
    return fapl;
}

static void
close_types(types_t t)
{
    CHECK(H5Tclose(t.stored) >= 0 && H5Tclose(t.memory) >= 0);
}

static void
build_map(const char *path, size_t entries, const char *name)
{
    types_t t    = make_types(name);
    hid_t   fapl = make_fapl(), file = H5Fcreate(path, H5F_ACC_EXCL, H5P_DEFAULT, fapl), map;
    CHECK(file >= 0);
    CHECK((map = H5Mcreate(file, "m", t.stored, t.stored, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    for (size_t i = 0; i < entries; i++) {
        sample_t s = make_sample(t, i);
        check_sample(t, &s);
        CHECK(H5Mput(map, t.stored, s.stored_key, t.stored, s.stored_value, H5P_DEFAULT) >= 0);
    }
    CHECK(H5Mclose(map) >= 0 && H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0);
    close_types(t);
    printf("built case=%s entries=%zu verified=yes\n", name, entries);
}

/* A named, non-inlined region lets Callgrind collect only these H5M calls and loop overhead. */
__attribute__((noinline)) static void
measured_batch(hid_t map, hid_t key_type, hid_t value_type, const unsigned char *keys, size_t key_size,
               unsigned char *out, size_t stride, size_t lookups)
{
    for (size_t i = 0; i < lookups; i++)
        CHECK(H5Mget(map, key_type, keys + i * key_size, value_type, out + i * stride + 1, H5P_DEFAULT) >= 0);
}

static void
lookup(const char *path, size_t entries, const char *name, const char *mode, size_t lookups, int passes)
{
    types_t        t          = make_types(name);
    int            value_only = !strcmp(mode, "value");
    size_t         key_size = value_only ? t.stored_size : t.memory_size, stride = t.memory_size + 2;
    hid_t          key_type = value_only ? t.stored : t.memory;
    unsigned char *keys = malloc(lookups * key_size), *saved = malloc(lookups * key_size);
    unsigned char *expected = malloc(lookups * t.memory_size), *out = malloc(lookups * stride);
    hid_t   fapl = make_fapl(), file = H5Fopen(path, H5F_ACC_RDONLY, fapl), map, stored_key, stored_val;
    hsize_t count;
    CHECK(value_only || !strcmp(mode, "both"));
    CHECK(keys && saved && expected && out && file >= 0);
    CHECK((map = H5Mopen(file, "m", H5P_DEFAULT)) >= 0);
    CHECK(H5Mget_count(map, &count, H5P_DEFAULT) >= 0 && count == entries);
    CHECK((stored_key = H5Mget_key_type(map)) >= 0 && (stored_val = H5Mget_val_type(map)) >= 0);
    CHECK(H5Tequal(stored_key, t.stored) > 0 && H5Tequal(stored_val, t.stored) > 0);
    CHECK(H5Tclose(stored_key) >= 0 && H5Tclose(stored_val) >= 0);

    for (size_t i = 0; i < lookups; i++) {
        sample_t s = make_sample(t, (size_t)(mix(i + 77) % entries));
        memcpy(keys + i * key_size, value_only ? s.stored_key : s.memory_key, key_size);
        memcpy(expected + i * t.memory_size, s.memory_value, t.memory_size);
    }
    memcpy(saved, keys, lookups * key_size);

    /* Populate the entire metadata working set and both conversion paths before timing. */
    for (size_t i = 0; i < entries; i++) {
        sample_t      s = make_sample(t, i);
        unsigned char got[CAP + 2];
        memset(got, 0x5a, sizeof(got));
        CHECK(H5Mget(map, key_type, value_only ? s.stored_key : s.memory_key, t.memory, got + 1,
                     H5P_DEFAULT) >= 0);
        CHECK(!memcmp(got + 1, s.memory_value, t.memory_size));
        CHECK(got[0] == 0x5a && got[t.memory_size + 1] == 0x5a);
    }

    CALLGRIND_START_INSTRUMENTATION;
    for (int p = 1; p <= passes; p++) {
        double wall0, cpu0, wall, cpu, hit;
        memset(out, 0x5a, lookups * stride);
        CHECK(H5Freset_mdc_hit_rate_stats(file) >= 0);
        cpu0  = now(CLOCK_PROCESS_CPUTIME_ID);
        wall0 = now(CLOCK_MONOTONIC);
        measured_batch(map, key_type, t.memory, keys, key_size, out, stride, lookups);
        wall = now(CLOCK_MONOTONIC) - wall0;
        cpu  = now(CLOCK_PROCESS_CPUTIME_ID) - cpu0;
        CHECK(H5Fget_mdc_hit_rate(file, &hit) >= 0 && hit == 1.0);
        for (size_t i = 0; i < lookups; i++) {
            CHECK(!memcmp(out + i * stride + 1, expected + i * t.memory_size, t.memory_size));
            CHECK(out[i * stride] == 0x5a && out[i * stride + t.memory_size + 1] == 0x5a);
        }
        CHECK(!memcmp(keys, saved, lookups * key_size));
        printf("{\"case\":\"%s\",\"mode\":\"%s\",\"entries\":%zu,\"lookups\":%zu,\"pass\":%d,"
               "\"wall_us\":%.9f,\"cpu_us\":%.9f,\"mdc_hit_rate\":%.9f,"
               "\"key_equal\":%d,\"value_equal\":%d,\"verified\":true}\n",
               name, mode, entries, lookups, p, wall * 1e6 / (double)lookups, cpu * 1e6 / (double)lookups,
               hit, (int)H5Tequal(key_type, t.stored), (int)H5Tequal(t.stored, t.memory));
    }
    CALLGRIND_STOP_INSTRUMENTATION;
    {
        sample_t missing = make_sample(t, entries + 12345);
        bool     exists  = true;
        CHECK(H5Mexists(map, key_type, value_only ? missing.stored_key : missing.memory_key, &exists,
                        H5P_DEFAULT) >= 0 &&
              !exists);
    }
    CHECK(H5Mclose(map) >= 0 && H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0);
    close_types(t);
    free(keys);
    free(saved);
    free(expected);
    free(out);
}

int
main(int argc, char **argv)
{
    size_t entries;
    CHECK(argc == 5 || argc == 8);
    entries = strtoul(argv[3], NULL, 10);
    CHECK(entries >= 1 && entries <= 1000000);
    if (argc == 5 && !strcmp(argv[1], "build"))
        build_map(argv[2], entries, argv[4]);
    else if (argc == 8 && !strcmp(argv[1], "lookup")) {
        size_t lookups = strtoul(argv[6], NULL, 10);
        int    passes  = atoi(argv[7]);
        CHECK(lookups >= 1 && lookups <= 1000000 && passes >= 1 && passes <= 10);
        lookup(argv[2], entries, argv[4], argv[5], lookups, passes);
    }
    else
        CHECK(0);
    CHECK(H5close() >= 0);
    return 0;
}
