/* Copyright by The HDF Group. All rights reserved.
 * See the LICENSE file in the source distribution for terms of use.
 */

/* This is also a standalone client of the installed C interface. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hdf5.h"

#if defined(EXPECT_MAP_API) && EXPECT_MAP_API != defined(H5_HAVE_MAP_API)
#error Unexpected map configuration in the installed headers
#endif

/* A declaration leaked from a map-disabled header must cause a compile error. */
#ifndef H5_HAVE_MAP_API
enum { H5Pset_map_heap_block_size, H5Pget_map_heap_block_size };
#endif

#define CAP_PROPERTY "map_heap_max_direct_size"
#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);                                       \
            exit(EXIT_FAILURE);                                                                              \
        }                                                                                                    \
    } while (0)

static void *
encode(hid_t plist, size_t *len)
{
    void  *buf;
    size_t used;

    CHECK(H5Pencode2(plist, NULL, len, H5P_DEFAULT) >= 0 && *len > 0);
    CHECK((buf = malloc(*len)) != NULL);
    used = *len;
    CHECK(H5Pencode2(plist, buf, &used, H5P_DEFAULT) >= 0 && used == *len);
    return buf;
}

static void
check_plists(void)
{
    const size_t caps[] = {8192, 16384, 32768, 65536};
    hid_t        mcpl, legacy, decoded;
    size_t       length, legacy_length, got;
    void        *buffer, *legacy_buffer;
    herr_t       set_default, delete_default, replace_default;

    CHECK((mcpl = H5Pcopy(H5P_MAP_CREATE_DEFAULT)) >= 0);
    CHECK(H5Pget(mcpl, CAP_PROPERTY, &got) >= 0 && got == 65536);
    /* Omitting the cap must leave the complete pre-option representation intact. */
    CHECK(H5Pset_attr_phase_change(mcpl, 12, 7) >= 0);
    CHECK((legacy = H5Pcopy(mcpl)) >= 0 && H5Premove(legacy, CAP_PROPERTY) >= 0);
    legacy_buffer = encode(legacy, &legacy_length);
    buffer        = encode(mcpl, &length);
    CHECK(length == legacy_length && !memcmp(buffer, legacy_buffer, length));
    free(buffer);
    CHECK(H5Pclose(legacy) >= 0);

    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
#ifdef H5_HAVE_MAP_API
        CHECK(H5Pset_map_heap_block_size(mcpl, caps[i]) >= 0);
#else
        CHECK(H5Pset(mcpl, CAP_PROPERTY, &caps[i]) >= 0);
#endif
        buffer = encode(mcpl, &length);
        if (caps[i] == 65536) /* Reset after a smaller value. */
            CHECK(length == legacy_length && !memcmp(buffer, legacy_buffer, length));
        CHECK((decoded = H5Pdecode(buffer)) >= 0);
        CHECK(H5Pget(decoded, CAP_PROPERTY, &got) >= 0 && got == caps[i]);
#ifdef H5_HAVE_MAP_API
        CHECK(H5Pget_map_heap_block_size(decoded, &got) >= 0 && got == caps[i]);
#endif
        CHECK(H5Pclose(decoded) >= 0);
        free(buffer);
    }
    free(legacy_buffer);

    CHECK(H5Pset(mcpl, CAP_PROPERTY, &caps[0]) >= 0);
    H5E_BEGIN_TRY
    {
        set_default     = H5Pset(H5P_MAP_CREATE_DEFAULT, CAP_PROPERTY, &caps[0]);
        delete_default  = H5Premove(H5P_MAP_CREATE_DEFAULT, CAP_PROPERTY);
        replace_default = H5Pcopy_prop(H5P_MAP_CREATE_DEFAULT, mcpl, CAP_PROPERTY);
    }
    H5E_END_TRY
    CHECK(set_default < 0 && delete_default < 0 && replace_default < 0);
    CHECK(H5Pget(H5P_MAP_CREATE_DEFAULT, CAP_PROPERTY, &got) >= 0 && got == 65536);
#ifdef H5_HAVE_MAP_API
    H5E_BEGIN_TRY
    {
        CHECK(H5Pset_map_heap_block_size(H5P_MAP_CREATE_DEFAULT, 8192) < 0);
        CHECK(H5Pset_map_heap_block_size(H5P_FILE_ACCESS_DEFAULT, 8192) < 0);
        CHECK(H5Pget_map_heap_block_size(H5P_FILE_ACCESS_DEFAULT, &got) < 0);
        CHECK(H5Pget_map_heap_block_size(mcpl, NULL) < 0);
        CHECK(H5Pset_map_heap_block_size(mcpl, 4096) < 0);
        CHECK(H5Pset_map_heap_block_size(mcpl, 12288) < 0);
        CHECK(H5Pset_map_heap_block_size(mcpl, 131072) < 0);
    }
    H5E_END_TRY
    CHECK(H5Pget_map_heap_block_size(mcpl, &got) >= 0 && got == caps[0]);
    CHECK(H5Pget_map_heap_block_size(H5P_MAP_CREATE_DEFAULT, &got) >= 0 && got == 65536);
#endif
    CHECK(H5Pclose(mcpl) >= 0);
}

#ifdef H5_HAVE_MAP_API
static void
check_native_map(void)
{
    const char *names[] = {"named", "anonymous", "copy", "default"};
    hid_t       fapl, file, mcpl, map;
    size_t      got;

    /* Use the core driver without a backing file: this test needs no fixtures. */
    CHECK((fapl = H5Pcreate(H5P_FILE_ACCESS)) >= 0 && H5Pset_fapl_core(fapl, 65536, false) >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    CHECK((file = H5Fcreate("map_heap_cap.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) >= 0);
    CHECK((mcpl = H5Pcreate(H5P_MAP_CREATE)) >= 0 && H5Pset_map_heap_block_size(mcpl, 16384) >= 0);
    CHECK((map = H5Mcreate(file, names[0], H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, mcpl,
                           H5P_DEFAULT)) >= 0);
    CHECK(H5Mclose(map) >= 0);
    CHECK((map = H5Mcreate_anon(file, H5T_NATIVE_INT, H5T_NATIVE_INT, mcpl, H5P_DEFAULT)) >= 0);
    CHECK(H5Olink(map, file, names[1], H5P_DEFAULT, H5P_DEFAULT) >= 0 && H5Mclose(map) >= 0);
    CHECK(H5Pclose(mcpl) >= 0);
    CHECK(H5Ocopy(file, names[0], file, names[2], H5P_DEFAULT, H5P_DEFAULT) >= 0);
    CHECK((map = H5Mcreate(file, names[3], H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                           H5P_DEFAULT)) >= 0 && H5Mclose(map) >= 0);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        CHECK((map = H5Mopen(file, names[i], H5P_DEFAULT)) >= 0);
        CHECK((mcpl = H5Mget_create_plist(map)) >= 0);
        CHECK(H5Pget_map_heap_block_size(mcpl, &got) >= 0 && got == (i == 3 ? 65536 : 16384));
        CHECK(H5Pclose(mcpl) >= 0 && H5Mclose(map) >= 0);
    }
    CHECK(H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0);
}
#endif

int
main(void)
{
    check_plists();
#ifdef H5_HAVE_MAP_API
    check_native_map();
#endif
    return EXIT_SUCCESS;
}
