/*
 * Copyright by The HDF Group.
 * All rights reserved.
 * See LICENSE in the source root for licensing information.
 */
#include "hdf5.h"

#include <float.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(call)                                                                                          \
    do {                                                                                                     \
        if ((call) < 0) {                                                                                    \
            fprintf(stderr, "map comparison fixture: %s failed at line %d\n", #call, __LINE__);              \
            return -1;                                                                                       \
        }                                                                                                    \
    } while (0)

static hid_t
create_map(hid_t file, const char *name, hid_t keys, hid_t values)
{
    return H5Mcreate(file, name, keys, values, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
}

static int
int_map(hid_t file, const char *name, hid_t keys, hid_t values, int first, int n, int change)
{
    hid_t map;

    CHECK(map = create_map(file, name, keys, values));
    for (int key = first; key < first + n; key++) {
        int value = key * 10 + change;
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &value, H5P_DEFAULT));
    }
    CHECK(H5Mclose(map));
    return 0;
}

static int
raw_map(hid_t file, const char *name, hid_t type, const unsigned char *keys, int n, int reverse, int change)
{
    hid_t  map;
    size_t size = H5Tget_size(type);

    CHECK(map = create_map(file, name, type, H5T_STD_I32BE));
    for (int j = 0; j < n; j++) {
        int i     = reverse ? n - 1 - j : j;
        int value = 10 * (i + 1) + change;
        CHECK(H5Mput(map, type, keys + (size_t)i * size, H5T_NATIVE_INT, &value, H5P_DEFAULT));
    }
    CHECK(H5Mclose(map));
    return 0;
}

