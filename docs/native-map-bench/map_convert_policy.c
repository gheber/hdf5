/*
 * Private policy probes for the isolated single-path H5M conversion experiment.
 * Forced flags on otherwise admitted atomic types are synthetic: normal map
 * admission rejects the composite types that ordinarily need forced conversion.
 * The private predicate is an oracle for policy, not identifier equality.
 */
#define H5T_FRIEND
#include "H5private.h"
#include "H5CXprivate.h"
#include "H5Iprivate.h"
#include "H5Tpkg.h"
#include "hdf5.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #c);                                           \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)

static unsigned soft_calls, hard_calls;

static herr_t
soft_convert(hid_t src, hid_t dst, H5T_cdata_t *data, size_t count, size_t stride, size_t bkg_stride,
             void *buffer, void *background, hid_t dxpl)
{
    unsigned char *bytes = buffer;
    (void)bkg_stride;
    (void)background;
    (void)dxpl;
    if (data->command == H5T_CONV_INIT) {
        if (H5Tequal(src, H5T_STD_I32LE) <= 0 || H5Tequal(dst, H5T_STD_I32LE) <= 0)
            return -1;
        data->need_bkg = H5T_BKG_NO;
    }
    else if (data->command == H5T_CONV_CONV) {
        if (count != 1 || stride != 0 || !bytes || bytes[0] >= 254)
            return -1;
        bytes[0]++;
        soft_calls++;
    }
    return 0;
}

static herr_t
hard_convert(hid_t src, hid_t dst, H5T_cdata_t *data, size_t count, size_t stride, size_t bkg_stride,
             void *buffer, void *background, hid_t dxpl)
{
    (void)count;
    (void)stride;
    (void)bkg_stride;
    (void)buffer;
    (void)background;
    (void)dxpl;
    if (data->command == H5T_CONV_INIT) {
        if (H5Tequal(src, dst) <= 0)
            return -1;
        data->need_bkg = H5T_BKG_NO;
    }
    else if (data->command == H5T_CONV_CONV) {
        hard_calls++;
        return -1;
    }
    return 0;
}

static void
check_policy(hid_t src_id, hid_t dst_id, bool expected)
{
    H5CX_node_t ctx = {{0}, NULL};
    H5T_t      *src = H5I_object_verify(src_id, H5I_DATATYPE);
    H5T_t      *dst = H5I_object_verify(dst_id, H5I_DATATYPE);
    H5T_path_t *path;
    CHECK(src && dst && H5CX_push(&ctx) >= 0);
    CHECK(H5T_noop_conv(src, dst) == expected);
    CHECK((path = H5T_path_find(src, dst)) != NULL);
    CHECK(H5T_path_noop(path) == expected);
    CHECK(H5CX_pop(false) >= 0);
}

