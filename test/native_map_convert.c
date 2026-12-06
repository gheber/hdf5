/*
 * Regression tests for H5M value and key conversion in the native map.
 *
 * Identical memory and file datatypes must be copied byte for byte (signed
 * zero, NaN payloads, string padding and trailing bytes included), while
 * datatypes that differ must still go through the datatype conversion
 * machinery, user registered converters and the exception callback included.
 * Float samples are explicit IEEE byte strings so that the checks do not
 * depend on the native float layout or on floating point comparison.
 *
 * All files are created in the current directory and removed by h5_cleanup().
 */
#include "h5test.h"

#ifdef H5_HAVE_MAP_API

#define FILENAME_BASE "native_map_convert"

static const char *FILENAME[] = {FILENAME_BASE, NULL};

/* Every in/out buffer is filled with a guard byte and used at offset 1, so the
 * data is unaligned and an overrun on either side is detected. */
#define GUARD_CAP 72
#define IN_GUARD  0xa5
#define OUT_GUARD 0x5a

/* ---- shared state of the registered converter group ---- */
static unsigned             custom_calls;
static unsigned             forbidden_calls;
static const unsigned char *custom_bytes;
static bool                 equal_hard_on, equal_soft_on, unequal_hard_on;

/* IEEE little endian samples. */
static const unsigned char f64le_neg_zero[8] = {0, 0, 0, 0, 0, 0, 0, 0x80};
static const unsigned char f64le_123_25[8]   = {0, 0, 0, 0, 0, 0xd0, 0x5e, 0x40};
static const unsigned char f64le_m91_5[8]    = {0, 0, 0, 0, 0, 0xe0, 0x56, 0xc0};
static const unsigned char f64le_2[8]        = {0, 0, 0, 0, 0, 0, 0, 0x40};
static const unsigned char f32le_2[4]        = {0, 0, 0, 0x40};

static hid_t
make_fapl(void)
{
    hid_t fapl = h5_fileaccess();
    if (fapl >= 0 && H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) < 0) {
        H5Pclose(fapl);
        return H5I_INVALID_HID;
    }
    return fapl;
}

