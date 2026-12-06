/*
 * Regression checks for native map conversion-path policy. Forced flags on
 * admitted atomic types are synthetic: maps reject the composite types that
 * ordinarily need forced conversion. Keep classification in the datatype layer.
 */
#include "h5test.h"

#ifdef H5_HAVE_MAP_API

#define H5T_FRIEND
#include "H5CXprivate.h"
#include "H5Iprivate.h"
#include "H5Tpkg.h"

static const char *FILENAME[] = {"native_map_policy", NULL};
static unsigned    soft_calls, hard_calls;

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c))                                                                                            \
            TEST_ERROR;                                                                                      \
    } while (0)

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

static bool
check_policy(hid_t src_id, hid_t dst_id, bool expected)
{
    H5CX_node_t ctx = {{0}, NULL};
    H5T_t      *src = H5I_object_verify(src_id, H5I_DATATYPE);
    H5T_t      *dst = H5I_object_verify(dst_id, H5I_DATATYPE);
    H5T_path_t *path;
    bool        matches;

    if (!src || !dst || H5CX_push(&ctx) < 0)
        return false;
    matches = H5T_noop_conv(src, dst) == expected;
    path    = H5T_path_find(src, dst);
    matches = matches && path && H5T_path_noop(path) == expected;
    if (H5CX_pop(false) < 0)
        return false;
    return matches;
}

int
main(void)
{
    const unsigned char key[4] = {1, 0, 0, 0}, value[4] = {41, 0, 0, 0};
    unsigned char       input[6], saved[6], got[10];
    char                filename[1024];
    hid_t               fapl = H5I_INVALID_HID, file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    hid_t               forced = H5I_INVALID_HID, text = H5I_INVALID_HID;
    H5T_t              *type = NULL;
    herr_t              status;
    hsize_t             count;
    bool                soft_on = false, hard_on = false;

    h5_test_init();
    TESTING("map forced equal soft conversion and plain equal copy");
    CHECK((fapl = h5_fileaccess()) >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    h5_fixname(FILENAME[0], fapl, filename, sizeof(filename));
    CHECK((file = H5Fcreate(filename, H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) >= 0);
    CHECK((map = H5Mcreate(file, "m", H5T_STD_U32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >=
          0);
    CHECK((forced = H5Tcopy(H5T_STD_I32LE)) >= 0);
    CHECK((type = H5I_object_verify(forced, H5I_DATATYPE)) != NULL);
    type->shared->force_conv = true;
    CHECK(H5Tequal(forced, H5T_STD_I32LE) > 0);
    CHECK(H5Tregister(H5T_PERS_SOFT, "map-forced-soft", forced, H5T_STD_I32LE, soft_convert) >= 0);
    soft_on = true;
    memset(input, 0xa5, sizeof(input));
    memcpy(input + 1, value, sizeof(value));
    memcpy(saved, input, sizeof(input));

    /* Do not warm the forced path with a private predicate before the first put. */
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
    CHECK(check_policy(forced, H5T_STD_I32LE, false));
    CHECK(check_policy(H5T_STD_I32LE, forced, false));
    CHECK(check_policy(H5T_STD_I32LE, H5T_STD_I32LE, true));
    CHECK(H5Tunregister(H5T_PERS_SOFT, "map-forced-soft", forced, H5T_STD_I32LE, soft_convert) >= 0);
    soft_on = false;
    PASSED();

    TESTING("map equal hard registration ignored with forced atomic types");
    /* Compare path policy, not just unchanged output, after equal hard registration. */
    CHECK(H5Tregister(H5T_PERS_HARD, "map-forced-hard", forced, H5T_STD_I32LE, hard_convert) >= 0);
    hard_on = true;
    CHECK(check_policy(forced, H5T_STD_I32LE, false));
    CHECK(check_policy(H5T_STD_I32LE, forced, false));
    memset(got, 0x5a, sizeof(got));
    CHECK(H5Mget(map, H5T_STD_U32LE, key, forced, got + 1, H5P_DEFAULT) >= 0);
    CHECK(got[1] == 42 && got[2] == 0 && got[3] == 0 && got[4] == 0);
    CHECK(got[0] == 0x5a && got[5] == 0x5a && hard_calls == 0 && soft_calls == 2);
    CHECK(H5Mput(map, H5T_STD_U32LE, key, forced, input + 1, H5P_DEFAULT) >= 0);
    CHECK(hard_calls == 0 && !memcmp(input, saved, sizeof(input)));
    CHECK(H5Tunregister(H5T_PERS_HARD, "map-forced-hard", forced, H5T_STD_I32LE, hard_convert) >= 0);
    hard_on = false;
    PASSED();

    TESTING("map absent conversion path preserves output and stored value");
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
    PASSED();

    type->shared->force_conv = false;
    type                     = NULL;
    CHECK(H5Tclose(text) >= 0);
    text = H5I_INVALID_HID;
    CHECK(H5Tclose(forced) >= 0);
    forced = H5I_INVALID_HID;
    CHECK(H5Mclose(map) >= 0);
    map = H5I_INVALID_HID;
    CHECK(H5Fclose(file) >= 0);
    file = H5I_INVALID_HID;
    h5_cleanup(FILENAME, fapl);
    puts("All map conversion policy tests passed.");
    return 0;

error:
    H5E_BEGIN_TRY
    {
        if (soft_on)
            H5Tunregister(H5T_PERS_SOFT, "map-forced-soft", forced, H5T_STD_I32LE, soft_convert);
        if (hard_on)
            H5Tunregister(H5T_PERS_HARD, "map-forced-hard", forced, H5T_STD_I32LE, hard_convert);
        if (type)
            type->shared->force_conv = false;
        H5Tclose(text);
        H5Tclose(forced);
        H5Mclose(map);
        H5Fclose(file);
    }
    H5E_END_TRY
    h5_cleanup(FILENAME, fapl);
    return 1;
}

#else

int
main(void)
{
    puts("Map API not enabled; skipping.");
    return 0;
}

#endif