static int
attribute(hid_t file, const char *name, int value)
{
    hid_t map, space, attr;

    CHECK(map = H5Mopen(file, name, H5P_DEFAULT));
    CHECK(space = H5Screate(H5S_SCALAR));
    CHECK(attr = H5Acreate2(map, "units", H5T_STD_I32BE, space, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Awrite(attr, H5T_NATIVE_INT, &value));
    CHECK(H5Aclose(attr));
    CHECK(H5Sclose(space));
    CHECK(H5Mclose(map));
    return 0;
}

static int
mixed_file(hid_t fapl, const char *filename, int reverse, int change)
{
    hid_t file, map, group, space, dataset;
    int   value = 42;

    CHECK(file = H5Fcreate(filename, H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(group = H5Gcreate2(file, "nested", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Gclose(group));
    CHECK(map = create_map(file, "m", H5T_STD_I32BE, reverse ? H5T_STD_I64LE : H5T_STD_I32BE));
    for (int i = 0; i < 600; i++) {
        int key = reverse ? 599 - i : i;
        int val = key * 10 + ((key == 350) ? change : 0);
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT));
    }
    CHECK(H5Mclose(map));
    CHECK(attribute(file, "m", 5));
    CHECK(H5Lcreate_hard(file, "/m", file, "/alias", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_hard(file, "/m", file, "/nested/m", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_soft("/m", file, "/soft", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(space = H5Screate(H5S_SCALAR));
    CHECK(dataset = H5Dcreate2(file, "d", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Dwrite(dataset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, &value));
    CHECK(H5Dclose(dataset));
    CHECK(H5Sclose(space));
    CHECK(H5Fclose(file));
    return 0;
}

int
main(void)
{
    const unsigned char collision[2][8] = {{0xcc, 0x27, 0, 0, 0, 0, 0, 0}, {0xc7, 0xcf, 1, 0, 0, 0, 0, 0}};
    const unsigned char tails[2][8]     = {{'a', 0, 'x', 0, 0, 0, 0, 0}, {'a', 0, 'y', 0, 0, 0, 0, 0}};
    const unsigned char zeros[2][8]     = {{0}, {0x80, 0, 0, 0, 0, 0, 0, 0}};
    const unsigned char nans[2][8]      = {{0x7f, 0xf8, 0, 0, 0, 0, 0, 1}, {0x7f, 0xf8, 0, 0, 0, 0, 0, 2}};
    hid_t               fapl, file, map, text;
    int                 key = 1;
    double              value;
    unsigned            bits;

    CHECK(fapl = H5Pcreate(H5P_FILE_ACCESS));
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST));
    CHECK(mixed_file(fapl, "left.h5", 0, 0));
    CHECK(mixed_file(fapl, "right.h5", 1, 0));
    CHECK(mixed_file(fapl, "changed.h5", 1, 1));
    CHECK(file = H5Fcreate("external.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(H5Lcreate_external("left.h5", "/m", file, "left", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_external("right.h5", "/m", file, "right", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Lcreate_external("changed.h5", "/m", file, "changed", H5P_DEFAULT, H5P_DEFAULT));
    CHECK(H5Fclose(file));

    CHECK(file = H5Fcreate("comparison.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl));
    CHECK(int_map(file, "base", H5T_STD_I32BE, H5T_STD_I32BE, 1, 2, 0));
    CHECK(int_map(file, "changed", H5T_STD_I32BE, H5T_STD_I32BE, 1, 2, 1));
    CHECK(int_map(file, "missing", H5T_STD_I32BE, H5T_STD_I32BE, 1, 1, 0));
    CHECK(int_map(file, "disjoint", H5T_STD_I32BE, H5T_STD_I32BE, 3, 2, 0));
    CHECK(int_map(file, "empty", H5T_STD_I32BE, H5T_STD_I32BE, 1, 0, 0));
    CHECK(int_map(file, "empty2", H5T_STD_I32BE, H5T_STD_I32BE, 1, 0, 0));
    CHECK(int_map(file, "key_type", H5T_STD_I32LE, H5T_STD_I32BE, 1, 2, 0));
    CHECK(int_map(file, "value_type", H5T_STD_I32BE, H5T_IEEE_F64BE, 1, 2, 0));
    CHECK(int_map(file, "unsigned", H5T_STD_I32BE, H5T_STD_U32BE, 1, 2, 0));
    CHECK(int_map(file, "converted", H5T_STD_I32BE, H5T_STD_I64LE, 1, 2, 0));
    CHECK(int_map(file, "attr1", H5T_STD_I32BE, H5T_STD_I32BE, 1, 2, 0));
    CHECK(int_map(file, "attr2", H5T_STD_I32BE, H5T_STD_I32BE, 1, 2, 0));
    CHECK(attribute(file, "attr1", 5));
    CHECK(attribute(file, "attr2", 6));
    CHECK(text = H5Tcopy(H5T_C_S1));
    CHECK(H5Tset_size(text, 8));
    CHECK(raw_map(file, "collision", text, (const unsigned char *)collision, 2, 0, 0));
    CHECK(raw_map(file, "collision_reverse", text, (const unsigned char *)collision, 2, 1, 0));
    CHECK(raw_map(file, "collision_changed", text, (const unsigned char *)collision, 2, 1, 1));
    CHECK(raw_map(file, "tail_x", text, tails[0], 1, 0, 0));
    CHECK(raw_map(file, "tail_y", text, tails[1], 1, 0, 0));
    CHECK(raw_map(file, "zeros", H5T_IEEE_F64BE, (const unsigned char *)zeros, 2, 0, 0));
    CHECK(raw_map(file, "zeros_reverse", H5T_IEEE_F64BE, (const unsigned char *)zeros, 2, 1, 0));
    CHECK(raw_map(file, "positive_zero", H5T_IEEE_F64BE, zeros[0], 1, 0, 0));
    CHECK(raw_map(file, "negative_zero", H5T_IEEE_F64BE, zeros[1], 1, 0, 0));
    CHECK(raw_map(file, "nans", H5T_IEEE_F64BE, (const unsigned char *)nans, 2, 0, 0));
    CHECK(raw_map(file, "nans_reverse", H5T_IEEE_F64BE, (const unsigned char *)nans, 2, 1, 0));
    CHECK(raw_map(file, "nan1", H5T_IEEE_F64BE, nans[0], 1, 0, 0));
    CHECK(raw_map(file, "nan2", H5T_IEEE_F64BE, nans[1], 1, 0, 0));
    for (int i = 0; i < 2; i++) {
        const char full[2][8] = {{'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'},
                                 {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'i'}};
        CHECK(map = create_map(file, i ? "string2" : "string1", H5T_STD_I32BE, text));
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, text, full[i], H5P_DEFAULT));
        CHECK(H5Mclose(map));
        CHECK(map = create_map(file, i ? "bits2" : "bits1", H5T_STD_I32BE, H5T_STD_B32BE));
        bits = (unsigned)i + 42;
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_B32, &bits, H5P_DEFAULT));
        CHECK(H5Mclose(map));
        CHECK(map = create_map(file, i ? "float2" : "float1", H5T_STD_I32BE, H5T_IEEE_F64BE));
        value = 10.0 + (double)i * 0.25;
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_DOUBLE, &value, H5P_DEFAULT));
        CHECK(H5Mclose(map));
        CHECK(map = create_map(file, i ? "epsilon2" : "epsilon1", H5T_STD_I32BE, H5T_IEEE_F64BE));
        value = (double)i * (DBL_EPSILON / 2.0);
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_DOUBLE, &value, H5P_DEFAULT));
        CHECK(H5Mclose(map));
        CHECK(map = create_map(file, i ? "nanvalue2" : "nanvalue1", H5T_STD_I32BE, H5T_IEEE_F64BE));
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_IEEE_F64BE, nans[i], H5P_DEFAULT));
        CHECK(H5Mclose(map));
    }
    CHECK(H5Tclose(text));
    CHECK(text = H5Tcopy(H5T_C_S1));
    CHECK(H5Tset_size(text, 8));
    CHECK(map = create_map(file, "string3", H5T_STD_I32BE, text));
    CHECK(H5Mput(map, H5T_NATIVE_INT, &key, text, "zzzzzzzz", H5P_DEFAULT));
    CHECK(H5Mclose(map));
    CHECK(map = create_map(file, "string_short", H5T_STD_I32BE, text));
    CHECK(H5Mput(map, H5T_NATIVE_INT, &key, text, "ab\0\0\0\0\0\0", H5P_DEFAULT));
    CHECK(H5Mclose(map));
    CHECK(map = create_map(file, "bits3", H5T_STD_I32BE, H5T_STD_B32BE));
    bits = 0xffffffffU;
    CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_B32, &bits, H5P_DEFAULT));
    CHECK(H5Mclose(map));
    CHECK(H5Tclose(text));
    for (int i = 0; i < 2; i++) {
        unsigned value_uint = i ? 0 : UINT_MAX;

        CHECK(map = create_map(file, i ? "uint_zero" : "uint_max", H5T_STD_I32BE, H5T_NATIVE_UINT));
        CHECK(H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_UINT, &value_uint, H5P_DEFAULT));
        CHECK(H5Mclose(map));
    }
    CHECK(H5Fclose(file));
    CHECK(H5Pclose(fapl));
    CHECK(H5close());
    return EXIT_SUCCESS;
}
