/*
 * Lookup-only profiling harness for the native HDF5 map prototype. Not part of
 * the HDF5 build. See docs/native-map-bench/profile-report.md for commands.
 *
 *   map_lookup_profile build  FILE ENTRIES [VALUE_BYTES]
 *   map_lookup_profile lookup FILE ENTRIES NLOOK PASSES OP PATTERN MDC_MB [VALUE_BYTES]
 *
 * "build" writes a map and exits, so a profiler attached to "lookup" never sees
 * insert or close work. "lookup" reopens the file read-only and runs PASSES
 * timed passes of NLOOK operations on one open map handle. Only the H5M call is
 * inside the timed loop: keys are generated beforehand and every saved result is
 * compared after the loop. Cache statistics are read before verification, and
 * no verification lookups run between passes. OP is get | exists. PATTERN is
 * random | same (the same key every time, which removes tree depth and
 * cache-miss effects).
 * MDC_MB > 0 replaces the default metadata cache with a fixed cache of that
 * size; 0 keeps the library default.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hdf5.h"

static size_t val_len = 64;

/* Present only in the instrumented library copy described in the report; the
 * weak reference is NULL against an unmodified library. The counters are
 * zeroed before every pass, so the exit-time dump covers the last pass only. */
extern uint64_t h5m_prof_t[16] __attribute__((weak));
extern uint64_t h5m_prof_n __attribute__((weak));

static double
now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint64_t
mix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static void
make_val(uint64_t key, unsigned char *v)
{
    uint64_t s = key;
    for (size_t i = 0; i < val_len; i++) {
        if (i % 8 == 0)
            s = mix(s);
        v[i] = (unsigned char)(s >> (8 * (i % 8)));
    }
}

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED %s line %d\n", #c, __LINE__);                                            \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)

