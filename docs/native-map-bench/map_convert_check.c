/*
 * Focused public-API checks for the H5M__convert no-op experiment.
 * Run in a disposable external build directory against both library variants.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hdf5.h"

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #c);                                           \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)

static unsigned custom_calls;
static unsigned forbidden_calls;
static double   custom_value = 123.25;

static herr_t
custom_convert(hid_t src, hid_t dst, H5T_cdata_t *data, size_t count, size_t stride, size_t bkg_stride,
               void *buffer, void *background, hid_t dxpl)
{
    (void)bkg_stride;
    (void)background;
    (void)dxpl;
    if (data->command == H5T_CONV_INIT) {
        if (H5Tequal(src, H5T_IEEE_F32LE) <= 0 || H5Tequal(dst, H5T_NATIVE_DOUBLE) <= 0)
            return -1;
        data->need_bkg = H5T_BKG_NO;
    }
    else if (data->command == H5T_CONV_CONV) {
        if (count != 1 || stride != 0)
            return -1;
        memcpy(buffer, &custom_value, sizeof(custom_value));
        custom_calls++;
    }
    else if (data->command != H5T_CONV_FREE)
        return -1;
    return 0;
}

static herr_t
forbidden_convert(hid_t src, hid_t dst, H5T_cdata_t *data, size_t count, size_t stride, size_t bkg_stride,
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
        forbidden_calls++;
        return -1;
    }
    return 0;
}

typedef struct {
    const unsigned char *keys;
    size_t               size;
    unsigned             seen[4];
    unsigned             visits;
} iteration_t;

static herr_t
visit_key(hid_t map, const void *key, void *data)
{
    iteration_t *state = data;
    (void)map;
    for (unsigned i = 0; i < 4; i++)
        if (!memcmp(key, state->keys + i * state->size, state->size)) {
            state->seen[i]++;
            state->visits++;
            return 0;
        }
    return -1;
}

static void
raw_roundtrip(hid_t file, const char *name, hid_t type, const unsigned char *keys, size_t size)
{
    unsigned char in[18], out[18], saved[18];
    hid_t         copied = H5Tcopy(type),
          map            = H5Mcreate(file, name, type, type, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    hsize_t count, index = 0;
    CHECK(size <= 16 && copied >= 0 && map >= 0 && copied != type && H5Tequal(copied, type) > 0);
    for (unsigned i = 0; i < 4; i++) {
        memset(in, 0xa5, sizeof(in));
        memcpy(in + 1, keys + i * size, size);
        memcpy(saved, in, sizeof(in));
        CHECK(H5Mput(map, copied, in + 1, copied, in + 1, H5P_DEFAULT) >= 0);
        CHECK(!memcmp(in, saved, sizeof(in)));
    }
    CHECK(H5Mget_count(map, &count, H5P_DEFAULT) >= 0 && count == 4);
    CHECK(H5Mclose(map) >= 0 && (map = H5Mopen(file, name, H5P_DEFAULT)) >= 0);
    for (unsigned i = 0; i < 4; i++) {
        bool exists = false;
        memset(out, 0x5a, sizeof(out));
        CHECK(H5Mexists(map, copied, keys + i * size, &exists, H5P_DEFAULT) >= 0 && exists);
        CHECK(H5Mget(map, copied, keys + i * size, copied, out + 1, H5P_DEFAULT) >= 0);
        CHECK(!memcmp(out + 1, keys + i * size, size));
        CHECK(out[0] == 0x5a && out[size + 1] == 0x5a);
    }
    iteration_t state = {keys, size, {0, 0, 0, 0}, 0};
    CHECK(H5Miterate(map, &index, copied, visit_key, &state, H5P_DEFAULT) >= 0);
    CHECK(index == 4 && state.visits == 4);
    for (unsigned i = 0; i < 4; i++)
        CHECK(state.seen[i] == 1);
    CHECK(H5Mdelete(map, copied, keys + size, H5P_DEFAULT) >= 0);
    CHECK(H5Mget_count(map, &count, H5P_DEFAULT) >= 0 && count == 3);
    CHECK(H5Mclose(map) >= 0 && H5Tclose(copied) >= 0);
    printf("PASS exact bytes, copied types, unaligned buffers and iteration: %s\n", name);
}

static hid_t
string_type(size_t size, H5T_str_t padding, H5T_cset_t charset)
{
    hid_t type = H5Tcopy(H5T_C_S1);
    CHECK(type >= 0 && H5Tset_size(type, size) >= 0 && H5Tset_strpad(type, padding) >= 0 &&
          H5Tset_cset(type, charset) >= 0);
    return type;
}

static void
converted_values(hid_t file, const char *name, hid_t source, hid_t stored, hid_t dest, const void *input)
{
    unsigned char got[64], expected[64], background[64] = {0}, saved[64];
    size_t        source_size = H5Tget_size(source), stored_size = H5Tget_size(stored),
           dest_size = H5Tget_size(dest);
    uint32_t key     = 7;
    hid_t    map     = H5Mcreate(file, name, H5T_STD_U32LE, stored, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(map >= 0 && source_size <= 64 && stored_size <= 64 && dest_size <= 64);
    memset(expected, 0, sizeof(expected));
    memcpy(expected, input, source_size);
    memcpy(saved, input, source_size);
    CHECK(H5Tconvert(source, stored, 1, expected, background, H5P_DEFAULT) >= 0);
    CHECK(H5Mput(map, H5T_NATIVE_UINT32, &key, source, input, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(input, saved, source_size));
    memset(got, 0x5a, sizeof(got));
    CHECK(H5Mget(map, H5T_NATIVE_UINT32, &key, stored, got, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(got, expected, stored_size));
    CHECK(H5Tconvert(stored, dest, 1, expected, background, H5P_DEFAULT) >= 0);
    CHECK(H5Mget(map, H5T_NATIVE_UINT32, &key, dest, got, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(got, expected, dest_size));
    CHECK(H5Mclose(map) >= 0);
    printf("PASS nonidentical type conversion against H5Tconvert: %s\n", name);
}

static void
registered_conversions(hid_t file)
{
    float    in  = 2.0f;
    double   got = 0;
    uint32_t key = 1;
    hid_t    map;
    CHECK(sizeof(float) == 4 && H5Tequal(H5T_NATIVE_FLOAT, H5T_IEEE_F32LE) > 0);
    CHECK(H5Tregister(H5T_PERS_HARD, "equal-hard", H5T_NATIVE_DOUBLE, H5T_NATIVE_DOUBLE, forbidden_convert) >=
          0);
    CHECK(H5Tregister(H5T_PERS_SOFT, "equal-soft", H5T_NATIVE_DOUBLE, H5T_NATIVE_DOUBLE, forbidden_convert) >=
          0);
    map = H5Mcreate(file, "registered", H5T_STD_U32LE, H5T_NATIVE_DOUBLE, H5P_DEFAULT, H5P_DEFAULT,
                    H5P_DEFAULT);
    CHECK(map >= 0);
    double exact = -0.0;
    CHECK(H5Mput(map, H5T_NATIVE_UINT32, &key, H5T_NATIVE_DOUBLE, &exact, H5P_DEFAULT) >= 0);
    CHECK(H5Mget(map, H5T_NATIVE_UINT32, &key, H5T_NATIVE_DOUBLE, &got, H5P_DEFAULT) >= 0 &&
          !memcmp(&got, &exact, sizeof(exact)) && forbidden_calls == 0);
    CHECK(H5Tunregister(H5T_PERS_SOFT, "equal-soft", H5T_NATIVE_DOUBLE, H5T_NATIVE_DOUBLE,
                        forbidden_convert) >= 0);
    CHECK(H5Tregister(H5T_PERS_HARD, "unequal-hard", H5T_IEEE_F32LE, H5T_NATIVE_DOUBLE, custom_convert) >= 0);
    for (unsigned i = 0; i < 2; i++) {
        custom_value = i ? -91.5 : 123.25;
        CHECK(H5Mput(map, H5T_NATIVE_UINT32, &key, H5T_IEEE_F32LE, &in, H5P_DEFAULT) >= 0);
        CHECK(H5Mget(map, H5T_NATIVE_UINT32, &key, H5T_NATIVE_DOUBLE, &got, H5P_DEFAULT) >= 0 &&
              got == custom_value && custom_calls == i + 1 && in == 2.0f);
    }
    CHECK(H5Tunregister(H5T_PERS_HARD, "unequal-hard", H5T_IEEE_F32LE, H5T_NATIVE_DOUBLE, custom_convert) >=
          0);
    CHECK(H5Mput(map, H5T_NATIVE_UINT32, &key, H5T_IEEE_F32LE, &in, H5P_DEFAULT) >= 0);
    CHECK(H5Mget(map, H5T_NATIVE_UINT32, &key, H5T_NATIVE_DOUBLE, &got, H5P_DEFAULT) >= 0 && got == 2.0 &&
          custom_calls == 2 && forbidden_calls == 0);
    CHECK(H5Tunregister(H5T_PERS_HARD, "equal-hard", H5T_NATIVE_DOUBLE, H5T_NATIVE_DOUBLE,
                        forbidden_convert) >= 0);
    CHECK(H5Mclose(map) >= 0);
    printf("PASS registered conversions: equal hard/soft callbacks ignored as before; unequal callback "
           "invoked\n");
}

static void
rejections(hid_t file)
{
    hid_t    padded = H5Tcopy(H5T_STD_U32LE), variable = H5Tcopy(H5T_C_S1), map, result;
    herr_t   status;
    uint32_t key = 1, value = 9;
    bool     exists = false;
    CHECK(padded >= 0 && variable >= 0 && H5Tset_precision(padded, 24) >= 0 &&
          H5Tset_size(variable, H5T_VARIABLE) >= 0);
    H5E_BEGIN_TRY
    {
        result = H5Mcreate(file, "bad", padded, padded, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(result < 0);
    H5E_BEGIN_TRY
    {
        result = H5Mcreate(file, "bad", variable, variable, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(result < 0);
    map = H5Mcreate(file, "reject", H5T_STD_U32LE, H5T_STD_U32LE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(map >= 0 && H5Mput(map, H5T_NATIVE_UINT32, &key, H5T_NATIVE_UINT32, &value, H5P_DEFAULT) >= 0);
    H5E_BEGIN_TRY
    {
        status = H5Mexists(map, padded, &key, &exists, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    H5E_BEGIN_TRY
    {
        status = H5Mget(map, H5T_NATIVE_UINT32, &key, padded, &value, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    H5E_BEGIN_TRY
    {
        status = H5Mput(map, H5T_NATIVE_UINT32, NULL, H5T_NATIVE_UINT32, &value, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    H5E_BEGIN_TRY
    {
        status = H5Mget(map, H5T_NATIVE_UINT32, &key, H5T_NATIVE_UINT32, NULL, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    CHECK(H5Mclose(map) >= 0 && H5Tclose(padded) >= 0 && H5Tclose(variable) >= 0);
    printf("PASS invalid types and null buffers remain rejected\n");
}

int
main(void)
{
    const unsigned char integers[4][4] = {
        {0, 0, 0, 0}, {0xff, 0xff, 0xff, 0xff}, {0x80, 0, 0, 0}, {0x7f, 0xff, 0xff, 0xff}};
    const unsigned char floats[4][8]  = {{0, 0, 0, 0, 0, 0, 0, 0},
                                         {0x80, 0, 0, 0, 0, 0, 0, 0},
                                         {0x7f, 0xf8, 0, 0, 0, 0, 0, 1},
                                         {0x7f, 0xf0, 0, 0, 0, 0, 0, 2}};
    const unsigned char strings[4][8] = {{'a', 0, 'x', 0, 0, 0, 0, 0},
                                         {'a', 0, 'y', 0, 0, 0, 0, 0},
                                         {'a', ' ', ' ', ' ', ' ', ' ', ' ', ' '},
                                         {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'}};
    hid_t               fapl, file, text, long_text, spaced, committed;
    CHECK(H5open() >= 0 && (fapl = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    CHECK((file = H5Fcreate("conversion-check.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) >= 0);
    /* Soft registration probes existing paths, so run before unequal float paths are created. */
    registered_conversions(file);
    raw_roundtrip(file, "signed", H5T_STD_I32BE, &integers[0][0], 4);
    raw_roundtrip(file, "unsigned", H5T_STD_U32BE, &integers[0][0], 4);
    raw_roundtrip(file, "bits", H5T_STD_B32BE, &integers[0][0], 4);
    raw_roundtrip(file, "floating", H5T_IEEE_F64BE, &floats[0][0], 8);
    for (unsigned pad = 0; pad < 3; pad++) {
        char name[32];
        text = string_type(8, (H5T_str_t)pad, H5T_CSET_ASCII);
        snprintf(name, sizeof(name), "string%u", pad);
        raw_roundtrip(file, name, text, &strings[0][0], 8);
        CHECK(H5Tclose(text) >= 0);
    }
    text = string_type(8, H5T_STR_NULLPAD, H5T_CSET_UTF8);
    raw_roundtrip(file, "utf8", text, &strings[0][0], 8);
    CHECK(H5Tclose(text) >= 0);
    committed = H5Tcopy(H5T_IEEE_F64BE);
    CHECK(committed >= 0 &&
          H5Tcommit2(file, "named_type", committed, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT) >= 0);
    raw_roundtrip(file, "committed", committed, &floats[0][0], 8);
    CHECK(H5Tclose(committed) >= 0);
    int32_t integer  = -123;
    float   floating = 1.5f;
    converted_values(file, "endian_width", H5T_NATIVE_INT32, H5T_STD_I64BE, H5T_NATIVE_INT16, &integer);
    converted_values(file, "endian_same_width", H5T_NATIVE_INT32, H5T_STD_I32BE, H5T_STD_I32LE, &integer);
    converted_values(file, "signedness", H5T_NATIVE_INT32, H5T_STD_U32BE, H5T_NATIVE_INT64, &integer);
    converted_values(file, "float_width", H5T_NATIVE_FLOAT, H5T_IEEE_F64BE, H5T_NATIVE_FLOAT, &floating);
    text                                = string_type(8, H5T_STR_NULLTERM, H5T_CSET_ASCII);
    spaced                              = string_type(8, H5T_STR_SPACEPAD, H5T_CSET_ASCII);
    long_text                           = string_type(16, H5T_STR_NULLPAD, H5T_CSET_ASCII);
    const unsigned char string_value[8] = {'a', 'b', 0, 'x', 'x', 'x', 'x', 'x'};
    converted_values(file, "string_padding", text, spaced, text, string_value);
    converted_values(file, "string_width", text, long_text, text, string_value);
    CHECK(H5Tclose(text) >= 0 && H5Tclose(spaced) >= 0 && H5Tclose(long_text) >= 0);
    rejections(file);
    CHECK(H5Fclose(file) >= 0 && H5Pclose(fapl) >= 0 && H5close() >= 0);
    puts("All conversion experiment checks passed.");
    return 0;
}
