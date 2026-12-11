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
    ssize_t     image_size;
    void       *image;
    hsize_t     count;

    /* Use the core driver without a backing file: this test needs no fixtures. */
    CHECK((fapl = H5Pcreate(H5P_FILE_ACCESS)) >= 0 && H5Pset_fapl_core(fapl, 65536, false) >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    CHECK((file = H5Fcreate("map_heap_cap.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) >= 0);
    CHECK((mcpl = H5Pcreate(H5P_MAP_CREATE)) >= 0 && H5Pset_map_heap_block_size(mcpl, 16384) >= 0);
    CHECK((map = H5Mcreate(file, names[0], H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, mcpl, H5P_DEFAULT)) >=
          0);
    CHECK(H5Mclose(map) >= 0);
    CHECK((map = H5Mcreate_anon(file, H5T_NATIVE_INT, H5T_NATIVE_INT, mcpl, H5P_DEFAULT)) >= 0);
    CHECK(H5Olink(map, file, names[1], H5P_DEFAULT, H5P_DEFAULT) >= 0 && H5Mclose(map) >= 0);
    CHECK(H5Pclose(mcpl) >= 0);
    CHECK(H5Ocopy(file, names[0], file, names[2], H5P_DEFAULT, H5P_DEFAULT) >= 0);
    CHECK((map = H5Mcreate(file, names[3], H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                           H5P_DEFAULT)) >= 0 &&
          H5Mclose(map) >= 0);
    /* Reopen the serialized file, not just the map objects in the same file. */
    CHECK(H5Fflush(file, H5F_SCOPE_LOCAL) >= 0);
    CHECK((image_size = H5Fget_file_image(file, NULL, 0)) > 0);
    CHECK((image = malloc((size_t)image_size)) != NULL);
    CHECK(H5Fget_file_image(file, image, (size_t)image_size) == image_size);
    CHECK(H5Fclose(file) >= 0);
    CHECK(H5Pset_file_image(fapl, image, (size_t)image_size) >= 0);
    free(image);
    CHECK((file = H5Fopen("map_heap_cap.h5", H5F_ACC_RDONLY, fapl)) >= 0);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        CHECK((map = H5Mopen(file, names[i], H5P_DEFAULT)) >= 0);
        CHECK(H5Mget_count(map, &count, H5P_DEFAULT) >= 0 && count == 0);
        CHECK((mcpl = H5Mget_create_plist(map)) >= 0);
        CHECK(H5Pget_map_heap_block_size(mcpl, &got) >= 0 && got == (i == 3 ? 65536 : 16384));
        CHECK(H5Pclose(mcpl) >= 0 && H5Mclose(map) >= 0);
    }
    CHECK(H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0);
}
#endif

/* H5F_OBJ_ALL must not depend on the map configuration: binaries built against
 * either header configuration pass it to the same library. */
_Static_assert(H5F_OBJ_ALL == (H5F_OBJ_FILE | H5F_OBJ_DATASET | H5F_OBJ_GROUP | H5F_OBJ_DATATYPE |
                               H5F_OBJ_ATTR | H5F_OBJ_MAP),
               "H5F_OBJ_ALL must include H5F_OBJ_MAP in every configuration");
_Static_assert(H5F_OBJ_ALL == 0x005fu && H5F_OBJ_MAP == 0x0040u, "H5F_OBJ_ALL ABI value changed");

/* Value of H5F_OBJ_ALL before maps existed; older binaries still pass it. */
#define LEGACY_OBJ_ALL 0x001fu

static void
check_obj_queries(void)
{
    hid_t fapl, file, ids[2] = {H5I_INVALID_HID, H5I_INVALID_HID};

    CHECK((fapl = H5Pcreate(H5P_FILE_ACCESS)) >= 0 && H5Pset_fapl_core(fapl, 65536, false) >= 0);
    CHECK((file = H5Fcreate("map_heap_cap_obj.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) >= 0);

    /* Querying maps is valid, and empty, whether or not maps are enabled. */
    CHECK(H5Fget_obj_count(file, H5F_OBJ_MAP) == 0);
    CHECK(H5Fget_obj_count((hid_t)H5F_OBJ_ALL, H5F_OBJ_MAP) == 0);
    CHECK(H5Fget_obj_count(file, H5F_OBJ_ALL) == 1);

    /* The pre-map sentinel still means "all open files". */
    CHECK(H5Fget_obj_count((hid_t)LEGACY_OBJ_ALL, H5F_OBJ_FILE) == 1);
    CHECK(H5Fget_obj_count((hid_t)H5F_OBJ_ALL, H5F_OBJ_FILE) == 1);
    CHECK(H5Fget_obj_ids((hid_t)LEGACY_OBJ_ALL, H5F_OBJ_FILE, 2, ids) == 1 && ids[0] == file);
    ids[0] = H5I_INVALID_HID;
    CHECK(H5Fget_obj_ids((hid_t)H5F_OBJ_ALL, H5F_OBJ_FILE, 2, ids) == 1 && ids[0] == file);
    CHECK(H5Fget_obj_ids(file, H5F_OBJ_MAP, 2, ids) == 0);

    CHECK(H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0);
}

#ifndef H5_HAVE_MAP_API
struct error_match {
    hid_t minor;
    bool  found;
};

static herr_t
find_minor(unsigned n, const H5E_error2_t *error, void *data)
{
    struct error_match *match = data;

    (void)n;
    if (error->min_num == match->minor)
        match->found = true;
    return 0;
}

/* Without maps the native connector must refuse a well-formed optional create. */
static void
check_map_optional_disabled(void)
{
    struct error_match   match = {H5E_UNSUPPORTED, false};
    H5VL_map_args_t      payload;
    H5VL_optional_args_t args = {H5VL_MAP_CREATE, &payload};
    hid_t                fapl, file;
    void                *obj;

    CHECK((fapl = H5Pcreate(H5P_FILE_ACCESS)) >= 0 && H5Pset_fapl_core(fapl, 65536, false) >= 0);
    CHECK(H5Pset_vol(fapl, H5VL_NATIVE, NULL) >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    CHECK((file = H5Fcreate("map_heap_cap_disabled.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) >= 0);
    CHECK((obj = H5VLobject(file)) != NULL);

    payload = (H5VL_map_args_t){.create = {.loc_params  = {.obj_type = H5I_FILE, .type = H5VL_OBJECT_BY_SELF},
                                           .name        = "disabled",
                                           .lcpl_id     = H5P_LINK_CREATE_DEFAULT,
                                           .key_type_id = H5T_NATIVE_INT,
                                           .val_type_id = H5T_NATIVE_INT,
                                           .mcpl_id     = H5P_MAP_CREATE_DEFAULT,
                                           .mapl_id     = H5P_MAP_ACCESS_DEFAULT}};
    H5E_BEGIN_TRY
    {
        CHECK(H5VLoptional(obj, H5VL_NATIVE, &args, H5P_DATASET_XFER_DEFAULT, NULL) < 0);
        CHECK(H5Ewalk2(H5E_DEFAULT, H5E_WALK_DOWNWARD, find_minor, &match) >= 0 && match.found);
        CHECK(H5Eclear2(H5E_DEFAULT) >= 0);
    }
    H5E_END_TRY
    CHECK(payload.create.map == NULL);
    CHECK(H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0);
}
#endif

int
main(void)
{
    check_plists();
    check_obj_queries();
#ifndef H5_HAVE_MAP_API
    check_map_optional_disabled();
#endif
#ifdef H5_HAVE_MAP_API
    check_native_map();
#endif
    return EXIT_SUCCESS;
}
