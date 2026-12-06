/*
 * Regression checks for map_lookup_profile.c, not performance measurements.
 * Compile this file instead of the harness against the same HDF5 library.
 * Use the harness CLI; LOOKUP_CHECK_BAD_AT selects a zero-based timed result
 * to corrupt. That invocation must fail verification with exit status 2.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hdf5.h"

static size_t   check_nlook, check_passes, check_pass, check_ops;
static size_t   check_gets, check_exists, check_absent, check_compares;
static size_t   check_bad_at = SIZE_MAX;
static uint64_t check_absent_key;
static int      check_is_get, check_stats;

static herr_t check_get(hid_t map, hid_t kt, const void *key, hid_t vt, void *value, hid_t dxpl);
static herr_t check_exists_call(hid_t map, hid_t kt, const void *key, hbool_t *exists, hid_t dxpl);
static herr_t check_reset(hid_t file);
static herr_t check_hit_rate(hid_t file, double *hit);
static herr_t check_size(hid_t file, size_t *max, size_t *minclean, size_t *cur, int *nent);
static int    check_compare(const void *expected, const void *actual, size_t size);

/* Include the real harness so checks cannot drift into a second lookup loop. */
#define main                        profile_main
#define H5Mget                      check_get
#define H5Mexists                   check_exists_call
#define H5Freset_mdc_hit_rate_stats check_reset
#define H5Fget_mdc_hit_rate         check_hit_rate
#define H5Fget_mdc_size             check_size
#define memcmp                      check_compare
#include "map_lookup_profile.c"
#undef main
#undef H5Mget
#undef H5Mexists
#undef H5Freset_mdc_hit_rate_stats
#undef H5Fget_mdc_hit_rate
#undef H5Fget_mdc_size
#undef memcmp

static herr_t
check_get(hid_t map, hid_t kt, const void *key, hid_t vt, void *value, hid_t dxpl)
{
    herr_t result;

    CHECK(check_is_get && check_pass > 0 && check_stats == 0 && check_ops < check_nlook);
    check_ops++;
    result = H5Mget(map, kt, key, vt, value, dxpl);
    if (result >= 0 && check_gets == check_bad_at)
        ((unsigned char *)value)[0] ^= 1;
    check_gets++;
    return result;
}

static herr_t
check_exists_call(hid_t map, hid_t kt, const void *key, hbool_t *exists, hid_t dxpl)
{
    herr_t result;

    if (!check_is_get && check_pass > 0 && check_stats == 0) {
        CHECK(check_ops < check_nlook);
        check_ops++;
        result = H5Mexists(map, kt, key, exists, dxpl);
        if (result >= 0 && check_exists == check_bad_at)
            *exists = false;
        check_exists++;
        return result;
    }
    /* Only the final absent-key check may perform an untimed lookup. */
    CHECK(check_pass == check_passes && check_stats == 2 && check_absent == 0);
    CHECK(memcmp(key, &check_absent_key, sizeof(check_absent_key)) == 0);
    check_absent++;
    return H5Mexists(map, kt, key, exists, dxpl);
}

static herr_t
check_reset(hid_t file)
{
    if (check_pass > 0) {
        CHECK(check_stats == 2 && check_ops == check_nlook);
        CHECK(!check_is_get || check_compares == check_pass * check_nlook);
    }
    CHECK(check_pass < check_passes);
    check_pass++;
    check_ops   = 0;
    check_stats = 0;
    return H5Freset_mdc_hit_rate_stats(file);
}

static herr_t
check_hit_rate(hid_t file, double *hit)
{
    CHECK(check_pass > 0 && check_ops == check_nlook && check_stats == 0);
    check_stats = 1;
    return H5Fget_mdc_hit_rate(file, hit);
}

static herr_t
check_size(hid_t file, size_t *max, size_t *minclean, size_t *cur, int *nent)
{
    CHECK(check_stats == 1);
    check_stats = 2;
    return H5Fget_mdc_size(file, max, minclean, cur, nent);
}

static int
check_compare(const void *expected, const void *actual, size_t size)
{
    CHECK(check_is_get && check_stats == 2);
    check_compares++;
    return memcmp(expected, actual, size);
}

int
main(int argc, char **argv)
{
    const char *bad_at = getenv("LOOKUP_CHECK_BAD_AT");
    int         result;

    if (argc < 9 || strcmp(argv[1], "lookup") != 0)
        return profile_main(argc, argv);
    check_nlook      = strtoul(argv[4], NULL, 10);
    check_passes     = strtoul(argv[5], NULL, 10);
    check_is_get     = strcmp(argv[6], "get") == 0;
    check_absent_key = mix(strtoul(argv[3], NULL, 10) + 123456789ULL);
    if (bad_at) {
        char *end;
        check_bad_at = strtoul(bad_at, &end, 10);
        CHECK(*bad_at != '\0' && *end == '\0' && check_bad_at < check_nlook * check_passes);
    }
    if ((result = profile_main(argc, argv)) != 0)
        return result;
    CHECK(check_pass == check_passes && check_ops == check_nlook && check_stats == 2);
    CHECK(check_absent == 1);
    CHECK(check_gets == (check_is_get ? check_nlook * check_passes : 0));
    CHECK(check_exists == (check_is_get ? 0 : check_nlook * check_passes));
    CHECK(check_compares == (check_is_get ? check_nlook * check_passes : 0));
    CHECK(check_bad_at == SIZE_MAX);
    printf("Lookup check passed: timed_get=%zu timed_exists=%zu untimed_exists=%zu\n", check_gets,
           check_exists, check_absent);
    return 0;
}
