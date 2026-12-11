/*
 * Metadata cache growth trace for the native HDF5 map prototype. Not part of the
 * HDF5 build, and NOT a performance measurement: the cache_sample lines are
 * printed and queried from inside the timed lookup loop, so the per_op and total
 * values this run reports include that overhead and must not be compared with
 * timings from map_lookup_profile. Use it only to see how the automatic cache
 * resize policy changes size, entry count and hit rate during a lookup run.
 *
 * Compile this file instead of the harness against the same HDF5 library. It
 * includes map_lookup_profile.c, so there is a single lookup loop and the same
 * command line:
 *
 *   map_cache_trace lookup FILE ENTRIES NLOOK PASSES get|exists random|same MDC_MB [VALUE_BYTES]
 *
 * Any other command line is forwarded to the harness unchanged.
 *
 * Output added to the harness output:
 *   cache_config  - H5Pget_mdc_config of the FAPL actually given to H5Fopen,
 *                   read before the open. No setting is changed.
 *   cache_sample  - at the start of every pass (lookup=0, after the real
 *                   H5Freset_mdc_hit_rate_stats), after every 100th successful
 *                   timed call, and after the last call of the pass.
 * Samples use only H5Fget_mdc_size and H5Fget_mdc_hit_rate, which neither touch
 * the map nor reset the statistics. The cache statistics the harness reads after
 * each pass are therefore the same ones this trace samples.
 *
 * At normal exit the trace requires exactly NLOOK*PASSES timed get or exists
 * calls, one untimed absent-key exists call made after the last pass statistics
 * were read, and the expected number of samples.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hdf5.h"

static size_t   trace_nlook, trace_passes, trace_pass, trace_ops;
static size_t   trace_gets, trace_exists_n, trace_absent, trace_samples, trace_opens;
static size_t   trace_last_sample;
static uint64_t trace_absent_key;
static int      trace_is_get, trace_stats;
static hid_t    trace_file = -1;

static herr_t trace_get(hid_t map, hid_t kt, const void *key, hid_t vt, void *value, hid_t dxpl);
static herr_t trace_exists(hid_t map, hid_t kt, const void *key, hbool_t *exists, hid_t dxpl);
static herr_t trace_reset(hid_t file);
static herr_t trace_hit_rate(hid_t file, double *hit);
static herr_t trace_size(hid_t file, size_t *max, size_t *minclean, size_t *cur, int *nent);
static hid_t  trace_open(const char *path, unsigned flags, hid_t fapl);

/* Include the real harness so the trace cannot drift into a second lookup loop. */
#define main                        profile_main
#define H5Mget                      trace_get
#define H5Mexists                   trace_exists
#define H5Freset_mdc_hit_rate_stats trace_reset
#define H5Fget_mdc_hit_rate         trace_hit_rate
#define H5Fget_mdc_size             trace_size
#define H5Fopen                     trace_open
#include "map_lookup_profile.c"
#undef main
#undef H5Mget
#undef H5Mexists
#undef H5Freset_mdc_hit_rate_stats
#undef H5Fget_mdc_hit_rate
#undef H5Fget_mdc_size
#undef H5Fopen

static void
trace_sample(size_t lookup)
{
    double hit;
    size_t mx, minclean, cur;
    int    nent;

    CHECK(trace_file >= 0);
    CHECK(H5Fget_mdc_size(trace_file, &mx, &minclean, &cur, &nent) >= 0);
    CHECK(H5Fget_mdc_hit_rate(trace_file, &hit) >= 0);
    printf("cache_sample pass=%zu lookup=%zu maximum=%zu current=%zu entries=%d hit=%.6f\n", trace_pass,
           lookup, mx, cur, nent, hit);
    trace_samples++;
    trace_last_sample = lookup;
}

/* Called after each successful timed call, so ops is the count completed so far. */
static void
trace_timed_done(void)
{
    trace_ops++;
    if (trace_ops % 100 == 0 || trace_ops == trace_nlook)
        trace_sample(trace_ops);
}

static herr_t
trace_get(hid_t map, hid_t kt, const void *key, hid_t vt, void *value, hid_t dxpl)
{
    herr_t result;

    CHECK(trace_is_get && trace_pass > 0 && trace_stats == 0 && trace_ops < trace_nlook);
    result = H5Mget(map, kt, key, vt, value, dxpl);
    if (result >= 0) {
        trace_gets++;
        trace_timed_done();
    }
    return result;
}

