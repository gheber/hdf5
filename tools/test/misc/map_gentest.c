/*
 * Copyright by The HDF Group.
 * All rights reserved.
 * See LICENSE in the source root for licensing information.
 */

#include "H5private.h"
#include "hdf5.h"
#include "h5tools.h"
#include "h5trav.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(call)                                                                                          \
    do {                                                                                                     \
        if ((call) < 0) {                                                                                    \
            fprintf(stderr, "map fixture: %s failed at line %d\n", #call, __LINE__);                         \
            return EXIT_FAILURE;                                                                             \
        }                                                                                                    \
    } while (0)

int
main(void)
{
    /* Invert lookup3's final mix for (a, b, c) = (0, 0, 0) and (1, 0, 0). */
    const unsigned char collision_keys[2][12] = {
        {0x05, 0x41, 0x52, 0x21, 0x05, 0x41, 0x52, 0x21, 0x05, 0x41, 0x52, 0x21},
        {0x05, 0x8b, 0x53, 0x6b, 0x05, 0x81, 0x52, 0x23, 0x86, 0x41, 0x53, 0x73}};
    const char          tail_keys[2][8]      = {{'a', 0, 'x', 0, 0, 0, 0, 0}, {'a', 0, 'y', 0, 0, 0, 0, 0}};
    const char          escaped[8]           = "a\"b\\\n";
    hid_t               fapl, file, map, space, dataset, attr, text, big_text, group;
    int                 values[2] = {42, 99};
    long long           key = 7, value = 49;
    char               *large;
    trav_info_t        *info  = NULL;
    trav_table_t       *table = NULL;
    ssize_t             index;
    int                 table_index;

    if (h5trav_type_from_h5o(H5O_TYPE_MAP) != H5TRAV_TYPE_MAP ||
        h5trav_type_from_h5o(H5O_TYPE_UNKNOWN) != H5TRAV_TYPE_UNKNOWN ||
        h5trav_type_from_h5o(H5O_TYPE_NTYPES) != H5TRAV_TYPE_UNKNOWN ||
        h5trav_type_from_h5o(H5O_TYPE_GROUP) != H5TRAV_TYPE_GROUP ||
        h5trav_type_from_h5o(H5O_TYPE_DATASET) != H5TRAV_TYPE_DATASET ||
        h5trav_type_from_h5o(H5O_TYPE_NAMED_DATATYPE) != H5TRAV_TYPE_NAMED_DATATYPE)
        return EXIT_FAILURE;

    /* H5private.h suppresses implicit initialization in predefined IDs. */
    CHECK(H5open());
    CHECK(fapl = H5Pcreate(H5P_FILE_ACCESS));
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST));
    CHECK(space = H5Screate(H5S_SCALAR));
    CHECK(file = H5Fcreate("plain.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(dataset =
              H5Dcreate2(file, "ordinary", H5T_STD_I32BE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Dwrite(dataset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values));
    CHECK(H5Dclose(dataset));
    CHECK(H5Fclose(file));

    CHECK(file = H5Fcreate("maps.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(dataset =
              H5Dcreate2(file, "ordinary", H5T_STD_I32BE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Dwrite(dataset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values));
    CHECK(H5Dclose(dataset));
    CHECK(group = H5Gcreate2(file, "nested", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(map =
              H5Mcreate(file, "empty", H5T_STD_I32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Mclose(map));
    CHECK(map = H5Mcreate(file, "squares", H5T_STD_I32BE, H5T_STD_I64BE, H5P_DEFAULT, H5P_DEFAULT,
                          H5P_DEFAULT));
    CHECK(H5Mput(map, H5T_NATIVE_LLONG, &key, H5T_NATIVE_LLONG, &value, H5P_DEFAULT));
    key   = 3;
    value = 9;
    CHECK(H5Mput(map, H5T_NATIVE_LLONG, &key, H5T_NATIVE_LLONG, &value, H5P_DEFAULT));
    CHECK(attr = H5Acreate2(map, "units", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Awrite(attr, H5T_NATIVE_INT, values));
    CHECK(H5Aclose(attr));
    CHECK(H5Mclose(map));
    CHECK(H5Lcreate_hard(file, "squares", file, "squares_alias", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_hard(file, "squares", file, "nested/squares", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_soft("/squares", file, "soft", H5P_DEFAULT, H5P_DEFAULT));

    CHECK(text = H5Tcopy(H5T_C_S1));
    CHECK(H5Tset_size(text, sizeof(collision_keys[0])));
    CHECK(map = H5Mcreate(file, "collision", text, H5T_STD_I32BE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    for (int i = 0; i < 2; i++) {
        if (H5_checksum_lookup3_64(collision_keys[i], sizeof(collision_keys[i]), 0) != 0) {
            fprintf(stderr, "map fixture: collision key %d does not hash to zero\n", i);
            return EXIT_FAILURE;
        }
        CHECK(H5Mput(map, text, collision_keys[i], H5T_NATIVE_INT, &values[i], H5P_DEFAULT));
    }
    CHECK(H5Mclose(map));
    CHECK(H5Tset_size(text, sizeof(tail_keys[0])));
    CHECK(map = H5Mcreate(file, "tails", text, H5T_STD_I32BE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    for (int i = 0; i < 2; i++)
        CHECK(H5Mput(map, text, tail_keys[i], H5T_NATIVE_INT, &values[i], H5P_DEFAULT));
    CHECK(H5Mclose(map));
    CHECK(map = H5Mcreate(file, "escaped", text, text, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Mput(map, text, escaped, text, escaped, H5P_DEFAULT));
    CHECK(H5Mclose(map));
    CHECK(H5Tclose(text));

    CHECK(map = H5Mcreate(file, "signed_zero", H5T_IEEE_F64BE, H5T_IEEE_F64BE, H5P_DEFAULT, H5P_DEFAULT,
                          H5P_DEFAULT));
    for (int i = 0; i < 2; i++) {
        double zero = i ? -0.0 : 0.0, number = i ? 2.5 : 1.25;
        CHECK(H5Mput(map, H5T_NATIVE_DOUBLE, &zero, H5T_NATIVE_DOUBLE, &number, H5P_DEFAULT));
    }
    CHECK(H5Mclose(map));

    CHECK(big_text = H5Tcopy(H5T_C_S1));
    CHECK(H5Tset_size(big_text, 65536));
    large = (char *)calloc(65536, 1);
    if (!large)
        return EXIT_FAILURE;
    memset(large, 'q', 65530);
    memcpy(large + 65530, "tail", 4);
    CHECK(map = H5Mcreate(file, "large", H5T_STD_I32LE, big_text, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Mput(map, H5T_NATIVE_INT, values, big_text, large, H5P_DEFAULT));
    CHECK(H5Mclose(map));
    free(large);
    CHECK(H5Tclose(big_text));

    trav_info_init("maps.h5", file, &info);
    CHECK(h5trav_getinfo(file, info));
    if ((index = h5trav_getindex(info, "/squares")) < 0 || info->paths[index].type != H5TRAV_TYPE_MAP)
        return EXIT_FAILURE;
    trav_info_free(info);
    trav_table_init(file, &table);
    CHECK(h5trav_gettable(file, table));
    if ((table_index = h5trav_getindext("/squares", table)) < 0 ||
        table->objs[table_index].type != H5TRAV_TYPE_MAP || table->objs[table_index].nlinks != 2)
        return EXIT_FAILURE;
    trav_table_free(table);
    CHECK(H5Fclose(file));

    CHECK(file = H5Fcreate("external.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(H5Lcreate_external("maps.h5", "/squares", file, "remote", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_external("maps.h5", "/squares_alias", file, "remote_alias", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Fclose(file));

    CHECK(file = H5Fcreate("links.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(map =
              H5Mcreate(file, "target", H5T_STD_I32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Mclose(map));
    CHECK(group = H5Gcreate2(file, "soft_group", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_soft("/target", group, "entry", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(group = H5Gcreate2(file, "ext_group", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_external("maps.h5", "/squares", group, "entry", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(group = H5Gcreate2(file, "hard_group", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(group = H5Gcreate2(file, "hard_group/deep", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_hard(file, "/target", group, "entry", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(group = H5Gcreate2(file, "soft_cycle", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_soft(".", group, "a_back", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_soft("/target", group, "z_entry", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(group = H5Gcreate2(file, "ext_cycle", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_external("cycle_links.h5", "/", group, "a_back", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_external("maps.h5", "/squares", group, "z_entry", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(group = H5Gcreate2(file, "dangling", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_soft("/absent", group, "entry", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(H5Fclose(file));

    CHECK(file = H5Fcreate("cycle_links.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(H5Lcreate_external("links.h5", "/ext_cycle", file, "remote", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Fclose(file));
    CHECK(file = H5Fcreate("group_links.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(H5Lcreate_external("links.h5", "/ext_group", file, "remote", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Fclose(file));

    /* A map whose attributes need the repack code: an object reference and a
     * committed datatype, next to a chunked dataset that global options may change. */
    {
        hid_t      dcpl, vspace, ctype, rspace;
        hsize_t    dims = 64, chunk = 8;
        int        data[64];
        hobj_ref_t ref;
        int        one = 1;

        for (int i = 0; i < 64; i++)
            data[i] = i;
        CHECK(file = H5Fcreate("refs.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
        CHECK(dcpl = H5Pcreate(H5P_DATASET_CREATE));
        CHECK(H5Pset_chunk(dcpl, 1, &chunk));
        CHECK(vspace = H5Screate_simple(1, &dims, NULL));
        CHECK(dataset = H5Dcreate2(file, "chunked", H5T_STD_I32LE, vspace, H5P_DEFAULT, dcpl, H5P_DEFAULT));
        CHECK(H5Dwrite(dataset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, data));
        CHECK(H5Dclose(dataset));
        CHECK(H5Sclose(vspace));
        CHECK(H5Pclose(dcpl));
        CHECK(ctype = H5Tcopy(H5T_STD_I32LE));
        CHECK(H5Tcommit2(file, "ctype", ctype, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(map =
                  H5Mcreate(file, "m", H5T_STD_I32BE, H5T_STD_I32BE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
        for (int i = 0; i < 2; i++)
            CHECK(H5Mput(map, H5T_NATIVE_INT, &values[i], H5T_NATIVE_INT, &values[1 - i], H5P_DEFAULT));
        CHECK(H5Rcreate(&ref, file, "/chunked", H5R_OBJECT, H5I_INVALID_HID));
        CHECK(rspace = H5Screate(H5S_SCALAR));
        CHECK(attr = H5Acreate2(map, "ref", H5T_STD_REF_OBJ, rspace, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(H5Awrite(attr, H5T_STD_REF_OBJ, &ref));
        CHECK(H5Aclose(attr));
        CHECK(attr = H5Acreate2(map, "typed", ctype, rspace, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(H5Awrite(attr, H5T_NATIVE_INT, &one));
        CHECK(H5Aclose(attr));
        CHECK(H5Sclose(rspace));
        CHECK(H5Mclose(map));
        CHECK(H5Tclose(ctype));
        CHECK(H5Fclose(file));
    }

    /* h5stat fixtures.  stat_alias.h5 holds four distinct maps (tiny, managed, huge and
     * empty pairs) with hard-link aliases; stat_noalias.h5 holds the same maps without
     * aliases, so equal map statistics show that aliases are not counted twice.
     * stat_noempty.h5 differs from stat_alias.h5 only by omitting /empty.
     * stat_tiny_1.h5 and stat_tiny_500.h5 hold one map whose pairs all fit in a heap
     * identifier, to show that tiny pairs add no heap space. */
    const char *stat_names[] = {"stat_alias.h5", "stat_noalias.h5", "stat_noempty.h5"};
    for (size_t variant = 0; variant < NELMTS(stat_names); variant++) {
        hid_t stext, ltext, ptype;
        char *managed, *huge;

        CHECK(file = H5Fcreate(stat_names[variant], H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
        CHECK(dataset =
                  H5Dcreate2(file, "ordinary", H5T_STD_I32BE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(H5Dclose(dataset));
        CHECK(ptype = H5Tcopy(H5T_STD_I32LE));
        CHECK(H5Tcommit2(file, "ctype", ptype, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(H5Tclose(ptype));
        CHECK(group = H5Gcreate2(file, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(H5Gclose(group));

        /* Tiny: 8 bytes per pair, stored in the index record itself. */
        CHECK(map = H5Mcreate(file, "tiny", H5T_STD_I32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT,
                              H5P_DEFAULT));
        for (int i = 0; i < 3; i++)
            CHECK(H5Mput(map, H5T_NATIVE_INT, &i, H5T_NATIVE_INT, &i, H5P_DEFAULT));
        CHECK(attr = H5Acreate2(map, "units", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(H5Awrite(attr, H5T_NATIVE_INT, values));
        CHECK(H5Aclose(attr));
        CHECK(H5Mclose(map));

        /* Managed: 260 bytes per pair, below the 4 KiB managed object limit. */
        CHECK(stext = H5Tcopy(H5T_C_S1));
        CHECK(H5Tset_size(stext, 256));
        managed = (char *)calloc(256, 1);
        if (!managed)
            return EXIT_FAILURE;
        CHECK(map = H5Mcreate(file, "managed", H5T_STD_I32LE, stext, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
        for (int i = 0; i < 2; i++) {
            memset(managed, 'a' + i, 255);
            CHECK(H5Mput(map, H5T_NATIVE_INT, &i, stext, managed, H5P_DEFAULT));
        }
        CHECK(H5Mclose(map));
        free(managed);
        CHECK(H5Tclose(stext));

        /* Huge: 8 KiB value, above the managed object limit. */
        CHECK(ltext = H5Tcopy(H5T_C_S1));
        CHECK(H5Tset_size(ltext, 8192));
        huge = (char *)calloc(8192, 1);
        if (!huge)
            return EXIT_FAILURE;
        memset(huge, 'h', 8191);
        CHECK(map = H5Mcreate(file, "huge", H5T_STD_I32LE, ltext, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
        CHECK(H5Mput(map, H5T_NATIVE_INT, values, ltext, huge, H5P_DEFAULT));
        CHECK(H5Mclose(map));
        free(huge);
        CHECK(H5Tclose(ltext));

        if (variant != 2) {
            CHECK(map = H5Mcreate(file, "empty", H5T_STD_I32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT,
                                  H5P_DEFAULT));
            CHECK(H5Mclose(map));
        }

        if (variant != 1) {
            CHECK(H5Lcreate_hard(file, "tiny", file, "tiny_alias", H5P_DEFAULT, H5P_DEFAULT));
            CHECK(H5Lcreate_hard(file, "managed", file, "g/managed_alias", H5P_DEFAULT, H5P_DEFAULT));
            CHECK(H5Lcreate_hard(file, "huge", file, "huge_alias", H5P_DEFAULT, H5P_DEFAULT));
            CHECK(H5Lcreate_soft("/tiny", file, "tiny_soft", H5P_DEFAULT, H5P_DEFAULT));
        }
        CHECK(H5Fclose(file));
    }
    for (int variant = 0; variant < 2; variant++) {
        int entries = variant ? 500 : 1;

        CHECK(file = H5Fcreate(variant ? "stat_tiny_500.h5" : "stat_tiny_1.h5", H5F_ACC_TRUNC, H5P_DEFAULT,
                               fapl));
        CHECK(map = H5Mcreate(file, "tiny", H5T_STD_I32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT,
                              H5P_DEFAULT));
        for (int i = 0; i < entries; i++)
            CHECK(H5Mput(map, H5T_NATIVE_INT, &i, H5T_NATIVE_INT, &i, H5P_DEFAULT));
        CHECK(H5Mclose(map));
        CHECK(H5Fclose(file));
    }

    CHECK(H5Sclose(space));
    CHECK(H5Pclose(fapl));
    CHECK(H5close());
    return EXIT_SUCCESS;
}