int
main(void)
{
    const unsigned char key[4] = {1, 0, 0, 0}, value[4] = {41, 0, 0, 0};
    unsigned char       input[6], saved[6], got[10];
    hid_t               fapl, file, map, forced, text;
    H5T_t              *type;
    herr_t              status;
    hsize_t             count;

    CHECK(H5open() >= 0 && (fapl = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    CHECK((file = H5Fcreate("single-path-policy.h5", H5F_ACC_EXCL, H5P_DEFAULT, fapl)) >= 0);
    CHECK((map = H5Mcreate(file, "m", H5T_STD_U32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >=
          0);
    CHECK((forced = H5Tcopy(H5T_STD_I32LE)) >= 0);
    CHECK((type = H5I_object_verify(forced, H5I_DATATYPE)) != NULL);
    type->shared->force_conv = true;
    CHECK(H5Tequal(forced, H5T_STD_I32LE) > 0);
    CHECK(H5Tregister(H5T_PERS_SOFT, "map-forced-soft", forced, H5T_STD_I32LE, soft_convert) >= 0);
    memset(input, 0xa5, sizeof(input));
    memcpy(input + 1, value, sizeof(value));
    memcpy(saved, input, sizeof(input));

    /* The first forced map operation must create/select the soft path and run it. */
    CHECK(H5Mput(map, H5T_STD_U32LE, key, forced, input + 1, H5P_DEFAULT) >= 0);
    CHECK(soft_calls == 1 && !memcmp(input, saved, sizeof(input)));
    memset(got, 0x5a, sizeof(got));
    CHECK(H5Mget(map, H5T_STD_U32LE, key, H5T_STD_I32LE, got + 1, H5P_DEFAULT) >= 0);
    CHECK(got[1] == 42 && got[2] == 0 && got[3] == 0 && got[4] == 0);
    CHECK(got[0] == 0x5a && got[5] == 0x5a && soft_calls == 1);
    memset(got, 0x5a, sizeof(got));
    CHECK(H5Mget(map, H5T_STD_U32LE, key, forced, got + 1, H5P_DEFAULT) >= 0);
    CHECK(got[1] == 43 && got[2] == 0 && got[3] == 0 && got[4] == 0);
    CHECK(got[0] == 0x5a && got[5] == 0x5a && soft_calls == 2);
    check_policy(forced, H5T_STD_I32LE, false);
    check_policy(H5T_STD_I32LE, forced, false);
    check_policy(H5T_STD_I32LE, H5T_STD_I32LE, true);
    CHECK(H5Tunregister(H5T_PERS_SOFT, "map-forced-soft", forced, H5T_STD_I32LE, soft_convert) >= 0);
    puts("PASS forced equal soft conversion runs on put/get; plain equal types still copy");

    /* Equal hard registrations are ignored, including forced atomic pairs.
     * Compare the selected path policy, not just the unchanged output bytes. */
    CHECK(H5Tregister(H5T_PERS_HARD, "map-forced-hard", forced, H5T_STD_I32LE, hard_convert) >= 0);
    check_policy(forced, H5T_STD_I32LE, false);
    check_policy(H5T_STD_I32LE, forced, false);
    memset(got, 0x5a, sizeof(got));
    CHECK(H5Mget(map, H5T_STD_U32LE, key, forced, got + 1, H5P_DEFAULT) >= 0);
    CHECK(got[1] == 42 && got[2] == 0 && got[3] == 0 && got[4] == 0);
    CHECK(got[0] == 0x5a && got[5] == 0x5a && hard_calls == 0 && soft_calls == 2);
    CHECK(H5Mput(map, H5T_STD_U32LE, key, forced, input + 1, H5P_DEFAULT) >= 0);
    CHECK(hard_calls == 0 && !memcmp(input, saved, sizeof(input)));
    CHECK(H5Tunregister(H5T_PERS_HARD, "map-forced-hard", forced, H5T_STD_I32LE, hard_convert) >= 0);
    puts("PASS equal hard registration ignored; no-op predicates agree for the forced pair");

    CHECK((text = H5Tcopy(H5T_C_S1)) >= 0 && H5Tset_size(text, 8) >= 0);
    memset(got, 0x5a, sizeof(got));
    H5E_BEGIN_TRY
    {
        status = H5Mget(map, H5T_STD_U32LE, key, text, got + 1, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    for (size_t i = 0; i < sizeof(got); i++)
        CHECK(got[i] == 0x5a);
    H5E_BEGIN_TRY
    {
        status = H5Mput(map, H5T_STD_U32LE, key, text, "string!", H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0 && H5Mget_count(map, &count, H5P_DEFAULT) >= 0 && count == 1);
    memset(got, 0x5a, sizeof(got));
    CHECK(H5Mget(map, H5T_STD_U32LE, key, H5T_STD_I32LE, got + 1, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(got + 1, value, 4) && got[0] == 0x5a && got[5] == 0x5a);
    puts("PASS absent conversion path fails without changing output or stored value");

    type->shared->force_conv = false;
    CHECK(H5Tclose(text) >= 0 && H5Tclose(forced) >= 0);
    CHECK(H5Mclose(map) >= 0 && H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0 && H5close() >= 0);
    puts("All single-path policy probes passed.");
    return 0;
}
