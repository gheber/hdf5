/* Isolated maximum heap block option benchmark. The lookup loop and every
 * saved-result check are included from the corrected baseline harness.
 * MAP_HEAP_CAP_KIB=0 creates with the unchanged default. Positive values set
 * the experimental MCPL property explicitly. No setting is applied on open.
 * Cache epochs continue across passes unless MAP_HEAP_RESET_EACH_PASS=1.
 */
#include "map_heap_option.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static size_t reset_requests, real_resets;
static herr_t option_reset(hid_t file);
static hid_t  option_create(hid_t loc, const char *name, hid_t key, hid_t value, hid_t lcpl, hid_t mcpl,
                            hid_t mapl);
#define main                        profile_main
#define H5Mcreate                   option_create
#define H5Freset_mdc_hit_rate_stats option_reset
#include "map_lookup_profile.c"
#undef main
#undef H5Mcreate
#undef H5Freset_mdc_hit_rate_stats

static herr_t
option_reset(hid_t file)
{
    const char *each = getenv("MAP_HEAP_RESET_EACH_PASS");
    reset_requests++;
    if (reset_requests == 1 || (each && strcmp(each, "1") == 0)) {
        real_resets++;
        return H5Freset_mdc_hit_rate_stats(file);
    }
    return 0;
}

static hid_t
option_create(hid_t loc, const char *name, hid_t key, hid_t value, hid_t lcpl, hid_t mcpl, hid_t mapl)
{
    const char *text = getenv("MAP_HEAP_CAP_KIB");
    size_t      cap  = text ? (size_t)strtoul(text, NULL, 10) : 0;
    hid_t       result, explicit_mcpl;
    if (cap == 0)
        return H5Mcreate(loc, name, key, value, lcpl, mcpl, mapl);
    CHECK(mcpl == H5P_DEFAULT);
    CHECK((explicit_mcpl = H5Pcreate(H5P_MAP_CREATE)) >= 0);
    CHECK(H5Pset_map_heap_block_size(explicit_mcpl, cap * 1024) >= 0);
    result = H5Mcreate(loc, name, key, value, lcpl, explicit_mcpl, mapl);
    CHECK(H5Pclose(explicit_mcpl) >= 0);
    return result;
}

int
main(int argc, char **argv)
{
    int result = profile_main(argc, argv);
    if (result == 0 && argc >= 9 && strcmp(argv[1], "lookup") == 0) {
        CHECK(reset_requests == (size_t)atoi(argv[5]));
        printf("epoch_reset_requests=%zu real_resets=%zu\n", reset_requests, real_resets);
    }
    return result;
}