static herr_t
trace_exists(hid_t map, hid_t kt, const void *key, hbool_t *exists, hid_t dxpl)
{
    herr_t result;

    if (!trace_is_get && trace_pass > 0 && trace_stats == 0 && trace_ops < trace_nlook) {
        result = H5Mexists(map, kt, key, exists, dxpl);
        if (result >= 0) {
            trace_exists_n++;
            trace_timed_done();
        }
        return result;
    }
    /* Only the final absent-key check may run after the last pass statistics were read. */
    CHECK(trace_pass == trace_passes && trace_ops == trace_nlook && trace_stats == 2 && trace_absent == 0);
    CHECK(memcmp(key, &trace_absent_key, sizeof(trace_absent_key)) == 0);
    trace_absent++;
    return H5Mexists(map, kt, key, exists, dxpl);
}

static herr_t
trace_reset(hid_t file)
{
    herr_t result;

    if (trace_pass > 0)
        CHECK(trace_stats == 2 && trace_ops == trace_nlook && trace_last_sample == trace_nlook);
    CHECK(trace_pass < trace_passes);
    CHECK(file == trace_file);
    result = H5Freset_mdc_hit_rate_stats(file);
    if (result < 0)
        return result;
    trace_pass++;
    trace_ops   = 0;
    trace_stats = 0;
    trace_sample(0);
    return result;
}

/* The harness reads the hit rate and then the size after each pass; track that order. */
static herr_t
trace_hit_rate(hid_t file, double *hit)
{
    CHECK(trace_pass > 0 && trace_ops == trace_nlook && trace_stats == 0);
    trace_stats = 1;
    return H5Fget_mdc_hit_rate(file, hit);
}

static herr_t
trace_size(hid_t file, size_t *max, size_t *minclean, size_t *cur, int *nent)
{
    CHECK(trace_stats == 1);
    trace_stats = 2;
    return H5Fget_mdc_size(file, max, minclean, cur, nent);
}

static hid_t
trace_open(const char *path, unsigned flags, hid_t fapl)
{
    H5AC_cache_config_t cfg;
    hid_t               file;

    CHECK(trace_opens == 0);
    memset(&cfg, 0, sizeof cfg);
    cfg.version = H5AC__CURR_CACHE_CONFIG_VERSION;
    CHECK(H5Pget_mdc_config(fapl, &cfg) >= 0);
    printf("cache_config epoch_length=%ld initial_size=%zu min_size=%zu max_size=%zu "
           "lower_hr_threshold=%.6f increment=%.6f max_increment=%zu incr_mode=%d flash_incr_mode=%d "
           "decr_mode=%d\n",
           cfg.epoch_length, cfg.initial_size, cfg.min_size, cfg.max_size, cfg.lower_hr_threshold,
           cfg.increment, cfg.max_increment, (int)cfg.incr_mode, (int)cfg.flash_incr_mode,
           (int)cfg.decr_mode);
    trace_opens++;
    file = H5Fopen(path, flags, fapl);
    if (file >= 0)
        trace_file = file;
    return file;
}

int
main(int argc, char **argv)
{
    size_t expected_samples;
    int    passes, result;

    if (argc < 9 || strcmp(argv[1], "lookup") != 0)
        return profile_main(argc, argv);
    passes           = atoi(argv[5]);
    trace_nlook      = strtoul(argv[4], NULL, 10);
    trace_passes     = passes > 0 ? (size_t)passes : 0;
    trace_is_get     = strcmp(argv[6], "get") == 0;
    trace_absent_key = mix(strtoul(argv[3], NULL, 10) + 123456789ULL);
    if ((result = profile_main(argc, argv)) != 0)
        return result;

    /* one start sample per pass, plus one per 100 calls, plus the final call when not a multiple of 100 */
    expected_samples = trace_passes * (1 + (trace_nlook + 99) / 100);
    CHECK(trace_opens == 1 && trace_file >= 0);
    CHECK(trace_pass == trace_passes && trace_ops == trace_nlook && trace_stats == 2);
    CHECK(trace_last_sample == trace_nlook);
    CHECK(trace_gets == (trace_is_get ? trace_nlook * trace_passes : 0));
    CHECK(trace_exists_n == (trace_is_get ? 0 : trace_nlook * trace_passes));
    CHECK(trace_absent == 1);
    CHECK(trace_samples == expected_samples);
    printf("Cache trace verified: timed_get=%zu timed_exists=%zu untimed_exists=%zu samples=%zu\n",
           trace_gets, trace_exists_n, trace_absent, trace_samples);
    return 0;
}
