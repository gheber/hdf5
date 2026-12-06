/*
 * Short, bounded comparison of the native HDF5 map prototype with GDBM for
 * fixed-size byte keys and values. Not part of the HDF5 build. See
 * docs/native-map-prototype.md ("Benchmark: native map and GDBM") for build and
 * run commands.
 *
 * GDBM's header is not installed on every host, so the few entry points that
 * are used are declared below from the documented GDBM 1.x C interface. The
 * run-time self check (every fetched value is compared) would expose a wrong
 * declaration.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#include "hdf5.h"

typedef struct {
    char *dptr;
    int   dsize;
} datum;
typedef void *GDBM_FILE;
#define GDBM_READER  0
#define GDBM_NEWDB   3
#define GDBM_REPLACE 1
GDBM_FILE          gdbm_open(const char *, int, int, int, void (*)(const char *));
int                gdbm_close(GDBM_FILE);
int                gdbm_store(GDBM_FILE, datum, datum, int);
datum              gdbm_fetch(GDBM_FILE, datum);
datum              gdbm_firstkey(GDBM_FILE);
datum              gdbm_nextkey(GDBM_FILE, datum);
extern const char *gdbm_version;

#define KEY_LEN 8

static size_t val_len = 64;

static double
now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* splitmix64: deterministic, so every run and both stores see the same keys */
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

static long
file_size(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (long)st.st_size : -1;
}

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED %s line %d\n", #c, __LINE__);                                            \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)

typedef struct {
    double insert, lookup, iterate;
    long   bytes;
} result_t;

static herr_t
count_cb(hid_t m, const void *k, void *d)
{
    (void)m;
    (void)k;
    (*(size_t *)d)++;
    return 0;
}

static void
run_h5(const char *path, size_t n, size_t nlook, result_t *r)
{
    unsigned char *val = malloc(val_len), *got = malloc(val_len);
    hid_t          fapl = H5Pcreate(H5P_FILE_ACCESS);
    hid_t          kt = H5T_STD_B64LE, vt = H5Tcopy(H5T_C_S1);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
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
    r->insert = now() - t0;
    r->bytes  = file_size(path);

    /* cold-ish: reopen the file, then random lookups */
    t0 = now();
    f  = H5Fopen(path, H5F_ACC_RDONLY, fapl);
    m  = H5Mopen(f, "m", H5P_DEFAULT);
    CHECK(f >= 0 && m >= 0);
    for (size_t i = 0; i < nlook; i++) {
        uint64_t k = mix(mix(i + 77) % n);
        make_val(k, val);
        CHECK(H5Mget(m, kt, &k, vt, got, H5P_DEFAULT) >= 0);
        CHECK(memcmp(val, got, val_len) == 0);
    }
    r->lookup = now() - t0;

    t0          = now();
    hsize_t idx = 0;
    size_t  cnt = 0;
    CHECK(H5Miterate(m, &idx, kt, count_cb, &cnt, H5P_DEFAULT) >= 0);
    r->iterate = now() - t0;
    CHECK(cnt == n);
    CHECK(H5Mclose(m) >= 0 && H5Fclose(f) >= 0);
    H5Tclose(vt);
    H5Pclose(fapl);
    free(val);
    free(got);
}

static void
run_gdbm(const char *path, size_t n, size_t nlook, result_t *r)
{
    unsigned char *val = malloc(val_len);
    double         t0  = now();
    GDBM_FILE      db  = gdbm_open(path, 0, GDBM_NEWDB, 0600, NULL);
    CHECK(db);
    for (size_t i = 0; i < n; i++) {
        uint64_t k = mix(i);
        make_val(k, val);
        datum dk = {(char *)&k, KEY_LEN}, dv = {(char *)val, (int)val_len};
        CHECK(gdbm_store(db, dk, dv, GDBM_REPLACE) == 0);
    }
    CHECK(gdbm_close(db) == 0);
    r->insert = now() - t0;
    r->bytes  = file_size(path);

    t0 = now();
    db = gdbm_open(path, 0, GDBM_READER, 0600, NULL);
    CHECK(db);
    for (size_t i = 0; i < nlook; i++) {
        uint64_t k = mix(mix(i + 77) % n);
        make_val(k, val);
        datum dk = {(char *)&k, KEY_LEN};
        datum dv = gdbm_fetch(db, dk);
        CHECK(dv.dptr && (size_t)dv.dsize == val_len && memcmp(dv.dptr, val, val_len) == 0);
        free(dv.dptr);
    }
    r->lookup = now() - t0;

    t0         = now();
    size_t cnt = 0;
    datum  k   = gdbm_firstkey(db);
    while (k.dptr) {
        datum nk = gdbm_nextkey(db, k);
        free(k.dptr);
        k = nk;
        cnt++;
    }
    r->iterate = now() - t0;
    CHECK(cnt == n);
    CHECK(gdbm_close(db) == 0);
    free(val);
}

static int
cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double
median(double *v, int n)
{
    qsort(v, (size_t)n, sizeof(double), cmp_d);
    return v[n / 2];
}

int
main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s dir entries lookups repeats [value_bytes]\n", argv[0]);
        return 1;
    }
    const char *dir   = argv[1];
    size_t      n     = strtoul(argv[2], NULL, 10);
    size_t      nlook = strtoul(argv[3], NULL, 10);
    int         reps  = atoi(argv[4]);
    if (argc > 5)
        val_len = strtoul(argv[5], NULL, 10);
    if (n == 0 || n > 1000000 || reps < 1 || reps > 9 || val_len == 0 || val_len > 4096) {
        fprintf(stderr, "bounds: 1<=entries<=1e6, 1<=repeats<=9, 1<=value<=4096\n");
        return 1;
    }

    char hp[1024], gp[1024];
    snprintf(hp, sizeof hp, "%s/bench.h5", dir);
    snprintf(gp, sizeof gp, "%s/bench.gdbm", dir);

    double h[3][9], g[3][9];
    long   hb = 0, gb = 0;
    for (int i = 0; i < reps; i++) {
        result_t a, b;
        run_h5(hp, n, nlook, &a);
        run_gdbm(gp, n, nlook, &b);
        h[0][i] = a.insert;
        h[1][i] = a.lookup;
        h[2][i] = a.iterate;
        g[0][i] = b.insert;
        g[1][i] = b.lookup;
        g[2][i] = b.iterate;
        hb      = a.bytes;
        gb      = b.bytes;
    }
    printf("entries=%zu lookups=%zu key_bytes=%d value_bytes=%zu repeats=%d gdbm=%s\n", n, nlook, KEY_LEN,
           val_len, reps, gdbm_version);
    printf("%-8s %12s %12s %12s %14s %10s\n", "store", "insert_s", "lookup_s", "iterate_s", "us/lookup",
           "file_B");
    printf("%-8s %12.4f %12.4f %12.4f %14.2f %10ld\n", "h5map", median(h[0], reps), median(h[1], reps),
           median(h[2], reps), median(h[1], reps) * 1e6 / (double)(nlook ? nlook : 1), hb);
    printf("%-8s %12.4f %12.4f %12.4f %14.2f %10ld\n", "gdbm", median(g[0], reps), median(g[1], reps),
           median(g[2], reps), median(g[1], reps) * 1e6 / (double)(nlook ? nlook : 1), gb);
    return 0;
}