static hid_t
make_fapl(int mdc_mb)
{
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(fapl >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    if (mdc_mb > 0) {
        H5AC_cache_config_t cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.version = H5AC__CURR_CACHE_CONFIG_VERSION;
        CHECK(H5Pget_mdc_config(fapl, &cfg) >= 0);
        cfg.set_initial_size = 1;
        cfg.initial_size     = (size_t)mdc_mb * 1024 * 1024;
        cfg.min_size         = cfg.initial_size;
        cfg.max_size         = cfg.initial_size;
        cfg.incr_mode        = H5C_incr__off;
        cfg.flash_incr_mode  = H5C_flash_incr__off;
        cfg.decr_mode        = H5C_decr__off;
        CHECK(H5Pset_mdc_config(fapl, &cfg) >= 0);
    }
    return fapl;
}

static int
do_build(const char *path, size_t n)
{
    unsigned char *val  = malloc(val_len);
    hid_t          fapl = make_fapl(0), kt = H5T_STD_B64LE, vt = H5Tcopy(H5T_C_S1);
    CHECK(H5Tset_size(vt, val_len) >= 0 && H5Tset_strpad(vt, H5T_STR_NULLPAD) >= 0);
    double t0 = now();
    hid_t  f  = H5Fcreate(path, H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
    hid_t  m  = H5Mcreate(f, "m", kt, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(f >= 0 && m >= 0);
    for (size_t i = 0; i < n; i++) {
        uint64_t k = mix(i);
        make_val(k, val);
        CHECK(H5Mput(m, kt, &k, vt, val, H5P_DEFAULT) >= 0);
    }
    CHECK(H5Mclose(m) >= 0 && H5Fclose(f) >= 0);
    printf("built %s entries=%zu in %.3f s\n", path, n, now() - t0);
    H5Tclose(vt);
    H5Pclose(fapl);
    free(val);
    return 0;
}

static int
do_lookup(const char *path, size_t n, size_t nlook, int passes, const char *op, const char *pattern,
          int mdc_mb)
{
    int            is_get = strcmp(op, "get") == 0;
    int            same   = strcmp(pattern, "same") == 0;
    unsigned char *exp = NULL, *got = NULL;
    hbool_t       *exs  = NULL;
    uint64_t      *keys = malloc(nlook * sizeof *keys);
    hid_t          fapl = make_fapl(mdc_mb), kt = H5T_STD_B64LE, vt = H5Tcopy(H5T_C_S1);
    CHECK(H5Tset_size(vt, val_len) >= 0 && H5Tset_strpad(vt, H5T_STR_NULLPAD) >= 0);
    CHECK(is_get || strcmp(op, "exists") == 0);
    CHECK(same || strcmp(pattern, "random") == 0);
    CHECK(keys != NULL);
    if (is_get) {
        exp = malloc(val_len);
        got = malloc(nlook * val_len);
        CHECK(exp != NULL && got != NULL);
    }
    else {
        exs = malloc(nlook * sizeof *exs);
        CHECK(exs != NULL);
    }

    /* same key sequence as map_gdbm_bench.c */
    for (size_t i = 0; i < nlook; i++)
        keys[i] = same ? mix(mix(77) % n) : mix(mix(i + 77) % n);

    double t0 = now();
    hid_t  f  = H5Fopen(path, H5F_ACC_RDONLY, fapl);
    hid_t  m  = H5Mopen(f, "m", H5P_DEFAULT);
    CHECK(f >= 0 && m >= 0);
    printf("open file+map: %.1f us\n", (now() - t0) * 1e6);

    for (int p = 0; p < passes; p++) {
        CHECK(H5Freset_mdc_hit_rate_stats(f) >= 0);
        if (h5m_prof_t) {
            memset(h5m_prof_t, 0, 16 * sizeof(uint64_t));
            h5m_prof_n = 0;
        }
        t0 = now();
        if (is_get)
            for (size_t i = 0; i < nlook; i++)
                CHECK(H5Mget(m, kt, &keys[i], vt, got + i * val_len, H5P_DEFAULT) >= 0);
        else
            for (size_t i = 0; i < nlook; i++)
                CHECK(H5Mexists(m, kt, &keys[i], &exs[i], H5P_DEFAULT) >= 0);
        double dt = now() - t0;
        double hit;
        size_t mx, minclean, cur;
        int    nent;
        CHECK(H5Fget_mdc_hit_rate(f, &hit) >= 0);
        CHECK(H5Fget_mdc_size(f, &mx, &minclean, &cur, &nent) >= 0);
        if (is_get) {
            for (size_t i = 0; i < nlook; i++) {
                make_val(keys[i], exp);
                CHECK(memcmp(exp, got + i * val_len, val_len) == 0);
            }
        }
        else {
            for (size_t i = 0; i < nlook; i++)
                CHECK(exs[i]);
        }
        printf("op=%s pattern=%s pass=%d lookups=%zu total=%.4f s per_op=%.3f us mdc_hit_rate=%.4f "
               "mdc_max=%zu mdc_cur=%zu mdc_entries=%d verified=yes\n",
               op, pattern, p + 1, nlook, dt, dt * 1e6 / (double)nlook, hit, mx, cur, nent);
    }

    /* absent key must be reported absent (outside timing) */
    {
        uint64_t absent = mix(n + 123456789ULL);
        hbool_t  ex     = 1;
        CHECK(H5Mexists(m, kt, &absent, &ex, H5P_DEFAULT) >= 0 && !ex);
    }
    CHECK(H5Mclose(m) >= 0 && H5Fclose(f) >= 0);
    H5Tclose(vt);
    H5Pclose(fapl);
    free(exp);
    free(got);
    free(exs);
    free(keys);
    return 0;
}

int
main(int argc, char **argv)
{
    if (argc >= 4 && strcmp(argv[1], "build") == 0) {
        if (argc > 4)
            val_len = strtoul(argv[4], NULL, 10);
        return do_build(argv[2], strtoul(argv[3], NULL, 10));
    }
    if (argc >= 9 && strcmp(argv[1], "lookup") == 0) {
        if (argc > 9)
            val_len = strtoul(argv[9], NULL, 10);
        size_t n = strtoul(argv[3], NULL, 10), nl = strtoul(argv[4], NULL, 10);
        int    passes = atoi(argv[5]);
        if (n == 0 || n > 1000000 || nl == 0 || nl > 1000000 || passes < 1 || passes > 20 || val_len == 0 ||
            val_len > 4096) {
            fprintf(stderr, "bounds\n");
            return 1;
        }
        return do_lookup(argv[2], n, nl, passes, argv[6], argv[7], atoi(argv[8]));
    }
    fprintf(stderr,
            "usage: %s build FILE ENTRIES [VALUE_BYTES]\n"
            "       %s lookup FILE ENTRIES NLOOK PASSES get|exists random|same MDC_MB [VALUE_BYTES]\n",
            argv[0], argv[0]);
    return 1;
}