static hid_t
make_file(hid_t fapl, char *name, size_t len)
{
    h5_fixname(FILENAME[0], fapl, name, len);
    return H5Fcreate(name, H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
}

static void
stage_in(unsigned char *buf, const void *src, size_t n)
{
    memset(buf, IN_GUARD, GUARD_CAP);
    memcpy(buf + 1, src, n);
}

/* The byte before and every byte after the n byte payload at buf + 1 are untouched. */
static bool
guard_ok(const unsigned char *buf, size_t n, unsigned char pattern)
{
    if (buf[0] != pattern)
        return false;
    for (size_t i = 1 + n; i < GUARD_CAP; i++)
        if (buf[i] != pattern)
            return false;
    return true;
}

static hid_t
string_type(size_t size, H5T_str_t padding, H5T_cset_t charset)
{
    hid_t type = H5Tcopy(H5T_C_S1);
    if (type >= 0 &&
        (H5Tset_size(type, size) < 0 || H5Tset_strpad(type, padding) < 0 || H5Tset_cset(type, charset) < 0)) {
        H5Tclose(type);
        return H5I_INVALID_HID;
    }
    return type;
}

/* ---- converters used by the registered conversion group ---- */

/* Registered for an equal pair: the library must never call it. */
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

/* Registered for IEEE F32LE to IEEE F64LE: stores a fixed, explicit byte pattern. */
static herr_t
custom_convert(hid_t src, hid_t dst, H5T_cdata_t *data, size_t count, size_t stride, size_t bkg_stride,
               void *buffer, void *background, hid_t dxpl)
{
    (void)bkg_stride;
    (void)background;
    (void)dxpl;
    if (data->command == H5T_CONV_INIT) {
        if (H5Tequal(src, H5T_IEEE_F32LE) <= 0 || H5Tequal(dst, H5T_IEEE_F64LE) <= 0)
            return -1;
        data->need_bkg = H5T_BKG_NO;
    }
    else if (data->command == H5T_CONV_CONV) {
        if (count != 1 || stride != 0 || !custom_bytes)
            return -1;
        memcpy(buffer, custom_bytes, 8);
        custom_calls++;
    }
    else if (data->command != H5T_CONV_FREE)
        return -1;
    return 0;
}

/* Remove whatever the registered group left behind; safe to call repeatedly. */
static void
unregister_converters(void)
{
    H5E_BEGIN_TRY
    {
        if (unequal_hard_on)
            H5Tunregister(H5T_PERS_HARD, "unequal-hard", H5T_IEEE_F32LE, H5T_IEEE_F64LE, custom_convert);
        if (equal_soft_on)
            H5Tunregister(H5T_PERS_SOFT, "equal-soft", H5T_IEEE_F64LE, H5T_IEEE_F64LE, forbidden_convert);
        if (equal_hard_on)
            H5Tunregister(H5T_PERS_HARD, "equal-hard", H5T_IEEE_F64LE, H5T_IEEE_F64LE, forbidden_convert);
    }
    H5E_END_TRY
    unequal_hard_on = equal_soft_on = equal_hard_on = false;
}

/* ---- identical types are copied exactly ---- */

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

/* Entry i holds the key of entry (i + 1) % 4 as its value, except entry 0, which is overwritten
 * with the value of entry 3. */
static unsigned
value_index(unsigned i)
{
    return i == 0 ? 3 : (i + 1) % 4;
}

/* Every entry except `gone` (4 means none) is present with its value. Keys are passed at an offset. */
static int
verify_entries(hid_t map, hid_t mem, const unsigned char *keys, size_t size, unsigned gone)
{
    unsigned char kin[GUARD_CAP], ksaved[GUARD_CAP], out[GUARD_CAP];
    bool          exists;
    herr_t        ret;

    for (unsigned i = 0; i < 4; i++) {
        stage_in(kin, keys + i * size, size);
        memcpy(ksaved, kin, sizeof(kin));
        exists = (i == gone);
        if (H5Mexists(map, mem, kin + 1, &exists, H5P_DEFAULT) < 0 || exists == (i == gone))
            return -1;
        memset(out, OUT_GUARD, sizeof(out));
        if (i == gone) {
            H5E_BEGIN_TRY
            {
                ret = H5Mget(map, mem, kin + 1, mem, out + 1, H5P_DEFAULT);
            }
            H5E_END_TRY
            if (ret >= 0)
                return -1;
        }
        else if (H5Mget(map, mem, kin + 1, mem, out + 1, H5P_DEFAULT) < 0 ||
                 memcmp(out + 1, keys + value_index(i) * size, size) || !guard_ok(out, size, OUT_GUARD))
            return -1;
        if (memcmp(kin, ksaved, sizeof(kin)))
            return -1;
    }
    return 0;
}

static int
verify_iteration(hid_t map, hid_t mem, const unsigned char *keys, size_t size, unsigned gone)
{
    iteration_t state = {keys, size, {0, 0, 0, 0}, 0};
    hsize_t     index = 0;

    if (H5Miterate(map, &index, mem, visit_key, &state, H5P_DEFAULT) < 0 ||
        index != (gone < 4 ? (hsize_t)3 : (hsize_t)4) || state.visits != (gone < 4 ? 3u : 4u))
        return -1;
    for (unsigned i = 0; i < 4; i++)
        if (state.seen[i] != (i == gone ? 0u : 1u))
            return -1;
    return 0;
}

static int
run_raw(hid_t fapl, const char *title, const char *mapname, hid_t base, const unsigned char *keys,
        size_t size, bool commit)
{
    char          name[1024];
    hid_t         file = H5I_INVALID_HID, map = H5I_INVALID_HID, stored = H5I_INVALID_HID;
    hid_t         copied = H5I_INVALID_HID, opened = H5I_INVALID_HID, kt = H5I_INVALID_HID;
    hid_t         vt = H5I_INVALID_HID, mem[2];
    unsigned char kin[GUARD_CAP], vin[GUARD_CAP], ksaved[GUARD_CAP], vsaved[GUARD_CAP];
    hsize_t       count;
    unsigned      nmem;
    bool          exists;

    TESTING(title);

    if (size == 0 || size > 16)
        TEST_ERROR;
    if ((stored = H5Tcopy(base)) < 0 || (copied = H5Tcopy(base)) < 0 || stored == copied ||
        H5Tequal(stored, copied) <= 0)
        TEST_ERROR;
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if (commit && H5Tcommit2(file, "named_type", stored, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if ((map = H5Mcreate(file, mapname, stored, stored, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;

    for (unsigned i = 0; i < 4; i++) {
        stage_in(kin, keys + i * size, size);
        stage_in(vin, keys + ((i + 1) % 4) * size, size);
        memcpy(ksaved, kin, sizeof(kin));
        memcpy(vsaved, vin, sizeof(vin));
        if (H5Mput(map, copied, kin + 1, copied, vin + 1, H5P_DEFAULT) < 0)
            TEST_ERROR;
        /* The caller's buffers, guards included, are not modified. */
        if (memcmp(kin, ksaved, sizeof(kin)) || memcmp(vin, vsaved, sizeof(vin)))
            TEST_ERROR;
    }
    /* Replace entry 0; the count must stay at four. */
    stage_in(kin, keys, size);
    stage_in(vin, keys + 3 * size, size);
    if (H5Mput(map, copied, kin + 1, copied, vin + 1, H5P_DEFAULT) < 0 ||
        H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 4)
        TEST_ERROR;

    /* Reopen the file, so the bytes come back from storage. */
    if (H5Mclose(map) < 0)
        TEST_ERROR;
    map = H5I_INVALID_HID;
    if (H5Tclose(stored) < 0)
        TEST_ERROR;
    stored = H5I_INVALID_HID;
    if (H5Fclose(file) < 0)
        TEST_ERROR;
    file = H5I_INVALID_HID;
    if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 || (map = H5Mopen(file, mapname, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    mem[0] = copied;
    nmem   = 1;
    if (commit) {
        if ((opened = H5Topen2(file, "named_type", H5P_DEFAULT)) < 0)
            TEST_ERROR;
        mem[nmem++] = opened;
    }
    if ((kt = H5Mget_key_type(map)) < 0 || (vt = H5Mget_val_type(map)) < 0 || H5Tequal(kt, base) <= 0 ||
        H5Tequal(vt, base) <= 0 || H5Tclose(kt) < 0 || H5Tclose(vt) < 0)
        TEST_ERROR;
    kt = vt = H5I_INVALID_HID;

    for (unsigned m = 0; m < nmem; m++)
        if (verify_entries(map, mem[m], keys, size, 4) < 0 ||
            verify_iteration(map, mem[m], keys, size, 4) < 0)
            TEST_ERROR;

    /* Delete entry 1 with an offset, equivalent key. */
    stage_in(kin, keys + size, size);
    memcpy(ksaved, kin, sizeof(kin));
    if (H5Mdelete(map, copied, kin + 1, H5P_DEFAULT) < 0 || memcmp(kin, ksaved, sizeof(kin)) ||
        H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 3)
        TEST_ERROR;
    for (unsigned m = 0; m < nmem; m++)
        if (verify_entries(map, mem[m], keys, size, 1) < 0 ||
            verify_iteration(map, mem[m], keys, size, 1) < 0)
            TEST_ERROR;

    if ((opened >= 0 && H5Tclose(opened) < 0) || H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    opened = map = file = H5I_INVALID_HID;

    /* The deletion is persistent and a read-only open sees the same data. */
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 || (map = H5Mopen(file, mapname, H5P_DEFAULT)) < 0 ||
        H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 3 ||
        H5Mexists(map, copied, keys + size, &exists, H5P_DEFAULT) < 0 || exists ||
        verify_entries(map, copied, keys, size, 1) < 0)
        TEST_ERROR;
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0 || H5Tclose(copied) < 0)
        TEST_ERROR;

    PASSED();
    return 0;

error:
    H5E_BEGIN_TRY
    {
        H5Tclose(kt);
        H5Tclose(vt);
        H5Tclose(opened);
        H5Tclose(stored);
        H5Tclose(copied);
        H5Mclose(map);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

static const unsigned char integer_keys[4][4] = {
    {0, 0, 0, 0}, {0xff, 0xff, 0xff, 0xff}, {0x80, 0, 0, 0}, {0x7f, 0xff, 0xff, 0xff}};
/* Big endian IEEE double: +0, -0, a quiet NaN with payload 1, a signaling NaN with payload 2. */
static const unsigned char f64be_keys[4][8] = {{0, 0, 0, 0, 0, 0, 0, 0},
                                               {0x80, 0, 0, 0, 0, 0, 0, 0},
                                               {0x7f, 0xf8, 0, 0, 0, 0, 0, 1},
                                               {0x7f, 0xf0, 0, 0, 0, 0, 0, 2}};
/* Distinct only after the first NUL, or only in trailing padding characters. */
static const unsigned char string_keys[4][8] = {{'a', 0, 'x', 0, 0, 0, 0, 0},
                                                {'a', 0, 'y', 0, 0, 0, 0, 0},
                                                {'a', ' ', ' ', ' ', ' ', ' ', ' ', ' '},
                                                {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h'}};

static int
run_raw_string(hid_t fapl, const char *title, const char *mapname, H5T_str_t padding, H5T_cset_t charset)
{
    hid_t type = string_type(8, padding, charset);
    int   ret;

    if (type < 0) {
        TESTING(title);
        H5_FAILED();
        AT();
        return 1;
    }
    ret = run_raw(fapl, title, mapname, type, &string_keys[0][0], 8, false);
    H5Tclose(type);
    return ret;
}

static int
test_raw_groups(hid_t fapl)
{
    int nerrors = 0;

    nerrors +=
        run_raw(fapl, "exact signed integer bytes", "signed", H5T_STD_I32BE, &integer_keys[0][0], 4, false);
    nerrors += run_raw(fapl, "exact unsigned integer bytes", "unsigned", H5T_STD_U32BE, &integer_keys[0][0],
                       4, false);
    nerrors += run_raw(fapl, "exact bitfield bytes", "bits", H5T_STD_B32BE, &integer_keys[0][0], 4, false);
    nerrors += run_raw(fapl, "exact IEEE zero, signed zero and NaN payload bytes", "floating", H5T_IEEE_F64BE,
                       &f64be_keys[0][0], 8, false);
    nerrors += run_raw_string(fapl, "exact null terminated string bytes", "string_nullterm", H5T_STR_NULLTERM,
                              H5T_CSET_ASCII);
    nerrors += run_raw_string(fapl, "exact null padded string bytes", "string_nullpad", H5T_STR_NULLPAD,
                              H5T_CSET_ASCII);
    nerrors += run_raw_string(fapl, "exact space padded string bytes", "string_spacepad", H5T_STR_SPACEPAD,
                              H5T_CSET_ASCII);
    nerrors += run_raw_string(fapl, "exact UTF-8 string bytes", "utf8", H5T_STR_NULLPAD, H5T_CSET_UTF8);
    /* The map is created with a committed type and used through copies and the reopened named type. */
    nerrors += run_raw(fapl, "exact bytes, committed and copied equivalent types", "committed",
                       H5T_IEEE_F64BE, &f64be_keys[0][0], 8, true);
    return nerrors;
}

/* ---- different types are really converted, as H5Tconvert does ---- */

static int
run_convert(hid_t fapl, const char *title, const char *mapname, hid_t source, hid_t stored, hid_t dest,
            const void *input)
{
    char                name[1024];
    hid_t               file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    unsigned char       in[GUARD_CAP], saved[GUARD_CAP], got[GUARD_CAP];
    unsigned char       expected[64], background[64] = {0};
    const unsigned char key[4]      = {7, 0, 0, 0};
    size_t              source_size = H5Tget_size(source), stored_size = H5Tget_size(stored);
    size_t              dest_size = H5Tget_size(dest);

    TESTING(title);

    if (source_size == 0 || stored_size == 0 || dest_size == 0 || source_size > 64 || stored_size > 64 ||
        dest_size > 64)
        TEST_ERROR;
    memset(expected, 0, sizeof(expected));
    memcpy(expected, input, source_size);
    if (H5Tconvert(source, stored, 1, expected, background, H5P_DEFAULT) < 0)
        TEST_ERROR;
    /* A same width conversion between unequal types has to change the bytes, or it proves nothing. */
    if (source_size == stored_size && H5Tequal(source, stored) == 0 && !memcmp(expected, input, source_size))
        TEST_ERROR;

    stage_in(in, input, source_size);
    memcpy(saved, in, sizeof(in));
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, mapname, H5T_STD_U32LE, stored, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0 ||
        H5Mput(map, H5T_STD_U32LE, key, source, in + 1, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (memcmp(in, saved, sizeof(in)))
        TEST_ERROR;
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    map = file = H5I_INVALID_HID;

    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 || (map = H5Mopen(file, mapname, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    memset(got, OUT_GUARD, sizeof(got));
    if (H5Mget(map, H5T_STD_U32LE, key, stored, got + 1, H5P_DEFAULT) < 0 ||
        memcmp(got + 1, expected, stored_size) || !guard_ok(got, stored_size, OUT_GUARD))
        TEST_ERROR;
    if (H5Tconvert(stored, dest, 1, expected, background, H5P_DEFAULT) < 0)
        TEST_ERROR;
    memset(got, OUT_GUARD, sizeof(got));
    if (H5Mget(map, H5T_STD_U32LE, key, dest, got + 1, H5P_DEFAULT) < 0 ||
        memcmp(got + 1, expected, dest_size) || !guard_ok(got, dest_size, OUT_GUARD))
        TEST_ERROR;
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;

    PASSED();
    return 0;

error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

static int
test_convert_groups(hid_t fapl)
{
    const unsigned char string_value[8] = {'a', 'b', 0, 'x', 'x', 'x', 'x', 'x'};
    int32_t             integer         = -123;
    float               floating        = 1.5f;
    hid_t               text = H5I_INVALID_HID, spaced = H5I_INVALID_HID, long_text = H5I_INVALID_HID;
    int                 nerrors = 0;

    nerrors += run_convert(fapl, "conversion: integer width and byte order", "endian_width", H5T_NATIVE_INT32,
                           H5T_STD_I64BE, H5T_NATIVE_INT16, &integer);
    nerrors += run_convert(fapl, "conversion: integer byte order, same width", "endian_same_width",
                           H5T_NATIVE_INT32, H5T_STD_I32BE, H5T_STD_I32LE, &integer);
    nerrors += run_convert(fapl, "conversion: integer signedness", "signedness", H5T_NATIVE_INT32,
                           H5T_STD_U32BE, H5T_NATIVE_INT64, &integer);
    nerrors += run_convert(fapl, "conversion: float width and byte order", "float_width", H5T_NATIVE_FLOAT,
                           H5T_IEEE_F64BE, H5T_NATIVE_FLOAT, &floating);

    text      = string_type(8, H5T_STR_NULLTERM, H5T_CSET_ASCII);
    spaced    = string_type(8, H5T_STR_SPACEPAD, H5T_CSET_ASCII);
    long_text = string_type(16, H5T_STR_NULLPAD, H5T_CSET_ASCII);
    if (text < 0 || spaced < 0 || long_text < 0) {
        TESTING("conversion: string padding and width");
        H5_FAILED();
        AT();
        nerrors += 2;
    }
    else {
        nerrors += run_convert(fapl, "conversion: string padding", "string_padding", text, spaced, text,
                               string_value);
        nerrors += run_convert(fapl, "conversion: string width", "string_width", text, long_text, text,
                               string_value);
    }
    H5E_BEGIN_TRY
    {
        H5Tclose(text);
        H5Tclose(spaced);
        H5Tclose(long_text);
    }
    H5E_END_TRY
    return nerrors;
}

/* ---- registered converters ---- */

/* The soft registration probes existing conversion paths, so this group has to run
 * before any other group creates a path between unequal float types. */
static int
test_registered(hid_t fapl)
{
    char                name[1024];
    hid_t               file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    const unsigned char key[4] = {1, 0, 0, 0};
    unsigned char       in[GUARD_CAP], saved[GUARD_CAP], out[GUARD_CAP];
    hsize_t             count;

    TESTING("registered conversions: equal pairs ignored, unequal used");

    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if (H5Tregister(H5T_PERS_HARD, "equal-hard", H5T_IEEE_F64LE, H5T_IEEE_F64LE, forbidden_convert) < 0)
        TEST_ERROR;
    equal_hard_on = true;
    if (H5Tregister(H5T_PERS_SOFT, "equal-soft", H5T_IEEE_F64LE, H5T_IEEE_F64LE, forbidden_convert) < 0)
        TEST_ERROR;
    equal_soft_on = true;
    if ((map = H5Mcreate(file, "registered", H5T_STD_U32LE, H5T_IEEE_F64LE, H5P_DEFAULT, H5P_DEFAULT,
                         H5P_DEFAULT)) < 0)
        TEST_ERROR;

    /* Signed zero survives only if the equal pair is copied rather than converted. */
    stage_in(in, f64le_neg_zero, 8);
    memcpy(saved, in, sizeof(in));
    memset(out, OUT_GUARD, sizeof(out));
    if (H5Mput(map, H5T_STD_U32LE, key, H5T_IEEE_F64LE, in + 1, H5P_DEFAULT) < 0 ||
        H5Mget(map, H5T_STD_U32LE, key, H5T_IEEE_F64LE, out + 1, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (memcmp(out + 1, f64le_neg_zero, 8) || !guard_ok(out, 8, OUT_GUARD) || memcmp(in, saved, sizeof(in)) ||
        forbidden_calls != 0)
        TEST_ERROR;

    if (H5Tunregister(H5T_PERS_SOFT, "equal-soft", H5T_IEEE_F64LE, H5T_IEEE_F64LE, forbidden_convert) < 0)
        TEST_ERROR;
    equal_soft_on = false;

    /* An unequal pair uses the registered converter, and a different result each time proves the
     * callback itself runs rather than a cached value. */
    if (H5Tregister(H5T_PERS_HARD, "unequal-hard", H5T_IEEE_F32LE, H5T_IEEE_F64LE, custom_convert) < 0)
        TEST_ERROR;
    unequal_hard_on = true;
    stage_in(in, f32le_2, 4);
    memcpy(saved, in, sizeof(in));
    for (unsigned i = 0; i < 2; i++) {
        custom_bytes = i ? f64le_m91_5 : f64le_123_25;
        memset(out, OUT_GUARD, sizeof(out));
        if (H5Mput(map, H5T_STD_U32LE, key, H5T_IEEE_F32LE, in + 1, H5P_DEFAULT) < 0 ||
            H5Mget(map, H5T_STD_U32LE, key, H5T_IEEE_F64LE, out + 1, H5P_DEFAULT) < 0)
            TEST_ERROR;
        if (memcmp(out + 1, custom_bytes, 8) || !guard_ok(out, 8, OUT_GUARD) || custom_calls != i + 1 ||
            memcmp(in, saved, sizeof(in)))
            TEST_ERROR;
    }

    /* Without the registration the library converts. */
    if (H5Tunregister(H5T_PERS_HARD, "unequal-hard", H5T_IEEE_F32LE, H5T_IEEE_F64LE, custom_convert) < 0)
        TEST_ERROR;
    unequal_hard_on = false;
    memset(out, OUT_GUARD, sizeof(out));
    if (H5Mput(map, H5T_STD_U32LE, key, H5T_IEEE_F32LE, in + 1, H5P_DEFAULT) < 0 ||
        H5Mget(map, H5T_STD_U32LE, key, H5T_IEEE_F64LE, out + 1, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (memcmp(out + 1, f64le_2, 8) || !guard_ok(out, 8, OUT_GUARD) || custom_calls != 2 ||
        forbidden_calls != 0)
        TEST_ERROR;

    if (H5Tunregister(H5T_PERS_HARD, "equal-hard", H5T_IEEE_F64LE, H5T_IEEE_F64LE, forbidden_convert) < 0)
        TEST_ERROR;
    equal_hard_on = false;

    /* The converted value is what a reopened map holds. */
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    map = file = H5I_INVALID_HID;
    memset(out, OUT_GUARD, sizeof(out));
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 ||
        (map = H5Mopen(file, "registered", H5P_DEFAULT)) < 0 || H5Mget_count(map, &count, H5P_DEFAULT) < 0 ||
        count != 1 || H5Mget(map, H5T_STD_U32LE, key, H5T_IEEE_F64LE, out + 1, H5P_DEFAULT) < 0 ||
        memcmp(out + 1, f64le_2, 8) || H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;

    PASSED();
    return 0;

error:
    unregister_converters();
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- conversion exception callback ---- */

typedef struct {
    unsigned calls;
    unsigned range_hi;
} except_count_t;

static H5T_conv_ret_t
count_exception(H5T_conv_except_t except_type, hid_t src, hid_t dst, void *src_buf, void *dst_buf,
                void *user_data)
{
    except_count_t *count = user_data;
    (void)src;
    (void)dst;
    (void)src_buf;
    (void)dst_buf;
    count->calls++;
    if (except_type == H5T_CONV_EXCEPT_RANGE_HI)
        count->range_hi++;
    return H5T_CONV_UNHANDLED;
}

static herr_t
count_key(hid_t map, const void *key, void *data)
{
    (void)map;
    (void)key;
    (*(unsigned *)data)++;
    return 0;
}

/* The transfer property list's exception callback is not seen for a copied (no-op) conversion, but
 * still fires when a real conversion overflows. */
static int
test_exception_callback(hid_t fapl)
{
    char                name[1024];
    hid_t               file = H5I_INVALID_HID, map = H5I_INVALID_HID, dxpl = H5I_INVALID_HID;
    const unsigned char key[4]      = {3, 0, 0, 0};
    const unsigned char i32_max[4]  = {0xff, 0xff, 0xff, 0x7f};
    const unsigned char i64_2p40[8] = {0, 0, 0, 0, 0, 1, 0, 0};
    unsigned char       in[GUARD_CAP], out[GUARD_CAP], expected[8], background[8] = {0};
    except_count_t      except = {0, 0};
    unsigned            visits = 0;
    hsize_t             index  = 0, count;
    bool                exists = false;

    TESTING("exception callback: silent for no-op, fires for overflow");

    if ((dxpl = H5Pcreate(H5P_DATASET_XFER)) < 0 || H5Pset_type_conv_cb(dxpl, count_exception, &except) < 0)
        TEST_ERROR;
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "except", H5T_STD_U32LE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT,
                         H5P_DEFAULT)) < 0)
        TEST_ERROR;

    /* Copied conversions: put, get, exists, iterate, delete. */
    stage_in(in, i32_max, 4);
    memset(out, OUT_GUARD, sizeof(out));
    if (H5Mput(map, H5T_STD_U32LE, key, H5T_STD_I32LE, in + 1, dxpl) < 0 ||
        H5Mget(map, H5T_STD_U32LE, key, H5T_STD_I32LE, out + 1, dxpl) < 0 || memcmp(out + 1, i32_max, 4) ||
        H5Mexists(map, H5T_STD_U32LE, key, &exists, dxpl) < 0 || !exists ||
        H5Miterate(map, &index, H5T_STD_U32LE, count_key, &visits, dxpl) < 0 || visits != 1 ||
        H5Mdelete(map, H5T_STD_U32LE, key, dxpl) < 0 || H5Mget_count(map, &count, dxpl) < 0 || count != 0)
        TEST_ERROR;
    if (except.calls != 0)
        TEST_ERROR;
    if (H5Mput(map, H5T_STD_U32LE, key, H5T_STD_I32LE, in + 1, dxpl) < 0 || except.calls != 0)
        TEST_ERROR;

    /* Reading a 32 bit value into 8 bits overflows. The result must be what H5Tconvert produces. */
    memset(expected, 0, sizeof(expected));
    memcpy(expected, i32_max, 4);
    if (H5Tconvert(H5T_STD_I32LE, H5T_STD_I8LE, 1, expected, background, H5P_DEFAULT) < 0)
        TEST_ERROR;
    memset(out, OUT_GUARD, sizeof(out));
    if (H5Mget(map, H5T_STD_U32LE, key, H5T_STD_I8LE, out + 1, dxpl) < 0 || except.calls != 1 ||
        except.range_hi != 1 || out[1] != expected[0] || !guard_ok(out, 1, OUT_GUARD))
        TEST_ERROR;

    /* Writing a 64 bit value into 32 bits overflows as well. */
    stage_in(in, i64_2p40, 8);
    memset(expected, 0, sizeof(expected));
    memcpy(expected, i64_2p40, 8);
    if (H5Tconvert(H5T_STD_I64LE, H5T_STD_I32LE, 1, expected, background, H5P_DEFAULT) < 0)
        TEST_ERROR;
    memset(out, OUT_GUARD, sizeof(out));
    if (H5Mput(map, H5T_STD_U32LE, key, H5T_STD_I64LE, in + 1, dxpl) < 0 || except.calls != 2 ||
        except.range_hi != 2 || H5Mget(map, H5T_STD_U32LE, key, H5T_STD_I32LE, out + 1, H5P_DEFAULT) < 0 ||
        memcmp(out + 1, expected, 4) || !guard_ok(out, 4, OUT_GUARD))
        TEST_ERROR;

    if (H5Mclose(map) < 0 || H5Fclose(file) < 0 || H5Pclose(dxpl) < 0)
        TEST_ERROR;

    PASSED();
    return 0;

error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(dxpl);
    }
    H5E_END_TRY
    return 1;
}

/* ---- refusals ---- */

#define EXPECT_FAIL(CALL)                                                                                    \
    do {                                                                                                     \
        herr_t status_;                                                                                      \
        H5E_BEGIN_TRY                                                                                        \
        {                                                                                                    \
            status_ = (CALL);                                                                                \
        }                                                                                                    \
        H5E_END_TRY                                                                                          \
        if (status_ >= 0)                                                                                    \
            TEST_ERROR;                                                                                      \
    } while (0)

static hid_t
try_create(hid_t file, hid_t key_type, hid_t val_type)
{
    hid_t result;
    H5E_BEGIN_TRY
    {
        result = H5Mcreate(file, "bad", key_type, val_type, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (result >= 0)
        H5Mclose(result);
    return result;
}

static int
test_refusals(hid_t fapl)
{
    char          name[1024];
    hid_t         file = H5I_INVALID_HID, map = H5I_INVALID_HID, padded = H5I_INVALID_HID;
    hid_t         offset = H5I_INVALID_HID, variable = H5I_INVALID_HID, vlen = H5I_INVALID_HID;
    hid_t         bad[4], ok = H5T_STD_U32LE;
    unsigned char key[4] = {1, 0, 0, 0}, value[4] = {9, 0, 0, 0}, out[GUARD_CAP];
    unsigned      visits = 0;
    hsize_t       count, index = 0;
    bool          exists = false;

    TESTING("invalid, padded and variable length types and null buffers");

    if ((padded = H5Tcopy(H5T_STD_U32LE)) < 0 || H5Tset_precision(padded, 24) < 0 ||
        (offset = H5Tcopy(H5T_STD_U32LE)) < 0 || H5Tset_precision(offset, 24) < 0 ||
        H5Tset_offset(offset, 8) < 0 || (variable = H5Tcopy(H5T_C_S1)) < 0 ||
        H5Tset_size(variable, H5T_VARIABLE) < 0 || (vlen = H5Tvlen_create(H5T_NATIVE_INT)) < 0)
        TEST_ERROR;
    bad[0] = padded;
    bad[1] = offset;
    bad[2] = variable;
    bad[3] = vlen;

    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    for (unsigned i = 0; i < 4; i++)
        if (try_create(file, bad[i], bad[i]) >= 0 || try_create(file, bad[i], ok) >= 0 ||
            try_create(file, ok, bad[i]) >= 0)
            TEST_ERROR;
    if (H5Lexists(file, "bad", H5P_DEFAULT) != 0)
        TEST_ERROR;

    if ((map = H5Mcreate(file, "reject", H5T_STD_U32LE, H5T_STD_U32LE, H5P_DEFAULT, H5P_DEFAULT,
                         H5P_DEFAULT)) < 0 ||
        H5Mput(map, ok, key, ok, value, H5P_DEFAULT) < 0)
        TEST_ERROR;

    for (unsigned i = 0; i < 4; i++) {
        EXPECT_FAIL(H5Mexists(map, bad[i], key, &exists, H5P_DEFAULT));
        EXPECT_FAIL(H5Mget(map, bad[i], key, ok, out + 1, H5P_DEFAULT));
        EXPECT_FAIL(H5Mget(map, ok, key, bad[i], out + 1, H5P_DEFAULT));
        EXPECT_FAIL(H5Mput(map, bad[i], key, ok, value, H5P_DEFAULT));
        EXPECT_FAIL(H5Mput(map, ok, key, bad[i], value, H5P_DEFAULT));
        EXPECT_FAIL(H5Mdelete(map, bad[i], key, H5P_DEFAULT));
        index = 0;
        EXPECT_FAIL(H5Miterate(map, &index, bad[i], count_key, &visits, H5P_DEFAULT));
    }
    if (visits != 0)
        TEST_ERROR;

    EXPECT_FAIL(H5Mput(map, ok, NULL, ok, value, H5P_DEFAULT));
    EXPECT_FAIL(H5Mput(map, ok, key, ok, NULL, H5P_DEFAULT));
    EXPECT_FAIL(H5Mget(map, ok, NULL, ok, out + 1, H5P_DEFAULT));
    EXPECT_FAIL(H5Mget(map, ok, key, ok, NULL, H5P_DEFAULT));
    EXPECT_FAIL(H5Mexists(map, ok, NULL, &exists, H5P_DEFAULT));
    EXPECT_FAIL(H5Mdelete(map, ok, NULL, H5P_DEFAULT));

    /* Nothing was stored, changed or removed by the refused calls. */
    memset(out, OUT_GUARD, sizeof(out));
    if (H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 1 ||
        H5Mexists(map, ok, key, &exists, H5P_DEFAULT) < 0 || !exists ||
        H5Mget(map, ok, key, ok, out + 1, H5P_DEFAULT) < 0 || memcmp(out + 1, value, 4) ||
        !guard_ok(out, 4, OUT_GUARD))
        TEST_ERROR;

    if (H5Mclose(map) < 0 || H5Fclose(file) < 0 || H5Tclose(padded) < 0 || H5Tclose(offset) < 0 ||
        H5Tclose(variable) < 0 || H5Tclose(vlen) < 0)
        TEST_ERROR;

    PASSED();
    return 0;

error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
        H5Tclose(padded);
        H5Tclose(offset);
        H5Tclose(variable);
        H5Tclose(vlen);
    }
    H5E_END_TRY
    return 1;
}

int
main(void)
{
    hid_t fapl;
    int   nerrors = 0;

    h5_test_init();
    if ((fapl = make_fapl()) < 0) {
        printf("Cannot create fapl\n");
        return 1;
    }

    /* First, see the comment at test_registered(). */
    nerrors += test_registered(fapl);
    nerrors += test_raw_groups(fapl);
    nerrors += test_convert_groups(fapl);
    nerrors += test_exception_callback(fapl);
    nerrors += test_refusals(fapl);

    unregister_converters();
    h5_cleanup(FILENAME, fapl);
    if (nerrors) {
        printf("***** %d MAP CONVERSION TEST%s FAILED! *****\n", nerrors, nerrors > 1 ? "S" : "");
        return 1;
    }
    printf("All map conversion tests passed.\n");
    return 0;
}

#else

int
main(void)
{
    printf("Map API not enabled; skipping.\n");
    return 0;
}

#endif
