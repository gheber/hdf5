/*
 * Control for the corrected lookup benchmark: reset metadata cache statistics
 * only before the first pass. The automatic resize epoch then spans later
 * passes. This is NOT the normal harness's per-pass hit-rate measurement.
 * Lookup loops, saved-result verification and the terminal absent check are
 * included unchanged. Compile instead of map_lookup_profile.c.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hdf5.h"

static size_t epoch_resets, epoch_skips;
static herr_t epoch_reset(hid_t file);

#define main                        profile_main
#define H5Freset_mdc_hit_rate_stats epoch_reset
#include "map_lookup_profile.c"
#undef main
#undef H5Freset_mdc_hit_rate_stats

static herr_t
epoch_reset(hid_t file)
{
    if (epoch_resets == 0) {
        epoch_resets++;
        return H5Freset_mdc_hit_rate_stats(file);
    }
    epoch_skips++;
    return 0;
}

int
main(int argc, char **argv)
{
    int result = profile_main(argc, argv);

    if (result == 0 && argc >= 9 && strcmp(argv[1], "lookup") == 0) {
        CHECK(epoch_resets == 1 && epoch_skips + 1 == (size_t)atoi(argv[5]));
        printf("Epoch control verified: real_resets=%zu skipped_resets=%zu\n", epoch_resets, epoch_skips);
    }
    return result;
}
