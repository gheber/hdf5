/*
 * Tests for the native VOL map prototype (H5M API). All files are created at
 * run time in the current directory and removed by h5_cleanup().
 */
#include "h5test.h"
#define H5I_FRIEND
#include "H5Ipkg.h"
#include "H5Fprivate.h"
#include "H5CXprivate.h"
#include "H5Gprivate.h"
#include "H5Oprivate.h"
#define H5VL_FRIEND
#include "H5VLpkg.h"

#ifdef H5_HAVE_MAP_API
#define H5O_FRIEND
#include "H5Opkg.h"
#include "H5Mnativeprivate.h"

#define FILENAME_BASE "native_map"
#define N_BIG         2000
#define HUGE_LEN      8192

static const char *FILENAME[] = {FILENAME_BASE, "native_map_copy", NULL};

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

static hid_t
huge_str_type(void)
{
    hid_t t = H5Tcopy(H5T_C_S1);
    if (t >= 0 && H5Tset_size(t, HUGE_LEN) < 0) {
        H5Tclose(t);
        return H5I_INVALID_HID;
    }
    return t;
}

/* ---- 2000 numeric entries force tree growth ---- */
static int
test_many(hid_t fapl)
{
    char    name[1024];
    hid_t   file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    hsize_t count;
    int     i;

    TESTING("2000 int64/double entries (tree growth)");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((map = H5Mcreate(file, "big", H5T_NATIVE_INT64, H5T_NATIVE_DOUBLE, H5P_DEFAULT, H5P_DEFAULT,
                         H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (i = 0; i < N_BIG; i++) {
        int64_t k = (int64_t)i * 7919 - 5000;
        double  v = i * 0.5;
        if (H5Mput(map, H5T_NATIVE_INT64, &k, H5T_NATIVE_DOUBLE, &v, H5P_DEFAULT) < 0)
            TEST_ERROR;
    }
    if (H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != N_BIG)
        TEST_ERROR;
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    /* reopen file and verify all */
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0)
        TEST_ERROR;
    if ((map = H5Mopen(file, "big", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (i = 0; i < N_BIG; i++) {
        int64_t k  = (int64_t)i * 7919 - 5000;
        double  v  = -1;
        bool    ex = false;
        if (H5Mexists(map, H5T_NATIVE_INT64, &k, &ex, H5P_DEFAULT) < 0 || !ex)
            TEST_ERROR;
        if (H5Mget(map, H5T_NATIVE_INT64, &k, H5T_NATIVE_DOUBLE, &v, H5P_DEFAULT) < 0 ||
            !(v >= i * 0.5 && v <= i * 0.5))
            TEST_ERROR;
    }
    /* Reopen for updates, then remove every entry to exercise merges and
     * shrinking the tree back to an empty root. */
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0 || (file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 ||
        (map = H5Mopen(file, "big", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (i = 0; i < N_BIG; i++) {
        int64_t k = (int64_t)i * 7919 - 5000;
        if (H5Mdelete(map, H5T_NATIVE_INT64, &k, H5P_DEFAULT) < 0)
            TEST_ERROR;
    }
    if (H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 0 || H5Mclose(map) < 0 || H5Fclose(file) < 0)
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

/* ---- endian and size conversion ---- */
static int
test_convert(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    hid_t ktype = H5I_INVALID_HID, vtype = H5I_INVALID_HID;
    int   i;

    TESTING("endian and int64->int32 / double conversion");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((ktype = H5Tcopy(H5T_STD_I64BE)) < 0 || (vtype = H5Tcopy(H5T_IEEE_F64BE)) < 0)
        TEST_ERROR;
    if ((map = H5Mcreate(file, "conv", ktype, vtype, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (i = 0; i < 100; i++) {
        int    k = i - 50;
        double v = i * 1.25;
        if (H5Mput(map, H5T_NATIVE_INT, &k, H5T_NATIVE_DOUBLE, &v, H5P_DEFAULT) < 0)
            TEST_ERROR;
    }
    for (i = 0; i < 100; i++) {
        int64_t k = i - 50;
        double  v = -1;
        if (H5Mget(map, H5T_NATIVE_INT64, &k, H5T_NATIVE_DOUBLE, &v, H5P_DEFAULT) < 0 ||
            !(v >= i * 1.25 && v <= i * 1.25))
            TEST_ERROR;
    }
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0 || H5Tclose(ktype) < 0 || H5Tclose(vtype) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
        H5Tclose(ktype);
        H5Tclose(vtype);
    }
    H5E_END_TRY
    return 1;
}

/* ---- count/upsert, multiple opens, reopen read-only ---- */
static int
test_upsert_opens(hid_t fapl)
{
    char    name[1024];
    hid_t   file = H5I_INVALID_HID, m1 = H5I_INVALID_HID, m2 = H5I_INVALID_HID;
    hsize_t count;
    int     k = 3, v = 10, out = 0;
    herr_t  ret;

    TESTING("upsert without duplicates, multiple opens, read-only reopen");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((m1 = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
        0)
        TEST_ERROR;
    if ((m2 = H5Mopen(file, "m", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if (H5Mput(m1, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    v = 20;
    if (H5Mput(m2, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Mget_count(m1, &count, H5P_DEFAULT) < 0 || count != 1)
        TEST_ERROR;
    if (H5Mget(m1, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 20)
        TEST_ERROR;
    if (H5Mclose(m1) < 0 || H5Mclose(m2) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0)
        TEST_ERROR;
    if ((m1 = H5Mopen(file, "m", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    out = 0;
    if (H5Mget(m1, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 20)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Mput(m1, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Mdelete(m1, H5T_NATIVE_INT, &k, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0)
        TEST_ERROR;
    if (H5Mclose(m1) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(m1);
        H5Mclose(m2);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- delete / exists / missing key ---- */
static int
test_delete_missing(hid_t fapl)
{
    char    name[1024];
    hid_t   file = H5I_INVALID_HID, m = H5I_INVALID_HID;
    int     k = 1, v = 2, out;
    bool    ex = true;
    herr_t  ret;
    hsize_t count;

    TESTING("delete, exists and missing key error");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((m = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Mget(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0)
        TEST_ERROR;
    if (H5Mexists(m, H5T_NATIVE_INT, &k, &ex, H5P_DEFAULT) < 0 || ex)
        TEST_ERROR;
    if (H5Mput(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Mexists(m, H5T_NATIVE_INT, &k, &ex, H5P_DEFAULT) < 0 || ex)
        TEST_ERROR;
    if (H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != 0)
        TEST_ERROR;
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- iteration ---- */
typedef struct {
    int  seen[200];
    int  nvisits;
    int  stop_after; /* return positive after this many visits (0 = never) */
    int  fail_after; /* return negative after this many visits (0 = never) */
    bool id_ok;
    bool count_ok;
} iter_t;

static herr_t
iter_cb(hid_t map_id, const void *key, void *op_data)
{
    iter_t *it = (iter_t *)op_data;
    int     k  = *(const int *)key;
    hsize_t count;

    if (H5Iget_type(map_id) != H5I_MAP)
        it->id_ok = false;
    if (H5Mget_count(map_id, &count, H5P_DEFAULT) < 0 || count != 200)
        it->count_ok = false;
    if (k >= 0 && k < 200)
        it->seen[k]++;
    it->nvisits++;
    if (it->fail_after && it->nvisits == it->fail_after)
        return -1;
    if (it->stop_after && it->nvisits % it->stop_after == 0)
        return 5;
    return 0;
}

static int
test_iterate(hid_t fapl)
{
    char    name[1024];
    hid_t   file = H5I_INVALID_HID, m = H5I_INVALID_HID;
    iter_t  it;
    hsize_t idx = 0;
    herr_t  ret;
    int     i, rounds = 0;

    TESTING("iterate: positive stop/resume, negative propagation, by_name");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((m = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (i = 0; i < 200; i++)
        if (H5Mput(m, H5T_NATIVE_INT, &i, H5T_NATIVE_INT, &i, H5P_DEFAULT) < 0)
            TEST_ERROR;

    memset(&it, 0, sizeof(it));
    it.id_ok = it.count_ok = true;
    it.stop_after          = 50;
    do {
        if ((ret = H5Miterate(m, &idx, H5T_NATIVE_INT, iter_cb, &it, H5P_DEFAULT)) < 0)
            TEST_ERROR;
        rounds++;
    } while (ret > 0 && rounds < 20);
    if (rounds < 2 || idx != 200)
        TEST_ERROR;
    for (i = 0; i < 200; i++)
        if (it.seen[i] != 1)
            TEST_ERROR;
    if (!it.id_ok || !it.count_ok)
        TEST_ERROR;

    memset(&it, 0, sizeof(it));
    it.id_ok = it.count_ok = true;
    it.fail_after          = 10;
    idx                    = 0;
    H5E_BEGIN_TRY
    {
        ret = H5Miterate(m, &idx, H5T_NATIVE_INT, iter_cb, &it, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0 || it.nvisits != 10)
        TEST_ERROR;

    memset(&it, 0, sizeof(it));
    it.id_ok = it.count_ok = true;
    idx                    = 0;
    if (H5Miterate_by_name(file, "m", &idx, H5T_NATIVE_INT, iter_cb, &it, H5P_DEFAULT, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (it.nvisits != 200)
        TEST_ERROR;
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- anonymous + H5Olink, unlink with live handles ---- */
static int
test_anon_link(hid_t fapl)
{
    char        name[1024];
    hid_t       file = H5I_INVALID_HID, m = H5I_INVALID_HID, m2 = H5I_INVALID_HID;
    H5O_info2_t oi;
    int         k = 4, v = 9, out = 0;

    TESTING("anonymous map, H5Olink, unlink with open handles");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((m = H5Mcreate_anon(file, H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if (H5Mput(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Olink(m, file, "linked", H5P_DEFAULT, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Oget_info3(m, &oi, H5O_INFO_BASIC) < 0 || oi.type != H5O_TYPE_MAP)
        TEST_ERROR;
    if ((m2 = H5Mopen(file, "linked", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if (H5Ldelete(file, "linked", H5P_DEFAULT) < 0)
        TEST_ERROR;
    v = 11;
    if (H5Mput(m2, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Mget(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 11)
        TEST_ERROR;
    if (H5Mclose(m) < 0)
        TEST_ERROR;
    if (H5Mget(m2, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 11)
        TEST_ERROR;
    if (H5Mclose(m2) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Mclose(m2);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- tiny uint8 pairs ---- */
static int
test_tiny(hid_t fapl)
{
    char    name[1024];
    hid_t   file = H5I_INVALID_HID, m = H5I_INVALID_HID;
    uint8_t k = 1, v = 2, out = 0;
    hsize_t count;

    TESTING("tiny uint8 key/value update");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((m = H5Mcreate(file, "m", H5T_NATIVE_UINT8, H5T_NATIVE_UINT8, H5P_DEFAULT, H5P_DEFAULT,
                       H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if (H5Mput(m, H5T_NATIVE_UINT8, &k, H5T_NATIVE_UINT8, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    v = 200;
    if (H5Mput(m, H5T_NATIVE_UINT8, &k, H5T_NATIVE_UINT8, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Mget(m, H5T_NATIVE_UINT8, &k, H5T_NATIVE_UINT8, &out, H5P_DEFAULT) < 0 || out != 200)
        TEST_ERROR;
    if (H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != 1)
        TEST_ERROR;
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- huge fixed-string values ---- */
static int
test_huge(hid_t fapl)
{
    char    name[1024];
    hid_t   file = H5I_INVALID_HID, m = H5I_INVALID_HID, vt = H5I_INVALID_HID;
    char   *buf = NULL, *out = NULL;
    int     k, i;
    hsize_t count;

    TESTING("char[8192] values: insert, update, read");
    if ((buf = malloc(HUGE_LEN)) == NULL || (out = malloc(HUGE_LEN)) == NULL)
        TEST_ERROR;
    if ((vt = huge_str_type()) < 0)
        TEST_ERROR;
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((m = H5Mcreate(file, "m", H5T_NATIVE_INT, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (k = 0; k < 20; k++) {
        memset(buf, 'a' + k, HUGE_LEN);
        if (H5Mput(m, H5T_NATIVE_INT, &k, vt, buf, H5P_DEFAULT) < 0)
            TEST_ERROR;
    }
    k = 5;
    memset(buf, 'Z', HUGE_LEN);
    if (H5Mput(m, H5T_NATIVE_INT, &k, vt, buf, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != 20)
        TEST_ERROR;
    for (k = 0; k < 20; k++) {
        if (H5Mget(m, H5T_NATIVE_INT, &k, vt, out, H5P_DEFAULT) < 0)
            TEST_ERROR;
        for (i = 0; i < HUGE_LEN; i++)
            if (out[i] != (k == 5 ? 'Z' : 'a' + k))
                TEST_ERROR;
    }
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0 || H5Tclose(vt) < 0)
        TEST_ERROR;
    free(buf);
    free(out);
    PASSED();
    return 0;
error:
    free(buf);
    free(out);
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Fclose(file);
        H5Tclose(vt);
    }
    H5E_END_TRY
    return 1;
}

/* ---- rejections ---- */
static int
test_reject(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, m = H5I_INVALID_HID, vl = H5I_INVALID_HID, cmp = H5I_INVALID_HID;
    hid_t g = H5I_INVALID_HID, d = H5I_INVALID_HID, sp = H5I_INVALID_HID, bad_fapl = H5I_INVALID_HID;
    hid_t wide = H5I_INVALID_HID;
    hid_t x;
    int   nerr = 0;

    TESTING("rejected types, wrong object kinds and libver bounds");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((vl = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(vl, H5T_VARIABLE) < 0)
        TEST_ERROR;
    if ((cmp = H5Tcreate(H5T_COMPOUND, 8)) < 0 || H5Tinsert(cmp, "a", 0, H5T_NATIVE_INT) < 0)
        TEST_ERROR;
    if ((wide = H5Tcopy(H5T_STD_U8LE)) < 0 || H5Tset_size(wide, 8192) < 0 ||
        H5Tset_precision(wide, 65536) < 0)
        TEST_ERROR;

#define EXPECT_CREATE_FAIL(KT, VT)                                                                           \
    do {                                                                                                     \
        H5E_BEGIN_TRY                                                                                        \
        {                                                                                                    \
            x = H5Mcreate(file, "bad", KT, VT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);                       \
        }                                                                                                    \
        H5E_END_TRY                                                                                          \
        if (x >= 0) {                                                                                        \
            H5Mclose(x);                                                                                     \
            nerr++;                                                                                          \
        }                                                                                                    \
    } while (0)
    EXPECT_CREATE_FAIL(vl, H5T_NATIVE_INT);
    EXPECT_CREATE_FAIL(H5T_NATIVE_INT, vl);
    EXPECT_CREATE_FAIL(H5T_STD_REF_OBJ, H5T_NATIVE_INT);
    EXPECT_CREATE_FAIL(H5T_NATIVE_INT, H5T_STD_REF_OBJ);
    EXPECT_CREATE_FAIL(cmp, H5T_NATIVE_INT);
    EXPECT_CREATE_FAIL(H5T_NATIVE_INT, cmp);
    EXPECT_CREATE_FAIL(H5T_NATIVE_INT, wide);
    if (nerr)
        TEST_ERROR;

    /* group/dataset opened as map, map opened as group */
    if ((g = H5Gcreate2(file, "grp", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if ((sp = H5Screate(H5S_SCALAR)) < 0)
        TEST_ERROR;
    if ((d = H5Dcreate2(file, "dset", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        x = H5Mopen(file, "grp", H5P_DEFAULT);
    }
    H5E_END_TRY
    if (x >= 0) {
        H5Mclose(x);
        TEST_ERROR;
    }
    H5E_BEGIN_TRY
    {
        x = H5Mopen(file, "dset", H5P_DEFAULT);
    }
    H5E_END_TRY
    if (x >= 0) {
        H5Mclose(x);
        TEST_ERROR;
    }
    if ((m = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        x = H5Gopen2(file, "m", H5P_DEFAULT);
    }
    H5E_END_TRY
    if (x >= 0) {
        H5Gclose(x);
        TEST_ERROR;
    }
    H5E_BEGIN_TRY
    {
        x = H5Dopen2(file, "m", H5P_DEFAULT);
    }
    H5E_END_TRY
    if (x >= 0) {
        H5Dclose(x);
        TEST_ERROR;
    }

    {
        int k = 1, v = 2, out = 0;
        if (H5Mput(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0 ||
            H5Mget(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 2)
            TEST_ERROR;
    }
    if (H5Mclose(m) < 0 || H5Dclose(d) < 0 || H5Gclose(g) < 0 || H5Sclose(sp) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    m = d = g = sp = file = H5I_INVALID_HID;

    /* creation refused when libver high bound is V18 */
    if ((bad_fapl = h5_fileaccess()) < 0 ||
        H5Pset_libver_bounds(bad_fapl, H5F_LIBVER_EARLIEST, H5F_LIBVER_V18) < 0)
        TEST_ERROR;
    h5_fixname(FILENAME[0], bad_fapl, name, sizeof(name));
    if ((file = H5Fcreate(name, H5F_ACC_TRUNC, H5P_DEFAULT, bad_fapl)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        x = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (x >= 0) {
        H5Mclose(x);
        TEST_ERROR;
    }
    if (H5Fclose(file) < 0 || H5Pclose(bad_fapl) < 0 || H5Tclose(vl) < 0 || H5Tclose(cmp) < 0 ||
        H5Tclose(wide) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Dclose(d);
        H5Gclose(g);
        H5Sclose(sp);
        H5Fclose(file);
        H5Pclose(bad_fapl);
        H5Tclose(vl);
        H5Tclose(cmp);
        H5Tclose(wide);
    }
    H5E_END_TRY
    return 1;
}

/* ---- type and plist getters ---- */
static int
test_getters(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, m = H5I_INVALID_HID, kt = H5I_INVALID_HID, vt = H5I_INVALID_HID;
    hid_t cp = H5I_INVALID_HID, ap = H5I_INVALID_HID;

    TESTING("H5Mget_key_type/val_type/create_plist/access_plist");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((m = H5Mcreate(file, "m", H5T_STD_I32LE, H5T_IEEE_F64LE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if ((kt = H5Mget_key_type(m)) < 0 || (vt = H5Mget_val_type(m)) < 0)
        TEST_ERROR;
    if (H5Tequal(kt, H5T_STD_I32LE) <= 0 || H5Tequal(vt, H5T_IEEE_F64LE) <= 0)
        TEST_ERROR;
    if ((cp = H5Mget_create_plist(m)) < 0 || (ap = H5Mget_access_plist(m)) < 0)
        TEST_ERROR;
    if (H5Pclose(cp) < 0 || H5Pclose(ap) < 0 || H5Tclose(kt) < 0 || H5Tclose(vt) < 0 || H5Mclose(m) < 0 ||
        H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Pclose(cp);
        H5Pclose(ap);
        H5Tclose(kt);
        H5Tclose(vt);
        H5Mclose(m);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* Invert lookup3's final mix from (a, b, c) = (0, 0, 0) and (1, 0, 0)
 * and subtract 0xdeadbeef + 12 from each word to obtain these keys. */
#define COLLISION_KEY_0                                                                                      \
    {                                                                                                        \
        0x05, 0x41, 0x52, 0x21, 0x05, 0x41, 0x52, 0x21, 0x05, 0x41, 0x52, 0x21                               \
    }
#define COLLISION_KEY_1                                                                                      \
    {                                                                                                        \
        0x05, 0x8b, 0x53, 0x6b, 0x05, 0x81, 0x52, 0x23, 0x86, 0x41, 0x53, 0x73                               \
    }

static int
test_collision(hid_t fapl)
{
    const unsigned char keys[2][12] = {COLLISION_KEY_0, COLLISION_KEY_1};
    char                name[1024];
    hid_t               file = H5I_INVALID_HID, map = H5I_INVALID_HID, kt = H5I_INVALID_HID;
    int                 values[2] = {42, 99}, out = 0;
    hsize_t             count;
    bool                exists;

    TESTING("full-key collision tie break, replacement and deletion");
    if (H5_checksum_lookup3_64(keys[0], sizeof(keys[0]), 0) != 0 ||
        H5_checksum_lookup3_64(keys[1], sizeof(keys[1]), 0) != 0)
        TEST_ERROR;
    if ((kt = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(kt, sizeof(keys[0])) < 0 ||
        (file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", kt, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (int i = 0; i < 2; i++)
        if (H5Mput(map, kt, keys[i], H5T_NATIVE_INT, &values[i], H5P_DEFAULT) < 0)
            TEST_ERROR;
    values[0] = -7;
    if (H5Mput(map, kt, keys[0], H5T_NATIVE_INT, &values[0], H5P_DEFAULT) < 0 ||
        H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 2 || H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 || (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    for (int i = 0; i < 2; i++)
        if (H5Mget(map, kt, keys[i], H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != values[i])
            TEST_ERROR;
    if (H5Mdelete(map, kt, keys[0], H5P_DEFAULT) < 0 ||
        H5Mexists(map, kt, keys[0], &exists, H5P_DEFAULT) < 0 || exists ||
        H5Mget(map, kt, keys[1], H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 99)
        TEST_ERROR;
    if (H5Mclose(map) < 0 || H5Tclose(kt) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Tclose(kt);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

static int
test_generic(hid_t fapl)
{
    char   name[1024], path[64];
    hid_t  file = H5I_INVALID_HID, map = H5I_INVALID_HID, other = H5I_INVALID_HID;
    int    key = 1, val = 2, out = 0;
    herr_t ret;

    TESTING("H5Oopen/close, link move, flush and safe refresh rejection");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0 ||
        (other = H5Oopen(file, "m", H5P_DEFAULT)) < 0 || H5Iget_type(other) != H5I_MAP)
        TEST_ERROR;
    if (H5Lmove(file, "m", file, "renamed", H5P_DEFAULT, H5P_DEFAULT) < 0 ||
        H5Iget_name(other, path, sizeof(path)) < 0 || strcmp(path, "/renamed") || H5Oflush(other) < 0 ||
        H5Oclose(other) < 0 || H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    other = map = file = H5I_INVALID_HID;
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 || (map = H5Oopen(file, "renamed", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Orefresh(map);
    }
    H5E_END_TRY
    if (ret >= 0 || H5Iis_valid(map) <= 0 ||
        H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != val)
        TEST_ERROR;
    /* Default weak file close keeps the map usable until its last close. */
    if (H5Fclose(file) < 0)
        TEST_ERROR;
    file = H5I_INVALID_HID;
    if (H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != val ||
        H5Oclose(map) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Oclose(other);
        H5Oclose(map);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* Check both metadata sizes independently: a partially allocated map is not lazy. */
static bool
map_has_storage(hid_t map, bool materialized)
{
    H5O_native_info_t info;

    return H5Oget_native_info(map, &info, H5O_NATIVE_INFO_META_SIZE) >= 0 &&
           (info.meta_size.obj.index_size > 0) == materialized &&
           (info.meta_size.obj.heap_size > 0) == materialized;
}

static bool
map_has_cap(hid_t map, size_t expected)
{
    hid_t  mcpl = H5Mget_create_plist(map);
    size_t cap;
    bool   matches;

    if (mcpl < 0)
        return false;
    matches = H5Pget_map_heap_block_size(mcpl, &cap) >= 0 && cap == expected;
    return H5Pclose(mcpl) >= 0 && matches;
}

static herr_t
find_notfound(unsigned H5_ATTR_UNUSED n, const H5E_error2_t *err, void *data)
{
    if (err->min_num == H5E_NOTFOUND)
        *(bool *)data = true;
    return 0;
}

/* Keys 0..2, in any order. Reject duplicates and unexpected keys. */
static herr_t
small_map_iter(hid_t H5_ATTR_UNUSED map, const void *key, void *data)
{
    unsigned *seen = data;
    int       k    = *(const int *)key;

    if (k < 0 || k > 2 || (*seen & (1u << k)))
        return -1;
    *seen |= 1u << k;
    return 0;
}

static bool
map_has_entries(hid_t map, unsigned n)
{
    hsize_t  count, idx = 0;
    unsigned seen = 0;

    if (H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != n ||
        H5Miterate(map, &idx, H5T_NATIVE_INT, small_map_iter, &seen, H5P_DEFAULT) != 0 || idx != n ||
        seen != (1u << n) - 1)
        return false;
    for (unsigned i = 0; i < n; i++) {
        int  key = (int)i, out = 0;
        bool exists = false;

        if (H5Mexists(map, H5T_NATIVE_INT, &key, &exists, H5P_DEFAULT) < 0 || !exists ||
            H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != key + 10)
            return false;
    }
    return true;
}

static int
test_lazy_lifecycle(hid_t fapl)
{
    const size_t caps[] = {8192, 16384, 32768, 65536};
    char         name[1024];
    hid_t        file = H5I_INVALID_HID, map = H5I_INVALID_HID, mcpl = H5I_INVALID_HID;
    int          key = 0, val = 10, out;

    TESTING("lazy maps: empty operations, failed puts, heap caps and persistence");
    if ((mcpl = H5Pcreate(H5P_MAP_CREATE)) < 0)
        TEST_ERROR;
    for (size_t i = 0; i < NELMTS(caps); i++) {
        herr_t   ret, walk;
        hsize_t  idx    = 1;
        unsigned seen   = 0;
        bool     exists = true, notfound = false;

        if (H5Pset_map_heap_block_size(mcpl, caps[i]) < 0 ||
            (file = make_file(fapl, name, sizeof(name))) < 0 ||
            (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, mcpl, H5P_DEFAULT)) <
                0 ||
            !map_has_cap(map, caps[i]) || !map_has_storage(map, false) || !map_has_entries(map, 0) ||
            H5Mexists(map, H5T_NATIVE_INT, &key, &exists, H5P_DEFAULT) < 0 || exists)
            TEST_ERROR;
        H5E_BEGIN_TRY
        {
            ret  = H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &out, H5P_DEFAULT);
            walk = H5Ewalk2(H5E_DEFAULT, H5E_WALK_DOWNWARD, find_notfound, &notfound);
        }
        H5E_END_TRY
        if (ret >= 0 || walk < 0 || !notfound)
            TEST_ERROR;
        notfound = false;
        H5E_BEGIN_TRY
        {
            ret  = H5Mdelete(map, H5T_NATIVE_INT, &key, H5P_DEFAULT);
            walk = H5Ewalk2(H5E_DEFAULT, H5E_WALK_DOWNWARD, find_notfound, &notfound);
        }
        H5E_END_TRY
        if (ret >= 0 || walk < 0 || !notfound)
            TEST_ERROR;
        H5E_BEGIN_TRY
        {
            ret = H5Miterate(map, &idx, H5T_NATIVE_INT, small_map_iter, &seen, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0 || seen || !map_has_storage(map, false))
            TEST_ERROR;

        /* Fail conversion and argument validation before first insertion. */
        H5E_BEGIN_TRY
        {
            ret = H5Mput(map, H5T_NATIVE_INT, &key, H5T_STD_REF_OBJ, &val, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0 || !map_has_storage(map, false) || !map_has_entries(map, 0))
            TEST_ERROR;
        H5E_BEGIN_TRY
        {
            ret = H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, NULL, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0 || !map_has_storage(map, false) || H5Mclose(map) < 0 || H5Fclose(file) < 0)
            TEST_ERROR;
        map = file = H5I_INVALID_HID;

        if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 || (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
            !map_has_cap(map, caps[i]) || !map_has_storage(map, false) || !map_has_entries(map, 0))
            TEST_ERROR;
        H5E_BEGIN_TRY
        {
            ret = H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0 || !map_has_storage(map, false) || !map_has_entries(map, 0) || H5Mclose(map) < 0 ||
            H5Fclose(file) < 0)
            TEST_ERROR;
        map = file = H5I_INVALID_HID;

        if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 || (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
            H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0 ||
            !map_has_storage(map, true) || !map_has_cap(map, caps[i]) || H5Mclose(map) < 0 ||
            H5Fclose(file) < 0)
            TEST_ERROR;
        map = file = H5I_INVALID_HID;
        if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 || (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
            !map_has_storage(map, true) || !map_has_cap(map, caps[i]) || !map_has_entries(map, 1) ||
            H5Mclose(map) < 0 || H5Fclose(file) < 0)
            TEST_ERROR;
        map = file = H5I_INVALID_HID;
    }
    if (H5Pclose(mcpl) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(mcpl);
    }
    H5E_END_TRY
    return 1;
}

static int
test_lazy_handles(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, reopened = H5I_INVALID_HID;
    hid_t maps[3] = {H5I_INVALID_HID, H5I_INVALID_HID, H5I_INVALID_HID};
    int   key = 0, val = 10;

    TESTING("lazy materialization across handles on the same and reopened files");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (maps[0] = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                             H5P_DEFAULT)) < 0 ||
        (maps[1] = H5Mopen(file, "m", H5P_DEFAULT)) < 0 || (reopened = H5Freopen(file)) < 0 ||
        (maps[2] = H5Mopen(reopened, "m", H5P_DEFAULT)) < 0 || !map_has_storage(maps[0], false))
        TEST_ERROR;
    if (H5Mput(maps[0], H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0 ||
        !map_has_entries(maps[1], 1) || !map_has_entries(maps[2], 1))
        TEST_ERROR;
    for (key = 1; key < 3; key++) {
        val = key + 10;
        if (H5Mput(maps[key], H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0)
            TEST_ERROR;
        for (size_t i = 0; i < NELMTS(maps); i++)
            if (!map_has_entries(maps[i], (unsigned)key + 1))
                TEST_ERROR;
    }
    for (size_t i = 0; i < NELMTS(maps); i++) {
        if (H5Mclose(maps[i]) < 0)
            TEST_ERROR;
        maps[i] = H5I_INVALID_HID;
    }
    if (H5Fclose(reopened) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        for (size_t i = 0; i < NELMTS(maps); i++)
            H5Mclose(maps[i]);
        H5Fclose(reopened);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

static int
test_lazy_copy(hid_t fapl)
{
    const char *copies[] = {"never_materialized", "materialized_then_emptied"};
    char        name[1024];
    hid_t       file = H5I_INVALID_HID, map = H5I_INVALID_HID, copy = H5I_INVALID_HID, mcpl = H5I_INVALID_HID;
    int         key = 0, val = 10;

    TESTING("copying never-materialized and materialized-but-empty maps");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 || (mcpl = H5Pcreate(H5P_MAP_CREATE)) < 0 ||
        H5Pset_map_heap_block_size(mcpl, 8192) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, mcpl, H5P_DEFAULT)) < 0 ||
        !map_has_storage(map, false) || H5Ocopy(file, "m", file, copies[0], H5P_DEFAULT, H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0 ||
        H5Mdelete(map, H5T_NATIVE_INT, &key, H5P_DEFAULT) < 0 || !map_has_entries(map, 0) ||
        !map_has_storage(map, true) || H5Ocopy(file, "m", file, copies[1], H5P_DEFAULT, H5P_DEFAULT) < 0 ||
        H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    map = file = H5I_INVALID_HID;

    if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0)
        TEST_ERROR;
    for (size_t i = 0; i < NELMTS(copies); i++) {
        if ((copy = H5Mopen(file, copies[i], H5P_DEFAULT)) < 0 || !map_has_entries(copy, 0) ||
            !map_has_storage(copy, false) || !map_has_cap(copy, 8192) || H5Mclose(copy) < 0)
            TEST_ERROR;
        copy = H5I_INVALID_HID;
        if (H5Ldelete(file, copies[i], H5P_DEFAULT) < 0 || H5Lexists(file, copies[i], H5P_DEFAULT) != 0)
            TEST_ERROR;
    }
    if (H5Fclose(file) < 0 || H5Pclose(mcpl) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(copy);
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(mcpl);
    }
    H5E_END_TRY
    return 1;
}

static bool
map_decode_rejected(H5F_t *file, H5O_t *oh, size_t size, const uint8_t *buf)
{
    H5O_map_t *decoded;

    H5E_BEGIN_TRY
    {
        decoded = H5O_msg_decode(file, oh, H5O_MAP_ID, size, buf);
    }
    H5E_END_TRY
    if (!decoded)
        return true;
    H5O_msg_free(H5O_MAP_ID, decoded);
    return false;
}

static int
test_map_decode(hid_t fapl)
{
    enum { HASH_OFFSET = 1, FLAGS_OFFSET = 3, VALUE_SIZE_OFFSET = 12, HEAP_OFFSET = 16 };
    const struct {
        size_t  offset;
        uint8_t byte;
    } bad_bytes[] = {{FLAGS_OFFSET, 0x04}, {FLAGS_OFFSET, 0x80}, {HASH_OFFSET, 0}, {HASH_OFFSET, 2}};
    char        name[1024];
    uint8_t     raw[128], bad[128], *p;
    hid_t       file = H5I_INVALID_HID, key = H5I_INVALID_HID, val = H5I_INVALID_HID;
    H5F_t      *native_file;
    H5O_map_t   input   = {.heap_addr = HADDR_UNDEF, .index_addr = HADDR_UNDEF, .heap_block_size = 8192};
    H5O_map_t  *decoded = NULL;
    H5O_t       v1 = {.version = H5O_VERSION_1}, v2 = {.version = H5O_VERSION_2};
    H5CX_node_t ctx    = {{0}, NULL};
    bool        pushed = false;
    size_t      size, aligned;

    TESTING("strict map message decoding: flags, hash, addresses, padding and types");
    if (H5CX_push(&ctx) < 0)
        TEST_ERROR;
    pushed = true;
    if ((file = make_file(fapl, name, sizeof(name))) < 0 || NULL == (native_file = H5VL_object(file)) ||
        (key = H5Tcopy(H5T_STD_I32LE)) < 0 || (val = H5Tcopy(H5T_C_S1)) < 0 ||
        NULL == (input.key_type = H5I_object_verify(key, H5I_DATATYPE)) ||
        NULL == (input.val_type = H5I_object_verify(val, H5I_DATATYPE)))
        TEST_ERROR;
    size    = H5O_msg_raw_size(native_file, H5O_MAP_ID, true, &input);
    aligned = H5O_ALIGN_OLD(size);
    if (!size || aligned <= size || aligned + 8 > sizeof(raw))
        TEST_ERROR;
    memset(raw, 0, sizeof(raw));
    if (H5O_msg_encode(native_file, H5O_MAP_ID, true, raw, &input) < 0)
        TEST_ERROR;
    /* Positive controls for unaligned v2 messages and zero-padded v1 messages. */
    if (NULL == (decoded = H5O_msg_decode(native_file, &v2, H5O_MAP_ID, size, raw)) ||
        decoded->heap_block_size != 8192 || H5_addr_defined(decoded->heap_addr) ||
        H5_addr_defined(decoded->index_addr))
        TEST_ERROR;
    decoded = H5O_msg_free(H5O_MAP_ID, decoded);
    if (NULL == (decoded = H5O_msg_decode(native_file, &v1, H5O_MAP_ID, aligned, raw)))
        TEST_ERROR;
    decoded = H5O_msg_free(H5O_MAP_ID, decoded);
    if (NULL == (decoded = H5O_msg_decode(native_file, NULL, H5O_MAP_ID, size, raw)))
        TEST_ERROR;
    decoded = H5O_msg_free(H5O_MAP_ID, decoded);

    for (size_t i = 0; i < NELMTS(bad_bytes); i++) {
        memcpy(bad, raw, size);
        bad[bad_bytes[i].offset] = bad_bytes[i].byte;
        if (!map_decode_rejected(native_file, NULL, size, bad)) {
            printf("    Accepted map message byte 0x%02x at offset %zu\n", (unsigned)bad_bytes[i].byte,
                   bad_bytes[i].offset);
            TEST_ERROR;
        }
    }
    for (size_t i = 0; i < 2; i++) {
        memcpy(bad, raw, size);
        p = bad + HEAP_OFFSET + i * H5F_SIZEOF_ADDR(native_file);
        H5F_addr_encode(native_file, &p, 0);
        if (!map_decode_rejected(native_file, NULL, size, bad))
            TEST_ERROR;
    }
    memcpy(bad, raw, sizeof(raw));
    bad[size] = 0xa5;
    if (!map_decode_rejected(native_file, NULL, size + 1, bad) ||
        !map_decode_rejected(native_file, &v2, size + 1, bad) ||
        !map_decode_rejected(native_file, &v1, aligned, bad) ||
        !map_decode_rejected(native_file, &v1, aligned + 8, raw) ||
        !map_decode_rejected(native_file, &v2, aligned, raw))
        TEST_ERROR;

    /* Fold an extra zero byte into the declared value datatype size instead
     * of leaving it after the two datatypes. The outer length is now valid. */
    memcpy(bad, raw, sizeof(raw));
    p = bad + VALUE_SIZE_OFFSET;
    UINT32ENCODE(p, (uint32_t)H5O_msg_raw_size(native_file, H5O_DTYPE_ID, true, input.val_type) + 1);
    if (!map_decode_rejected(native_file, NULL, size + 1, bad))
        TEST_ERROR;
    if (H5Tset_precision(key, 24) < 0 || H5O_msg_encode(native_file, H5O_MAP_ID, true, bad, &input) < 0 ||
        !map_decode_rejected(native_file, NULL, size, bad))
        TEST_ERROR;
    if (H5Tclose(key) < 0 || H5Tclose(val) < 0 || H5Fclose(file) < 0 || H5CX_pop(false) < 0)
        TEST_ERROR;
    pushed = false;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        if (decoded)
            H5O_msg_free(H5O_MAP_ID, decoded);
        H5Tclose(key);
        H5Tclose(val);
        H5Fclose(file);
        if (pushed)
            H5CX_pop(false);
    }
    H5E_END_TRY
    return 1;
}

static int
test_heap_cap_mismatch(hid_t fapl)
{
    char        name[1024];
    hid_t       file = H5I_INVALID_HID, map = H5I_INVALID_HID, mcpl = H5I_INVALID_HID;
    H5O_loc_t  *loc;
    H5O_map_t  *info   = NULL;
    H5CX_node_t ctx    = {{0}, NULL};
    bool        pushed = false;
    int         key = 0, val = 10;

    TESTING("reject a materialized map whose heap cap disagrees with its flags");
    if (H5CX_push(&ctx) < 0)
        TEST_ERROR;
    pushed = true;
    if ((mcpl = H5Pcreate(H5P_MAP_CREATE)) < 0 || H5Pset_map_heap_block_size(mcpl, 8192) < 0 ||
        (file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, mcpl, H5P_DEFAULT)) < 0 ||
        H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0 || !map_has_cap(map, 8192) ||
        NULL == (loc = H5O_get_loc(map)) || H5AC_ignore_tags(loc->file) < 0 ||
        NULL == (info = H5O_msg_read(loc, H5O_MAP_ID, NULL)))
        TEST_ERROR;
    /* Change only the cap in the map message; leave the 8 KiB heap intact. */
    info->heap_block_size = 65536;
    if (H5O_msg_write(loc, H5O_MAP_ID, H5O_MSG_FLAG_FAIL_IF_UNKNOWN_ALWAYS, 0, info) < 0)
        TEST_ERROR;
    info = H5O_msg_free(H5O_MAP_ID, info);
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    map = file = H5I_INVALID_HID;
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        map = H5Mopen(file, "m", H5P_DEFAULT);
    }
    H5E_END_TRY
    if (map >= 0 || H5Fclose(file) < 0 || H5Pclose(mcpl) < 0 || H5CX_pop(false) < 0)
        TEST_ERROR;
    pushed = false;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        if (info)
            H5O_msg_free(H5O_MAP_ID, info);
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(mcpl);
        if (pushed)
            H5CX_pop(false);
    }
    H5E_END_TRY
    return 1;
}

/* The replacement index refers to the same heap and preserves its record. */
static int
insert_replacement_record(const void *record, void *tree)
{
    H5M_native_ud_t ud = {0};

    ud.rec = *(const H5M_native_rec_t *)record;
    return H5B2_insert(tree, &ud);
}

static int
test_alternate_index(hid_t fapl, unsigned depth, bool leaf_boundary)
{
    /* At 512 bytes, depth 0 fits 20 records and depth 1 fits fewer than 20.
     * The 5% merge threshold is one record at depth 0, but zero at depth 1.
     * With 80/38 at depth 1 or 85/40 at depth 0, split_nrec == 2 * merge_nrec + 1. */
    const H5B2_create_t layouts[] = {{H5M_BT2, 512, H5M_NATIVE_RECORD_SIZE, 90, 5},
                                     {H5M_BT2, 512, H5M_NATIVE_RECORD_SIZE, 90, 30},
                                     {H5M_BT2, 512, H5M_NATIVE_RECORD_SIZE, 80, 38},
                                     {H5M_BT2, 512, H5M_NATIVE_RECORD_SIZE, 85, 40}};
    const int           counts[]  = {18, 40, 250, 18};
    const unsigned      layout    = leaf_boundary ? 3 : depth;
    const int           nentries  = counts[layout];
    char                name[1024];
    hid_t               file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    H5O_loc_t          *loc;
    H5O_map_t          *info = NULL;
    H5B2_t             *old = NULL, *tree = NULL;
    haddr_t             old_addr, index_addr;
    hsize_t             count;
    H5B2_stat_t         stats;
    H5CX_node_t         ctx    = {{0}, NULL};
    bool                pushed = false;
    int                 key = 0, val = 10, out;
    herr_t              ret;

    if (leaf_boundary)
        TESTING("alternate map layout: defer leaf root collapse at the split threshold");
    else
        TESTING(depth ? "alternate map layout: grow root, reopen, merge and delete"
                      : "alternate map layout: reject growth to a zero merge threshold");
    if (H5CX_push(&ctx) < 0)
        TEST_ERROR;
    pushed = true;
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0 ||
        NULL == (loc = H5O_get_loc(map)) || H5AC_ignore_tags(loc->file) < 0 ||
        NULL == (info = H5O_msg_read(loc, H5O_MAP_ID, NULL)))
        TEST_ERROR;
    old_addr = info->index_addr;
    if (NULL == (old = H5B2_open(loc->file, old_addr, NULL)) ||
        NULL == (tree = H5B2_create(loc->file, &layouts[layout], NULL)) ||
        H5B2_iterate(old, insert_replacement_record, tree) < 0 || H5B2_get_nrec(tree, &count) < 0 ||
        count != 1 || H5B2_get_addr(tree, &info->index_addr) < 0 || H5B2_close(tree) < 0)
        TEST_ERROR;
    tree = NULL;
    if (H5B2_close(old) < 0)
        TEST_ERROR;
    old = NULL;
    if (H5O_msg_write(loc, H5O_MAP_ID, H5O_MSG_FLAG_FAIL_IF_UNKNOWN_ALWAYS, 0, info) < 0 ||
        H5B2_delete(loc->file, old_addr, NULL, NULL, NULL) < 0)
        TEST_ERROR;
    info = H5O_msg_free(H5O_MAP_ID, info);
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    map = file = H5I_INVALID_HID;

    if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 || (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
        !map_has_entries(map, 1))
        TEST_ERROR;
    for (key = 1; key < nentries; key++) {
        val = key + 10;
        if (H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0)
            TEST_ERROR;
    }
    if (depth == 0) {
        val = key + 10;
        H5E_BEGIN_TRY
        {
            ret = H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0)
            TEST_ERROR;
    }
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    map = file = H5I_INVALID_HID;

    if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 || (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
        NULL == (loc = H5O_get_loc(map)) || H5AC_ignore_tags(loc->file) < 0 ||
        NULL == (info = H5O_msg_read(loc, H5O_MAP_ID, NULL)) ||
        NULL == (tree = H5B2_open(loc->file, info->index_addr, NULL)) || H5B2_stat_info(tree, &stats) < 0 ||
        stats.depth != depth || stats.nrecords != (hsize_t)nentries || H5B2_close(tree) < 0)
        TEST_ERROR;
    tree       = NULL;
    index_addr = info->index_addr;
    info       = H5O_msg_free(H5O_MAP_ID, info);
    for (key = 0; key < nentries; key++)
        if (H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != key + 10)
            TEST_ERROR;
    for (key = 0; key < nentries; key++) {
        if (H5Mdelete(map, H5T_NATIVE_INT, &key, H5P_DEFAULT) < 0)
            TEST_ERROR;
        /* The first deletion leaves 17 records under an internal root; the
         * second can collapse it without ever forming an oversized leaf. */
        if (leaf_boundary && key < 2) {
            if (NULL == (tree = H5B2_open(loc->file, index_addr, NULL)) || H5B2_stat_info(tree, &stats) < 0 ||
                stats.depth != (key == 0 ? 1 : 0) || stats.nrecords != (hsize_t)(nentries - key - 1) ||
                H5B2_close(tree) < 0)
                TEST_ERROR;
            tree = NULL;
        }
        /* Check every intermediate root while shrinking the two-level tree. */
        if (depth == 2) {
            if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
                TEST_ERROR;
            map = file = H5I_INVALID_HID;
            if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 ||
                (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 || H5Mget_count(map, &count, H5P_DEFAULT) < 0 ||
                count != (hsize_t)(nentries - key - 1))
                TEST_ERROR;
        }
    }
    if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    map = file = H5I_INVALID_HID;
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 || (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
        !map_has_entries(map, 0) || H5Mclose(map) < 0 || H5Fclose(file) < 0 || H5CX_pop(false) < 0)
        TEST_ERROR;
    pushed = false;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        if (tree)
            H5B2_close(tree);
        if (old)
            H5B2_close(old);
        if (info)
            H5O_msg_free(H5O_MAP_ID, info);
        H5Mclose(map);
        H5Fclose(file);
        if (pushed)
            H5CX_pop(false);
    }
    H5E_END_TRY
    return 1;
}

/* Patch a checksum-valid header in a small sec2 file. The fixed lengths below
 * are for the prototype's default eight-byte addresses and lengths, no filters. */
static int
patch_storage(const char *name, const char *magic, size_t header_size, size_t offset, unsigned byte)
{
    FILE          *fp       = NULL;
    unsigned char *buf      = NULL;
    const size_t   capacity = 16384;
    size_t         len, pos;
    int            result = -1;
    uint32_t       checksum, old_checksum;
    const uint8_t *readp;
    uint8_t       *writep;

    if (NULL == (fp = fopen(name, "r+b")))
        return -1;
    if (NULL == (buf = malloc(capacity)))
        goto done;
    len = fread(buf, 1, capacity, fp);
    for (pos = 0; pos + header_size <= len; pos++)
        if (!memcmp(buf + pos, magic, 4))
            break;
    if (pos + header_size > len || offset >= header_size - 4)
        goto done;
    readp = buf + pos + header_size - 4;
    UINT32DECODE(readp, old_checksum);
    if (H5_checksum_metadata(buf + pos, header_size - 4, 0) != old_checksum)
        goto done;
    buf[pos + offset] = (unsigned char)byte;
    checksum          = H5_checksum_metadata(buf + pos, header_size - 4, 0);
    writep            = buf + pos + header_size - 4;
    UINT32ENCODE(writep, checksum);
    if (fseek(fp, 0, SEEK_SET) || fwrite(buf, 1, len, fp) != len)
        goto done;
    result = 0;
done:
    if (fclose(fp))
        result = -1;
    free(buf);
    return result;
}

static int
test_bad_storage(void)
{
    char  name[1024];
    hid_t fapl = H5I_INVALID_HID, file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    const struct {
        const char *field, *magic;
        size_t      length, offset;
        unsigned    byte;
        int         entries;
    } cases[]  = {{"old 20-byte record", "BTHD", 38, 10, 20, 1},
                  {"wrong index class", "BTHD", 38, 5, 0, 1},
                  {"256-byte node", "BTHD", 38, 7, 1, 1}, /* Replaces byte 1 of the 4096-byte node size. */
                  {"depth 17", "BTHD", 38, 12, 17, 1},
                  {"zero split percentage", "BTHD", 38, 14, 0, 1},
                  {"merge at half the split percentage", "BTHD", 38, 15, 50, 1},
                  {"root collapse needs an extra slot", "BTHD", 38, 15, 49, 1},
                  {"root above split threshold", "BTHD", 38, 14, 90, 154},
                  {"defined leaf root with zero total", "BTHD", 38, 26, 0, 1},
                  /* 171 entries give a depth-1 root with one separator. */
                  {"internal root total equal to separator count", "BTHD", 38, 26, 1, 171},
                  /* Six prefix bytes, one 24-byte record, two nine-byte child pointers, checksum. */
                  {"right child above leaf split threshold", "BTIN", 52, 47, 169, 171},
                  {"long heap ID", "FRHP", 146, 5, 32, 1}};
    int    val = 2;
    herr_t ret;

    TESTING("reject checksum-valid invalid B-tree layouts and heap ID width");
    if ((fapl = H5Pcreate(H5P_FILE_ACCESS)) < 0 || H5Pset_fapl_sec2(fapl) < 0 ||
        H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) < 0)
        TEST_ERROR;
    for (size_t i = 0; i < NELMTS(cases); i++) {
        bool bad_child = !strcmp(cases[i].magic, "BTIN");
        int  first_key = -1;

        /* A first put must materialize the index and heap before patching. */
        if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
            (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                             H5P_DEFAULT)) < 0)
            TEST_ERROR;
        for (int key = 0; key < cases[i].entries; key++)
            if (H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0)
                TEST_ERROR;
        if (bad_child) {
            iter_t  it  = {.stop_after = 1};
            hsize_t idx = 0;

            if (H5Miterate(map, &idx, H5T_NATIVE_INT, iter_cb, &it, H5P_DEFAULT) != 5 || it.nvisits != 1)
                TEST_ERROR;
            for (int key = 0; key < cases[i].entries; key++)
                if (it.seen[key]) {
                    first_key = key;
                    break;
                }
            if (first_key < 0)
                TEST_ERROR;
        }
        if (H5Mclose(map) < 0 || H5Fclose(file) < 0)
            TEST_ERROR;
        map = file = H5I_INVALID_HID;
        /* 520-byte nodes at 100/49 have split_nrec == max_nrec == 21,
         * and merge_nrec == 10. Only the temporary capacity check fails. */
        if (cases[i].byte == 49 &&
            (patch_storage(name, "BTHD", 38, 6, 8) < 0 || patch_storage(name, "BTHD", 38, 7, 2) < 0))
            TEST_ERROR;
        /* At 99%, a 4096-byte leaf splits at 168 records. The invalid child
         * count is above that threshold but still within physical capacity (170). */
        if (bad_child && patch_storage(name, "BTHD", 38, 14, 99) < 0)
            TEST_ERROR;
        /* The 4096-byte layout has max_nrec 170 and split_nrec 153 at 90%. */
        if (patch_storage(name, cases[i].magic, cases[i].length, cases[i].offset, cases[i].byte) < 0 ||
            (file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0)
            TEST_ERROR;
        H5E_BEGIN_TRY
        {
            map = H5Mopen(file, "m", H5P_DEFAULT);
        }
        H5E_END_TRY
        if (bad_child) {
            iter_t  it  = {.stop_after = 1};
            hsize_t idx = 0;
            herr_t  get_ret;
            int     out;

            /* Open validates the headers. Traversal must reject the root
             * before reading even the unmodified left child. */
            if (map < 0)
                TEST_ERROR;
            H5E_BEGIN_TRY
            {
                ret     = H5Miterate(map, &idx, H5T_NATIVE_INT, iter_cb, &it, H5P_DEFAULT);
                get_ret = H5Mget(map, H5T_NATIVE_INT, &first_key, H5T_NATIVE_INT, &out, H5P_DEFAULT);
            }
            H5E_END_TRY
            if (ret >= 0 || it.nvisits != 0 || get_ret >= 0 || H5Mclose(map) < 0)
                TEST_ERROR;
            map = H5I_INVALID_HID;
        }
        else if (map >= 0) {
            printf("    Accepted %s\n", cases[i].field);
            TEST_ERROR;
        }
        if (cases[i].offset == 26) {
            H5E_BEGIN_TRY
            {
                ret = H5Ocopy(file, "m", file, "bad_copy", H5P_DEFAULT, H5P_DEFAULT);
            }
            H5E_END_TRY
            if (ret >= 0 || H5Lexists(file, "bad_copy", H5P_DEFAULT) != 0)
                TEST_ERROR;
        }
        if (H5Fclose(file) < 0)
            TEST_ERROR;
        file = H5I_INVALID_HID;
    }
    if (remove(name) || H5Pclose(fapl) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(fapl);
    }
    H5E_END_TRY
    return 1;
}

static int
test_modes(hid_t input_fapl)
{
    char   name[1024];
    hid_t  fapl = H5I_INVALID_HID, file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    herr_t ret;
    bool   exists;
    int    key = 1;

    TESTING("SWMR rejected; exists propagates conversion errors");
    if ((fapl = H5Pcopy(input_fapl)) < 0 || H5Pset_fclose_degree(fapl, H5F_CLOSE_WEAK) < 0)
        TEST_ERROR;
    h5_fixname(FILENAME[0], fapl, name, sizeof(name));
    if ((file = H5Fcreate(name, H5F_ACC_TRUNC | H5F_ACC_SWMR_WRITE, H5P_DEFAULT, fapl)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (map >= 0 || H5Fclose(file) < 0 || (file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Mexists(map, H5T_STD_REF_OBJ, &key, &exists, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0 || H5Mclose(map) < 0 || H5Fclose(file) < 0 ||
        (file = H5Fopen(name, H5F_ACC_RDONLY | H5F_ACC_SWMR_READ, fapl)) < 0)
        TEST_ERROR;
    map = H5I_INVALID_HID;
    H5E_BEGIN_TRY
    {
        map = H5Mopen(file, "m", H5P_DEFAULT);
    }
    H5E_END_TRY
    if (map >= 0 || H5Fclose(file) < 0 || H5Pclose(fapl) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(fapl);
    }
    H5E_END_TRY
    return 1;
}

/* Force identifier registration to fail after the connector returns a map.
 * Restore the ID class immediately after each call, including failing calls. */
static int
test_register_failure(hid_t fapl)
{
    char              name[1024];
    hid_t             file = H5I_INVALID_HID, map = H5I_INVALID_HID, result;
    H5F_t            *native_file;
    H5VL_connector_t *connector;
    int64_t           connector_refs;
    unsigned          init_count;
    unsigned          nopen;
    hsize_t           count;

    TESTING("map registration failure closes the map, not its file location");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "existing", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                         H5P_DEFAULT)) < 0)
        TEST_ERROR;
    native_file    = H5VL_object(file);
    nopen          = H5F_NOPEN_OBJS(native_file);
    connector      = H5VL_OBJ_CONNECTOR(H5VL_vol_object(file));
    connector_refs = connector->nrefs;
    init_count     = H5I_type_info_array_g[H5I_MAP]->init_count;
    for (unsigned operation = 0; operation < 3; operation++) {
        H5I_type_info_array_g[H5I_MAP]->init_count = 0;
        H5E_BEGIN_TRY
        {
            if (operation == 0)
                result = H5Mcreate(file, "new", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                                   H5P_DEFAULT);
            else if (operation == 1)
                result = H5Mcreate_anon(file, H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT);
            else
                result = H5Mopen(file, "existing", H5P_DEFAULT);
        }
        H5E_END_TRY
        H5I_type_info_array_g[H5I_MAP]->init_count = init_count;
        if (result >= 0 || H5Iis_valid(file) <= 0 || H5F_NOPEN_OBJS(native_file) != nopen ||
            connector->nrefs != connector_refs || H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 0)
            TEST_ERROR;
    }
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

/* Generic object opens must also release a map if ID registration fails. */
static int
test_generic_register_failure(hid_t fapl)
{
    char              name[1024];
    hid_t             file = H5I_INVALID_HID, map = H5I_INVALID_HID, result;
    H5O_info2_t       info;
    H5F_t            *native_file;
    H5VL_connector_t *connector;
    int64_t           connector_refs;
    unsigned          init_count, nopen;
    hsize_t           count;

    TESTING("generic map open registration failures release native handles");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        H5Oget_info3(map, &info, H5O_INFO_BASIC) < 0 || H5Mclose(map) < 0)
        TEST_ERROR;
    map            = H5I_INVALID_HID;
    native_file    = H5VL_object(file);
    nopen          = H5F_NOPEN_OBJS(native_file);
    connector      = H5VL_OBJ_CONNECTOR(H5VL_vol_object(file));
    connector_refs = connector->nrefs;
    init_count     = H5I_type_info_array_g[H5I_MAP]->init_count;
    for (unsigned operation = 0; operation < 3; operation++) {
        H5I_type_info_array_g[H5I_MAP]->init_count = 0;
        H5E_BEGIN_TRY
        {
            if (operation == 0)
                result = H5Oopen(file, "m", H5P_DEFAULT);
            else if (operation == 1)
                result = H5Oopen_by_idx(file, ".", H5_INDEX_NAME, H5_ITER_INC, 0, H5P_DEFAULT);
            else
                result = H5Oopen_by_token(file, info.token);
        }
        H5E_END_TRY
        H5I_type_info_array_g[H5I_MAP]->init_count = init_count;
        if (result >= 0) {
            map = result;
            TEST_ERROR;
        }
        if (H5F_NOPEN_OBJS(native_file) != nopen || connector->nrefs != connector_refs)
            TEST_ERROR;
        /* Each generic path must still work after the failed registration. */
        if (operation == 0)
            map = H5Oopen(file, "m", H5P_DEFAULT);
        else if (operation == 1)
            map = H5Oopen_by_idx(file, ".", H5_INDEX_NAME, H5_ITER_INC, 0, H5P_DEFAULT);
        else
            map = H5Oopen_by_token(file, info.token);
        if (map < 0 || H5Iget_type(map) != H5I_MAP || H5Mget_count(map, &count, H5P_DEFAULT) < 0 ||
            count != 0 || H5Oclose(map) < 0)
            TEST_ERROR;
        map = H5I_INVALID_HID;
        if (H5F_NOPEN_OBJS(native_file) != nopen || connector->nrefs != connector_refs)
            TEST_ERROR;
    }
    if (H5Ldelete(file, "m", H5P_DEFAULT) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Oclose(map);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* Remove the destination group's info message so insertion fails after the
 * map was created. Restore it before checking that no open map was leaked. */
static int
test_link_failure(hid_t fapl)
{
    char        name[1024];
    hid_t       file = H5I_INVALID_HID, group = H5I_INVALID_HID, map = H5I_INVALID_HID;
    H5F_t      *native_file = NULL;
    H5O_loc_t  *group_loc   = NULL;
    H5O_ginfo_t ginfo;
    H5CX_node_t api_ctx = {{0}, NULL};
    bool        pushed = false, removed = false;
    unsigned    nopen;

    TESTING("failed link insertion releases the newly created map");
    if (H5CX_push(&api_ctx) < 0)
        TEST_ERROR;
    pushed = true;
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (group = H5Gcreate2(file, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0 ||
        NULL == (native_file = H5VL_object(file)) || NULL == (group_loc = H5O_get_loc(group)) ||
        H5AC_ignore_tags(native_file) < 0 || NULL == H5O_msg_read(group_loc, H5O_GINFO_ID, &ginfo))
        TEST_ERROR;
    nopen = H5F_NOPEN_OBJS(native_file);
    for (unsigned i = 0; i < 3; i++) {
        if (H5O_msg_remove(group_loc, H5O_GINFO_ID, H5O_ALL, false) < 0)
            TEST_ERROR;
        removed = true;
        H5E_BEGIN_TRY
        {
            map =
                H5Mcreate(group, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (H5O_msg_create(group_loc, H5O_GINFO_ID, H5O_MSG_FLAG_CONSTANT, 0, &ginfo) < 0)
            TEST_ERROR;
        removed = false;
        if (map >= 0 || H5F_NOPEN_OBJS(native_file) != nopen || H5Lexists(group, "m", H5P_DEFAULT) != 0)
            TEST_ERROR;
    }
    if ((map = H5Mcreate(group, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        H5Mclose(map) < 0 || H5Gclose(group) < 0 || H5Fclose(file) < 0 || H5CX_pop(false) < 0)
        TEST_ERROR;
    pushed = false;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        if (removed)
            H5O_msg_create(group_loc, H5O_GINFO_ID, H5O_MSG_FLAG_CONSTANT, 0, &ginfo);
        H5Mclose(map);
        H5Gclose(group);
        H5Fclose(file);
        if (pushed)
            H5CX_pop(false);
    }
    H5E_END_TRY
    return 1;
}
/* These bytes must survive copying without conversion, including collisions,
 * trailing string bytes, signed zero, and distinct NaN payloads. */
static void
copy_key(unsigned which, unsigned index, unsigned char *key, size_t size)
{
    static const unsigned char strings[4][12] = {
        COLLISION_KEY_0, COLLISION_KEY_1, {'a', 0, 'x'}, {'a', 0, 'y'}};
    static const unsigned char floats[4][8] = {{0, 0, 0, 0, 0, 0, 0, 0},
                                               {0x80, 0, 0, 0, 0, 0, 0, 0},
                                               {0x7f, 0xf8, 0, 0, 0, 0, 0, 1},
                                               {0x7f, 0xf8, 0, 0, 0, 0, 0, 2}};
    memset(key, 0, size);
    if (which == 4)
        memcpy(key, strings[index], size);
    else if (which == 5)
        memcpy(key, floats[index], size);
    else {
        key[size - 1] = (unsigned char)index;
        if (size > 1)
            key[size - 2] = (unsigned char)(index >> 8);
    }
}

static int
test_copy_storage(hid_t fapl)
{
    char  name[1024], dest_name[1024], attr_name[32];
    hid_t file = H5I_INVALID_HID, dest = H5I_INVALID_HID, map = H5I_INVALID_HID;
    hid_t local = H5I_INVALID_HID, copied = H5I_INVALID_HID, kt = H5I_INVALID_HID, vt = H5I_INVALID_HID;
    hid_t text = H5I_INVALID_HID, huge = H5I_INVALID_HID, fcpl = H5I_INVALID_HID;
    hid_t space = H5I_INVALID_HID, attr = H5I_INVALID_HID, ocpl = H5I_INVALID_HID;
    unsigned char  key[12], *value = NULL, *out = NULL;
    hsize_t        count;
    herr_t         ret;
    int            nattrs, av, read_av;
    hid_t          key_types[6], val_types[6];
    const unsigned counts[6] = {0, 5, N_BIG, 20, 4, 4};

    TESTING("H5Ocopy: independent storage, exact bytes, heap classes and address widths");
    if ((text = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(text, sizeof(key)) < 0 ||
        (huge = huge_str_type()) < 0 || (fcpl = H5Pcreate(H5P_FILE_CREATE)) < 0 ||
        H5Pset_sizes(fcpl, 4, 8) < 0 || (space = H5Screate(H5S_SCALAR)) < 0 ||
        (ocpl = H5Pcreate(H5P_OBJECT_COPY)) < 0 || H5Pset_copy_object(ocpl, H5O_COPY_WITHOUT_ATTR_FLAG) < 0 ||
        NULL == (value = malloc(HUGE_LEN)) || NULL == (out = malloc(HUGE_LEN)))
        TEST_ERROR;
    key_types[0] = key_types[2] = key_types[3] = H5T_STD_I64BE;
    key_types[1]                               = H5T_STD_U8LE;
    key_types[4]                               = text;
    key_types[5]                               = H5T_IEEE_F64BE;
    val_types[0] = val_types[2] = H5T_IEEE_F64BE;
    val_types[1]                = H5T_STD_U8LE;
    val_types[3]                = huge;
    val_types[4]                = H5T_STD_I32BE;
    val_types[5]                = H5T_STD_B64BE;
    h5_fixname(FILENAME[1], fapl, dest_name, sizeof(dest_name));
    for (unsigned c = 0; c < 6; c++) {
        size_t ks = H5Tget_size(key_types[c]), vs = H5Tget_size(val_types[c]);
        if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
            (dest = H5Fcreate(dest_name, H5F_ACC_TRUNC, fcpl, fapl)) < 0 ||
            (map = H5Mcreate(file, "m", key_types[c], val_types[c], H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
                0)
            TEST_ERROR;
        for (unsigned i = 0; i < counts[c]; i++) {
            copy_key(c, i, key, ks);
            memset(value, (int)(i % 251 + 1), vs);
            if (H5Mput(map, key_types[c], key, val_types[c], value, H5P_DEFAULT) < 0)
                TEST_ERROR;
        }
        nattrs = c == 2 ? 12 : 1; /* Exercise both compact and dense attributes. */
        for (av = 0; av < nattrs; av++) {
            snprintf(attr_name, sizeof(attr_name), "attr%d", av);
            if ((attr = H5Acreate2(map, attr_name, H5T_STD_I32BE, space, H5P_DEFAULT, H5P_DEFAULT)) < 0 ||
                H5Awrite(attr, H5T_NATIVE_INT, &av) < 0 || H5Aclose(attr) < 0)
                TEST_ERROR;
            attr = H5I_INVALID_HID;
        }
        /* Copy a live map, then copy a closed map from a read-only file. */
        if (H5Ocopy(file, "m", file, "local", H5P_DEFAULT, H5P_DEFAULT) < 0 || H5Mclose(map) < 0 ||
            H5Fclose(file) < 0)
            TEST_ERROR;
        map = file = H5I_INVALID_HID;
        if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 ||
            H5Ocopy(file, "m", dest, "cross", H5P_DEFAULT, H5P_DEFAULT) < 0 ||
            H5Ocopy(file, "m", dest, "noattr", ocpl, H5P_DEFAULT) < 0 || H5Fclose(file) < 0 ||
            H5Fclose(dest) < 0)
            TEST_ERROR;
        file = dest = H5I_INVALID_HID;
        if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 ||
            (dest = H5Fopen(dest_name, H5F_ACC_RDWR, fapl)) < 0 ||
            (map = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
            (local = H5Mopen(file, "local", H5P_DEFAULT)) < 0 ||
            (copied = H5Mopen(dest, "cross", H5P_DEFAULT)) < 0 || (kt = H5Mget_key_type(copied)) < 0 ||
            (vt = H5Mget_val_type(copied)) < 0 || H5Tequal(kt, key_types[c]) <= 0 ||
            H5Tequal(vt, val_types[c]) <= 0 || H5Tclose(kt) < 0 || H5Tclose(vt) < 0)
            TEST_ERROR;
        kt = vt = H5I_INVALID_HID;
        if (H5Mget_count(copied, &count, H5P_DEFAULT) < 0 || count != counts[c] ||
            H5Mget_count(local, &count, H5P_DEFAULT) < 0 || count != counts[c] ||
            H5Aexists_by_name(dest, "noattr", "attr0", H5P_DEFAULT) != 0)
            TEST_ERROR;
        for (unsigned i = 0; i < counts[c]; i++) {
            copy_key(c, i, key, ks);
            memset(value, (int)(i % 251 + 1), vs);
            if (H5Mget(copied, key_types[c], key, val_types[c], out, H5P_DEFAULT) < 0 ||
                memcmp(value, out, vs) ||
                H5Mget(local, key_types[c], key, val_types[c], out, H5P_DEFAULT) < 0 ||
                memcmp(value, out, vs))
                TEST_ERROR;
        }
        for (av = 0; av < nattrs; av++) {
            snprintf(attr_name, sizeof(attr_name), "attr%d", av);
            if ((attr = H5Aopen(copied, attr_name, H5P_DEFAULT)) < 0 ||
                H5Aread(attr, H5T_NATIVE_INT, &read_av) < 0 || read_av != av || H5Aclose(attr) < 0)
                TEST_ERROR;
            attr = H5I_INVALID_HID;
        }
        H5E_BEGIN_TRY
        {
            ret = H5Ocopy(file, "m", dest, "cross", H5P_DEFAULT, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0)
            TEST_ERROR;
        copy_key(c, 0, key, ks);
        memset(value, 0x5a, vs);
        if (H5Mput(local, key_types[c], key, val_types[c], value, H5P_DEFAULT) < 0 ||
            H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != counts[c] ||
            H5Mget_count(copied, &count, H5P_DEFAULT) < 0 || count != counts[c])
            TEST_ERROR;
        if (counts[c]) {
            memset(value, 1, vs);
            if (H5Mget(map, key_types[c], key, val_types[c], out, H5P_DEFAULT) < 0 ||
                memcmp(value, out, vs) ||
                H5Mget(copied, key_types[c], key, val_types[c], out, H5P_DEFAULT) < 0 ||
                memcmp(value, out, vs) || H5Mdelete(copied, key_types[c], key, H5P_DEFAULT) < 0 ||
                H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != counts[c])
                TEST_ERROR;
        }
        /* Remove both source objects, then reopen and use the independent copy. */
        if (H5Mclose(local) < 0 || H5Mclose(map) < 0 || H5Ldelete(file, "m", H5P_DEFAULT) < 0 ||
            H5Ldelete(file, "local", H5P_DEFAULT) < 0 || H5Fclose(file) < 0 || H5Mclose(copied) < 0 ||
            H5Fclose(dest) < 0)
            TEST_ERROR;
        local = map = file = copied = dest = H5I_INVALID_HID;
        if ((dest = H5Fopen(dest_name, H5F_ACC_RDWR, fapl)) < 0 ||
            (copied = H5Mopen(dest, "cross", H5P_DEFAULT)) < 0 ||
            H5Mget_count(copied, &count, H5P_DEFAULT) < 0 || count != (counts[c] ? counts[c] - 1 : 0) ||
            H5Mput(copied, key_types[c], key, val_types[c], value, H5P_DEFAULT) < 0 || H5Mclose(copied) < 0 ||
            H5Ldelete(dest, "cross", H5P_DEFAULT) < 0 || H5Ldelete(dest, "noattr", H5P_DEFAULT) < 0 ||
            H5Fclose(dest) < 0)
            TEST_ERROR;
        copied = dest = H5I_INVALID_HID;
    }
    if (H5Pclose(ocpl) < 0 || H5Sclose(space) < 0 || H5Pclose(fcpl) < 0 || H5Tclose(text) < 0 ||
        H5Tclose(huge) < 0)
        TEST_ERROR;
    free(value);
    free(out);
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Aclose(attr);
        H5Sclose(space);
        H5Pclose(ocpl);
        H5Pclose(fcpl);
        H5Tclose(kt);
        H5Tclose(vt);
        H5Tclose(text);
        H5Tclose(huge);
        H5Mclose(local);
        H5Mclose(map);
        H5Mclose(copied);
        H5Fclose(file);
        H5Fclose(dest);
    }
    H5E_END_TRY
    free(value);
    free(out);
    return 1;
}

static int
test_copy_groups(hid_t fapl)
{
    char        name[1024];
    hid_t       file = H5I_INVALID_HID, group = H5I_INVALID_HID, map = H5I_INVALID_HID;
    hid_t       cp = H5I_INVALID_HID;
    H5O_info2_t first, second, source;
    H5G_info_t  gi;
    int         key = 3, value = 9, out = 0, cmp;

    TESTING("H5Ocopy: group hierarchy, map hard-link aliases and shallow limits");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (group = H5Gcreate2(file, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0 || H5Gclose(group) < 0 ||
        (group = H5Gcreate2(file, "g/deep", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0 ||
        H5Gclose(group) < 0 ||
        (map = H5Mcreate(file, "g/m", H5T_STD_I32BE, H5T_STD_I32LE, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &value, H5P_DEFAULT) < 0 || H5Mclose(map) < 0 ||
        H5Lcreate_hard(file, "g/m", file, "g/alias", H5P_DEFAULT, H5P_DEFAULT) < 0 ||
        H5Lcreate_hard(file, "g/m", file, "g/deep/m", H5P_DEFAULT, H5P_DEFAULT) < 0 ||
        H5Ocopy(file, "g", file, "full", H5P_DEFAULT, H5P_DEFAULT) < 0 ||
        (cp = H5Pcreate(H5P_OBJECT_COPY)) < 0 ||
        H5Pset_copy_object(cp, H5O_COPY_SHALLOW_HIERARCHY_FLAG) < 0 ||
        H5Ocopy(file, "g", file, "shallow", cp, H5P_DEFAULT) < 0 || H5Pclose(cp) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    cp = map = group = file = H5I_INVALID_HID;
    if ((file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 ||
        H5Oget_info_by_name3(file, "full/m", &first, H5O_INFO_BASIC, H5P_DEFAULT) < 0 ||
        H5Oget_info_by_name3(file, "full/deep/m", &second, H5O_INFO_BASIC, H5P_DEFAULT) < 0 ||
        H5Otoken_cmp(file, &first.token, &second.token, &cmp) < 0 || cmp != 0 ||
        H5Oget_info_by_name3(file, "full/alias", &second, H5O_INFO_BASIC, H5P_DEFAULT) < 0 ||
        H5Otoken_cmp(file, &first.token, &second.token, &cmp) < 0 || cmp != 0 || first.rc != 3 ||
        H5Oget_info_by_name3(file, "g/m", &source, H5O_INFO_BASIC, H5P_DEFAULT) < 0 ||
        H5Otoken_cmp(file, &first.token, &source.token, &cmp) < 0 || cmp == 0 ||
        H5Gget_info_by_name(file, "shallow/deep", &gi, H5P_DEFAULT) < 0 || gi.nlinks != 0 ||
        (map = H5Mopen(file, "shallow/m", H5P_DEFAULT)) < 0 ||
        H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != value ||
        H5Mclose(map) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Gclose(group);
        H5Pclose(cp);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

static int
test_copy_failure(hid_t fapl)
{
    char        name[1024], dest_name[1024];
    hid_t       file = H5I_INVALID_HID, dest = H5I_INVALID_HID, map = H5I_INVALID_HID;
    hid_t       restricted = H5I_INVALID_HID;
    H5O_map_t  *info       = NULL;
    H5O_loc_t  *oloc       = NULL;
    H5CX_node_t ctx        = {{0}, NULL};
    bool        pushed = false, extra = false;
    hsize_t     size;
    hssize_t    free_space, baseline = -1, used;
    herr_t      ret;
    int         key = 1, value = 2, out = 0;

    TESTING("H5Ocopy: rollback after relocation and rejected destination modes");
    if (H5CX_push(&ctx) < 0)
        TEST_ERROR;
    pushed = true;
    h5_fixname(FILENAME[1], fapl, dest_name, sizeof(dest_name));
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (dest = H5Fcreate(dest_name, H5F_ACC_TRUNC, H5P_DEFAULT, fapl)) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &value, H5P_DEFAULT) < 0 ||
        NULL == (oloc = H5O_get_loc(map)) || H5AC_ignore_tags(oloc->file) < 0 ||
        NULL == (info = H5O_msg_read(oloc, H5O_MAP_ID, NULL)))
        TEST_ERROR;

    for (unsigned phase = 0; phase < 2; phase++) {
        /* A second, deliberately invalid message fails after the first message
         * has copied its storage but before the destination header is allocated. */
        if (phase == 1) {
            info->index_addr = info->heap_addr; /* Invalid B-tree signature, not an undefined address. */
            if (H5O_msg_create(oloc, H5O_MAP_ID, H5O_MSG_FLAG_FAIL_IF_UNKNOWN_ALWAYS, 0, info) < 0)
                TEST_ERROR;
            extra = true;
        }
        baseline = -1;
        for (unsigned attempt = 0; attempt < 4; attempt++) {
            H5E_BEGIN_TRY
            {
                ret = H5Ocopy(file, "m", dest, phase ? "failed" : "missing/failed", H5P_DEFAULT, H5P_DEFAULT);
            }
            H5E_END_TRY
            if (ret >= 0 || H5Lexists(dest, "failed", H5P_DEFAULT) != 0 ||
                H5Lexists(dest, "missing", H5P_DEFAULT) != 0 ||
                H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != value ||
                H5Fflush(dest, H5F_SCOPE_LOCAL) < 0 || H5Fget_filesize(dest, &size) < 0 ||
                (free_space = H5Fget_freespace(dest)) < 0)
                TEST_ERROR;
            used = (hssize_t)size - free_space;
            if (attempt == 0)
                baseline = used;
            else if (used != baseline)
                TEST_ERROR;
        }
        if (extra) {
            if (H5O_msg_remove(oloc, H5O_MAP_ID, 1, false) < 0)
                TEST_ERROR;
            extra = false;
        }
    }
    info = H5O_msg_free(H5O_MAP_ID, info);
    if (H5Fclose(dest) < 0 || (dest = H5Fopen(dest_name, H5F_ACC_RDONLY, fapl)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Ocopy(file, "m", dest, "readonly", H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0 || H5Lexists(dest, "readonly", H5P_DEFAULT) != 0 || H5Fclose(dest) < 0 ||
        (restricted = H5Pcopy(fapl)) < 0 ||
        H5Pset_libver_bounds(restricted, H5F_LIBVER_EARLIEST, H5F_LIBVER_V18) < 0 ||
        (dest = H5Fcreate(dest_name, H5F_ACC_TRUNC, H5P_DEFAULT, restricted)) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Ocopy(file, "m", dest, "old", H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0 || H5Lexists(dest, "old", H5P_DEFAULT) != 0 || H5Fclose(dest) < 0 ||
        H5Pset_libver_bounds(restricted, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) < 0 ||
        H5Pset_fclose_degree(restricted, H5F_CLOSE_STRONG) < 0 ||
        (dest = H5Fcreate(dest_name, H5F_ACC_TRUNC, H5P_DEFAULT, restricted)) < 0)
        TEST_ERROR;
    if (H5Ocopy(file, "m", dest, "strong", H5P_DEFAULT, H5P_DEFAULT) < 0 ||
        H5Lexists(dest, "strong", H5P_DEFAULT) != 1 || H5Fclose(dest) < 0 || H5Pclose(restricted) < 0 ||
        H5Mclose(map) < 0 || H5Fclose(file) < 0 || H5CX_pop(false) < 0)
        TEST_ERROR;
    pushed = false;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        if (extra)
            H5O_msg_remove(oloc, H5O_MAP_ID, 1, false);
        if (info)
            H5O_msg_free(H5O_MAP_ID, info);
        H5Mclose(map);
        H5Fclose(file);
        H5Fclose(dest);
        H5Pclose(restricted);
        if (pushed)
            H5CX_pop(false);
    }
    H5E_END_TRY
    return 1;
}

/* ---- file-wide object enumeration ---- */
static int
test_enumerate(hid_t fapl)
{
    char    name[1024];
    hid_t   file = H5I_INVALID_HID, map = H5I_INVALID_HID, map2 = H5I_INVALID_HID;
    hid_t   ids[4] = {H5I_INVALID_HID, H5I_INVALID_HID, H5I_INVALID_HID, H5I_INVALID_HID};
    ssize_t n;

    TESTING("H5Fget_obj_count/ids report open maps");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        (map2 = H5Mopen(file, "m", H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if (H5Fget_obj_count(file, H5F_OBJ_MAP) != 2 ||
        H5Fget_obj_count(file, H5F_OBJ_MAP | H5F_OBJ_LOCAL) != 2 ||
        H5Fget_obj_count(file, H5F_OBJ_ALL) != 3 || H5Fget_obj_count(file, H5F_OBJ_ALL & ~H5F_OBJ_MAP) != 1 ||
        H5Fget_obj_count((hid_t)H5F_OBJ_ALL, H5F_OBJ_MAP) != 2 ||
        H5Fget_obj_count((hid_t)0x001fu, H5F_OBJ_MAP) != 2) /* pre-map H5F_OBJ_ALL sentinel */
        TEST_ERROR;
    if ((n = H5Fget_obj_ids(file, H5F_OBJ_MAP, 4, ids)) != 2 || H5Iget_type(ids[0]) != H5I_MAP ||
        H5Iget_type(ids[1]) != H5I_MAP || ids[0] == ids[1])
        TEST_ERROR;
    if (H5Fget_obj_ids((hid_t)H5F_OBJ_ALL, H5F_OBJ_MAP, 4, ids) != 2 ||
        H5Fget_obj_ids((hid_t)0x001fu, H5F_OBJ_MAP, 4, ids) != 2 ||
        H5Fget_obj_ids(file, H5F_OBJ_MAP, 1, ids) != 1)
        TEST_ERROR;
    if (H5Mclose(map2) < 0 || H5Fget_obj_count(file, H5F_OBJ_MAP) != 1 || H5Mclose(map) < 0 ||
        H5Fget_obj_count(file, H5F_OBJ_MAP) != 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map2);
        H5Mclose(map);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- SWMR is refused while a map is open ---- */
static int
test_swmr_open_map(hid_t input_fapl)
{
    char     name[1024];
    hid_t    fapl = H5I_INVALID_HID, file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    unsigned intent = 0;
    herr_t   ret;
    hsize_t  count;
    int      k = 1, v = 2, out = 0;

    TESTING("H5Fstart_swmr_write fails cleanly with an open map");
    if ((fapl = H5Pcopy(input_fapl)) < 0 || H5Pset_fclose_degree(fapl, H5F_CLOSE_SEMI) < 0 ||
        (file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        H5Mput(map, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        ret = H5Fstart_swmr_write(file);
    }
    H5E_END_TRY
    if (ret >= 0)
        TEST_ERROR;
    /* The failure must not enable SWMR or disturb the open map. */
    if (H5Fget_intent(file, &intent) < 0 || (intent & H5F_ACC_SWMR_WRITE) || H5Iis_valid(map) <= 0 ||
        H5Fget_obj_count(file, H5F_OBJ_MAP) != 1 ||
        H5Mget(map, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != v ||
        H5Mget_count(map, &count, H5P_DEFAULT) < 0 || count != 1)
        TEST_ERROR;
    if (H5Mclose(map) < 0)
        TEST_ERROR;
    map = H5I_INVALID_HID;
    if (H5Fstart_swmr_write(file) < 0 || H5Fget_intent(file, &intent) < 0 || !(intent & H5F_ACC_SWMR_WRITE))
        TEST_ERROR;
    if (H5Fclose(file) < 0 || H5Pclose(fapl) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(fapl);
    }
    H5E_END_TRY
    return 1;
}

/* ---- a non-native connector's maps are never treated as native maps ---- */

/* Deliberately not an H5M_native_t: native code that dereferences it crashes. */
static unsigned char fake_obj_g[256];
static unsigned      fake_map_created_g, fake_map_closed_g, fake_file_closed_g;

static void *
fake_file_create(const char H5_ATTR_UNUSED *name, unsigned H5_ATTR_UNUSED flags, hid_t H5_ATTR_UNUSED fcpl,
                 hid_t H5_ATTR_UNUSED fapl, hid_t H5_ATTR_UNUSED dxpl, void H5_ATTR_UNUSED **req)
{
    return fake_obj_g;
}

static herr_t
fake_file_close(void H5_ATTR_UNUSED *file, hid_t H5_ATTR_UNUSED dxpl, void H5_ATTR_UNUSED **req)
{
    fake_file_closed_g++;
    return 0;
}

static herr_t fake_get_conn_cls(void *obj, H5VL_get_conn_lvl_t lvl, const H5VL_class_t **conn_cls);

static herr_t
fake_opt_query(void H5_ATTR_UNUSED *obj, H5VL_subclass_t H5_ATTR_UNUSED subcls, int H5_ATTR_UNUSED opt_type,
               uint64_t *flags)
{
    *flags = 0;
    return 0;
}

static herr_t
fake_map_optional(void H5_ATTR_UNUSED *obj, H5VL_optional_args_t *args, hid_t H5_ATTR_UNUSED dxpl,
                  void H5_ATTR_UNUSED **req)
{
    if (args->op_type == H5VL_MAP_CREATE) {
        ((H5VL_map_args_t *)args->args)->create.map = fake_obj_g;
        fake_map_created_g++;
        return 0;
    }
    if (args->op_type == H5VL_MAP_CLOSE) {
        fake_map_closed_g++;
        return 0;
    }
    return -1;
}

static const H5VL_class_t fake_map_vol_g = {
    .version        = H5VL_VERSION,
    .value          = (H5VL_class_value_t)571,
    .name           = "fake_map_vol",
    .file_cls       = {.create = fake_file_create, .close = fake_file_close},
    .introspect_cls = {.get_conn_cls = fake_get_conn_cls, .opt_query = fake_opt_query},
    .optional       = fake_map_optional,
};

static herr_t
fake_get_conn_cls(void H5_ATTR_UNUSED *obj, H5VL_get_conn_lvl_t H5_ATTR_UNUSED lvl,
                  const H5VL_class_t **conn_cls)
{
    *conn_cls = &fake_map_vol_g;
    return 0;
}

static int
test_foreign_maps(hid_t input_fapl)
{
    char          name[1024], path[64];
    hid_t         fapl = H5I_INVALID_HID, fake_fapl = H5I_INVALID_HID, vol_id = H5I_INVALID_HID;
    hid_t         file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    hid_t         fake_file = H5I_INVALID_HID, fake_map = H5I_INVALID_HID;
    hid_t         ids[4] = {H5I_INVALID_HID, H5I_INVALID_HID, H5I_INVALID_HID, H5I_INVALID_HID};
    unsigned char expected[sizeof(fake_obj_g)];

    TESTING("maps of a non-native VOL connector are ignored by native enumeration, rename and close");
    memset(fake_obj_g, 0xA5, sizeof(fake_obj_g));
    memset(expected, 0xA5, sizeof(expected));
    fake_map_created_g = fake_map_closed_g = fake_file_closed_g = 0;

    if ((fapl = H5Pcopy(input_fapl)) < 0 || H5Pset_fclose_degree(fapl, H5F_CLOSE_STRONG) < 0 ||
        (vol_id = H5VLregister_connector(&fake_map_vol_g, H5P_DEFAULT)) < 0 ||
        (fake_fapl = H5Pcreate(H5P_FILE_ACCESS)) < 0 || H5Pset_vol(fake_fapl, vol_id, NULL) < 0)
        TEST_ERROR;
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0 ||
        (fake_file = H5Fcreate("fake_map_file", H5F_ACC_TRUNC, H5P_DEFAULT, fake_fapl)) < 0 ||
        (fake_map = H5Mcreate(fake_file, "fm", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                              H5P_DEFAULT)) < 0 ||
        fake_map_created_g != 1 || H5Iget_type(fake_map) != H5I_MAP)
        TEST_ERROR;

    /* Only the native map is attributed to the native file. */
    if (H5Fget_obj_count(file, H5F_OBJ_MAP) != 1 || H5Fget_obj_count(file, H5F_OBJ_ALL) != 2 ||
        H5Fget_obj_ids(file, H5F_OBJ_MAP, 4, ids) != 1 || ids[0] != map)
        TEST_ERROR;

    /* Renaming a link walks every map ID; it must skip the foreign one. */
    if (H5Lmove(file, "m", file, "renamed", H5P_DEFAULT, H5P_DEFAULT) < 0 ||
        H5Iget_name(map, path, sizeof(path)) < 0 || strcmp(path, "/renamed") ||
        memcmp(fake_obj_g, expected, sizeof(expected)))
        TEST_ERROR;

    /* Strong close takes the native map with it and leaves the foreign one alone. */
    if (H5Fclose(file) < 0)
        TEST_ERROR;
    file = H5I_INVALID_HID;
    if (H5Iis_valid(map) != 0 || H5Iis_valid(fake_map) <= 0 || fake_map_closed_g != 0 ||
        memcmp(fake_obj_g, expected, sizeof(expected)))
        TEST_ERROR;
    map = H5I_INVALID_HID;
    if (H5Mclose(fake_map) < 0 || fake_map_closed_g != 1 || H5Fclose(fake_file) < 0 ||
        fake_file_closed_g != 1)
        TEST_ERROR;
    fake_map = fake_file = H5I_INVALID_HID;
    if (H5Pclose(fake_fapl) < 0 || H5VLunregister_connector(vol_id) < 0 || H5Pclose(fapl) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(fake_map);
        H5Fclose(fake_file);
        H5Mclose(map);
        H5Fclose(file);
        H5Pclose(fake_fapl);
        H5VLunregister_connector(vol_id);
        H5Pclose(fapl);
    }
    H5E_END_TRY
    return 1;
}

/* ---- capability flags and optional-operation queries ---- */
static int
test_capabilities(hid_t fapl)
{
    char             name[1024];
    hid_t            file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    uint64_t         caps = 0, flags;
    int              failed;
    int              op_val = -1;
    herr_t           ret;
    static const int known[] = {H5VL_MAP_CREATE, H5VL_MAP_OPEN, H5VL_MAP_GET_VAL,  H5VL_MAP_EXISTS,
                                H5VL_MAP_PUT,    H5VL_MAP_GET,  H5VL_MAP_SPECIFIC, H5VL_MAP_CLOSE};

    TESTING("native connector reports map capabilities and optional operation queries");
    if (H5Pget_vol_cap_flags(fapl, &caps) < 0 || !(caps & H5VL_CAP_FLAG_NATIVE_FILES) ||
        (caps & (H5VL_CAP_FLAG_MAP_BASIC | H5VL_CAP_FLAG_MAP_MORE)) !=
            (H5VL_CAP_FLAG_MAP_BASIC | H5VL_CAP_FLAG_MAP_MORE))
        TEST_ERROR;
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) <
            0)
        TEST_ERROR;
    /* Every defined map operation is supported, queried through a file and through a map */
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        flags = 0;
        if (H5VLquery_optional(file, H5VL_SUBCLS_MAP, known[i], &flags) < 0 ||
            !(flags & H5VL_OPT_QUERY_SUPPORTED))
            TEST_ERROR;
        flags = 0;
        if (H5VLquery_optional(map, H5VL_SUBCLS_MAP, known[i], &flags) < 0 ||
            !(flags & H5VL_OPT_QUERY_SUPPORTED))
            TEST_ERROR;
    }
    flags = 0;
    if (H5VLquery_optional(map, H5VL_SUBCLS_MAP, H5VL_MAP_PUT, &flags) < 0 ||
        !(flags & H5VL_OPT_QUERY_WRITE_DATA) || (flags & H5VL_OPT_QUERY_READ_DATA))
        TEST_ERROR;
    flags = 0;
    if (H5VLquery_optional(map, H5VL_SUBCLS_MAP, H5VL_MAP_GET_VAL, &flags) < 0 ||
        !(flags & H5VL_OPT_QUERY_READ_DATA) || (flags & H5VL_OPT_QUERY_WRITE_DATA))
        TEST_ERROR;
    flags = 0;
    if (H5VLquery_optional(map, H5VL_SUBCLS_MAP, H5VL_MAP_SPECIFIC, &flags) < 0 ||
        !(flags & H5VL_OPT_QUERY_NO_ASYNC))
        TEST_ERROR;
    /* The unused generic optional id and unknown ids are not supported */
    H5E_BEGIN_TRY
    {
        failed = (H5VLquery_optional(map, H5VL_SUBCLS_MAP, H5VL_MAP_OPTIONAL, &flags) < 0) +
                 (H5VLquery_optional(map, H5VL_SUBCLS_MAP, 0, &flags) < 0) +
                 (H5VLquery_optional(map, H5VL_SUBCLS_MAP, 1000, &flags) < 0);
        ret = H5VLregister_opt_operation(H5VL_SUBCLS_MAP, "map-op", &op_val);
    }
    H5E_END_TRY
    if (failed != 3 || ret >= 0 || op_val != -1)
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

/* ---- strong close invalidates maps ---- */
static int
test_strong_close(hid_t input_fapl)
{
    char  name[1024];
    hid_t fapl = H5I_INVALID_HID, file = H5I_INVALID_HID, file2 = H5I_INVALID_HID;
    hid_t named = H5I_INVALID_HID, named2 = H5I_INVALID_HID, anon = H5I_INVALID_HID,
          unlinked   = H5I_INVALID_HID;
    hid_t anon_alias = H5I_INVALID_HID;
    int   k = 1, v = 2, out = 0;

    TESTING("strong file close invalidates open, anonymous and unlinked maps; weak close defers");
    if ((fapl = H5Pcopy(input_fapl)) < 0 || H5Pset_fclose_degree(fapl, H5F_CLOSE_STRONG) < 0 ||
        (file = make_file(fapl, name, sizeof(name))) < 0 ||
        (named = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                           H5P_DEFAULT)) < 0 ||
        (named2 = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
        (anon = H5Mcreate_anon(file, H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT)) < 0 ||
        (unlinked = H5Mcreate(file, "u", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                              H5P_DEFAULT)) < 0 ||
        H5Mput(named, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0 ||
        H5Mput(anon, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0 ||
        H5Ldelete(file, "u", H5P_DEFAULT) < 0)
        TEST_ERROR;
    if (H5Fget_obj_count(file, H5F_OBJ_MAP) != 4 || H5Fclose(file) < 0)
        TEST_ERROR;
    file = H5I_INVALID_HID;
    H5E_BEGIN_TRY
    {
        out = (H5Iis_valid(named) > 0) + (H5Iis_valid(named2) > 0) + (H5Iis_valid(anon) > 0) +
              (H5Iis_valid(unlinked) > 0);
    }
    H5E_END_TRY
    if (out != 0)
        TEST_ERROR;
    /* reopen: data persisted, anonymous map was never linked and is gone */
    if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 || (named = H5Mopen(file, "m", H5P_DEFAULT)) < 0 ||
        H5Mget(named, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 2 ||
        H5Lexists(file, "u", H5P_DEFAULT) != 0 || H5Fget_obj_count(file, H5F_OBJ_MAP) != 1)
        TEST_ERROR;
    /* second file handle on the same file: closing the first leaves the second's maps open */
    if ((file2 = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 ||
        (anon_alias = H5Mopen(file2, "m", H5P_DEFAULT)) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    file = H5I_INVALID_HID;
    /* strong close is per file handle: maps opened through it are gone, the other handle's are not */
    if (H5Iis_valid(named) != 0 || H5Iis_valid(anon_alias) <= 0)
        TEST_ERROR;
    if (H5Mget(anon_alias, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 2)
        TEST_ERROR;
    if (H5Fclose(file2) < 0)
        TEST_ERROR;
    file2 = H5I_INVALID_HID;
    if (H5Iis_valid(anon_alias) != 0)
        TEST_ERROR;
    named = anon_alias = H5I_INVALID_HID;
    /* weak close still defers until the last map closes */
    if (H5Pset_fclose_degree(fapl, H5F_CLOSE_WEAK) < 0 || (file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 ||
        (named = H5Mopen(file, "m", H5P_DEFAULT)) < 0 || H5Fclose(file) < 0 ||
        H5Mget(named, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != 2 ||
        H5Mclose(named) < 0 || H5Pclose(fapl) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(named);
        H5Mclose(named2);
        H5Mclose(anon);
        H5Mclose(unlinked);
        H5Mclose(anon_alias);
        H5Fclose(file);
        H5Fclose(file2);
        H5Pclose(fapl);
    }
    H5E_END_TRY
    return 1;
}

/* ---- batched iteration: order, resume at batch boundaries, errors ---- */
#define N_BATCH 700

typedef struct {
    int     *keys; /* N_BATCH + 8 entries, heap allocated */
    unsigned n;
    unsigned stride;  /* return positive on every stride'th cumulative visit */
    unsigned fail_at; /* return negative on this cumulative visit */
} batch_it_t;

static herr_t
batch_cb(hid_t H5_ATTR_UNUSED map_id, const void *key, void *op_data)
{
    batch_it_t *b = (batch_it_t *)op_data;

    if (b->n < N_BATCH + 8)
        b->keys[b->n] = *(const int *)key;
    b->n++;
    if (b->fail_at && b->n == b->fail_at)
        return -1;
    if (b->stride && b->n % b->stride == 0)
        return 7;
    return 0;
}

static void
batch_reset(batch_it_t *b)
{
    memset(b->keys, 0, (N_BATCH + 8) * sizeof(int));
    b->n = b->stride = b->fail_at = 0;
}

static int
test_iterate_batches(hid_t fapl)
{
    batch_it_t            base, it;
    static const unsigned strides[] = {127, 128, 129, 73, 255, 256, 257};
    static const unsigned fails[]   = {1, 100, 128, 129, 256, 257, 300};
    static char           seen[N_BATCH];
    char                  name[1024];
    hid_t                 file = H5I_INVALID_HID, m = H5I_INVALID_HID;
    hsize_t               idx;
    herr_t                ret;
    int                   i, rounds;

    memset(&base, 0, sizeof(base));
    memset(&it, 0, sizeof(it));
    TESTING("iterate: 700 keys across batches, resume offsets and mid-batch errors");
    if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
        (m = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        TEST_ERROR;
    if (NULL == (base.keys = calloc(N_BATCH + 8, sizeof(int))) ||
        NULL == (it.keys = calloc(N_BATCH + 8, sizeof(int))))
        TEST_ERROR;
    for (i = 0; i < N_BATCH; i++) {
        int k = i * 3 + 1;
        if (H5Mput(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &i, H5P_DEFAULT) < 0)
            TEST_ERROR;
    }

    /* Full pass: every key exactly once; this order is the reference. */
    idx = 0;
    if (H5Miterate(m, &idx, H5T_NATIVE_INT, batch_cb, &base, H5P_DEFAULT) < 0 || idx != N_BATCH ||
        base.n != N_BATCH)
        TEST_ERROR;
    memset(seen, 0, sizeof(seen));
    for (i = 0; i < N_BATCH; i++) {
        int k = base.keys[i];
        if (k < 1 || (k - 1) % 3 || (k - 1) / 3 >= N_BATCH || seen[(k - 1) / 3]++)
            TEST_ERROR;
    }

    /* Stop and resume with strides that straddle the 128 and 256 record boundaries. */
    for (size_t s = 0; s < sizeof(strides) / sizeof(strides[0]); s++) {
        batch_reset(&it);
        it.stride = strides[s];
        idx       = 0;
        rounds    = 0;
        do {
            if ((ret = H5Miterate(m, &idx, H5T_NATIVE_INT, batch_cb, &it, H5P_DEFAULT)) < 0)
                TEST_ERROR;
            rounds++;
        } while (ret > 0 && rounds < 1000);
        if (idx != N_BATCH || it.n != N_BATCH ||
            rounds != (N_BATCH + (int)strides[s] - 1) / (int)strides[s] ||
            memcmp(it.keys, base.keys, N_BATCH * sizeof(int)))
            TEST_ERROR;
    }

    /* Start near and at the end. */
    for (hsize_t start = N_BATCH - 3; start <= N_BATCH; start += 3) {
        batch_reset(&it);
        idx = start;
        if (H5Miterate(m, &idx, H5T_NATIVE_INT, batch_cb, &it, H5P_DEFAULT) < 0 || idx != N_BATCH ||
            it.n != N_BATCH - start ||
            memcmp(it.keys, base.keys + start, (size_t)(N_BATCH - start) * sizeof(int)))
            TEST_ERROR;
    }
    /* Start at batch boundaries in the middle. */
    for (hsize_t start = 127; start <= 257; start++) {
        if (start == 130)
            start = 255;
        batch_reset(&it);
        idx = start;
        if (H5Miterate(m, &idx, H5T_NATIVE_INT, batch_cb, &it, H5P_DEFAULT) < 0 || idx != N_BATCH ||
            it.n != N_BATCH - start ||
            memcmp(it.keys, base.keys + start, (size_t)(N_BATCH - start) * sizeof(int)))
            TEST_ERROR;
    }
    idx = N_BATCH + 1;
    H5E_BEGIN_TRY
    {
        ret = H5Miterate(m, &idx, H5T_NATIVE_INT, batch_cb, &it, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0)
        TEST_ERROR;

    /* A negative callback value stops the walk at that visit, mid-batch or not. */
    for (size_t f = 0; f < sizeof(fails) / sizeof(fails[0]); f++) {
        batch_reset(&it);
        it.fail_at = fails[f];
        idx        = 0;
        H5E_BEGIN_TRY
        {
            ret = H5Miterate(m, &idx, H5T_NATIVE_INT, batch_cb, &it, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0 || it.n != fails[f] || memcmp(it.keys, base.keys, fails[f] * sizeof(int)))
            TEST_ERROR;
    }
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    free(base.keys);
    free(it.keys);
    PASSED();
    return 0;
error:
    free(base.keys);
    free(it.keys);
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- key-only heap reads for tiny, managed and huge pairs ---- */
static herr_t
keys_cb(hid_t H5_ATTR_UNUSED map_id, const void *key, void *op_data)
{
    int *seen = (int *)op_data;
    int  k    = *(const int *)key;

    if (k < 0 || k >= 400)
        return -1;
    seen[k]++;
    return 0;
}

static int
iterate_keys_map(hid_t file, const char *mname, hid_t vt, size_t vs, int n)
{
    hid_t          m   = H5I_INVALID_HID;
    unsigned char *val = NULL, *out = NULL;
    int            seen[400];
    hsize_t        idx = 0;
    int            i;

    if (NULL == (val = malloc(vs)) || NULL == (out = malloc(vs)))
        goto error;
    if ((m = H5Mcreate(file, mname, H5T_NATIVE_INT, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        goto error;
    for (i = 0; i < n; i++) {
        memset(val, i % 251 + 1, vs);
        if (H5Mput(m, H5T_NATIVE_INT, &i, vt, val, H5P_DEFAULT) < 0)
            goto error;
    }
    memset(seen, 0, sizeof(seen));
    if (H5Miterate(m, &idx, H5T_NATIVE_INT, keys_cb, seen, H5P_DEFAULT) < 0 || idx != (hsize_t)n)
        goto error;
    for (i = 0; i < n; i++)
        if (seen[i] != 1)
            goto error;
    /* Iteration must leave the values readable. */
    for (i = 0; i < n; i++) {
        memset(val, i % 251 + 1, vs);
        if (H5Mget(m, H5T_NATIVE_INT, &i, vt, out, H5P_DEFAULT) < 0 || memcmp(val, out, vs))
            goto error;
    }
    if (H5Mclose(m) < 0)
        goto error;
    free(val);
    free(out);
    return 0;
error:
    free(val);
    free(out);
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
    }
    H5E_END_TRY
    return 1;
}

static int
test_iterate_heap_classes(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, mid = H5I_INVALID_HID, vt = H5I_INVALID_HID;

    TESTING("iterate keys of tiny, managed and huge heap objects");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if (iterate_keys_map(file, "tiny", H5T_NATIVE_UINT8, 1, 300))
        TEST_ERROR;
    if ((mid = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(mid, 100) < 0 ||
        iterate_keys_map(file, "managed", mid, 100, 300))
        TEST_ERROR;
    if ((vt = huge_str_type()) < 0 || iterate_keys_map(file, "huge", vt, HUGE_LEN, 300))
        TEST_ERROR;
    if (H5Tclose(mid) < 0 || H5Tclose(vt) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Tclose(mid);
        H5Tclose(vt);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- single-descent put (update) and delete ---- */
static int
update_map(hid_t file, const char *mname, hid_t vt, size_t vs, int n)
{
    hid_t          m   = H5I_INVALID_HID;
    unsigned char *val = NULL, *out = NULL;
    hsize_t        count;
    int            i;

    if (NULL == (val = malloc(vs)) || NULL == (out = malloc(vs)))
        goto error;
    if ((m = H5Mcreate(file, mname, H5T_NATIVE_INT, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        goto error;
    for (i = 0; i < n; i++) {
        memset(val, i % 251 + 1, vs);
        if (H5Mput(m, H5T_NATIVE_INT, &i, vt, val, H5P_DEFAULT) < 0)
            goto error;
    }
    /* Replace every key in the (multi-leaf) tree, so records held in internal
     * nodes as well as in leaves are rewritten in place. */
    for (i = 0; i < n; i++) {
        memset(val, (i * 7) % 251 + 1, vs);
        if (H5Mput(m, H5T_NATIVE_INT, &i, vt, val, H5P_DEFAULT) < 0)
            goto error;
    }
    if (H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != (hsize_t)n)
        goto error;
    for (i = 0; i < n; i++) {
        memset(val, (i * 7) % 251 + 1, vs);
        if (H5Mget(m, H5T_NATIVE_INT, &i, vt, out, H5P_DEFAULT) < 0 || memcmp(val, out, vs))
            goto error;
    }
    if (H5Mclose(m) < 0)
        goto error;
    free(val);
    free(out);
    return 0;
error:
    free(val);
    free(out);
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
    }
    H5E_END_TRY
    return 1;
}

static int
test_put_update(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, mid = H5I_INVALID_HID, vt = H5I_INVALID_HID;

    TESTING("put replaces existing keys in a multi-level tree (tiny, managed, huge)");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if (update_map(file, "tiny", H5T_NATIVE_UINT8, 1, 1500))
        TEST_ERROR;
    if ((mid = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(mid, 100) < 0 ||
        update_map(file, "managed", mid, 100, 700))
        TEST_ERROR;
    if ((vt = huge_str_type()) < 0 || update_map(file, "huge", vt, HUGE_LEN, 150))
        TEST_ERROR;
    if (H5Tclose(mid) < 0 || H5Tclose(vt) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Tclose(mid);
        H5Tclose(vt);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* Delete missing keys and present keys; remaining keys must stay intact.
 * With a huge value the pair is larger than 256 bytes while the key is not. */
static int
delete_map(hid_t file, const char *mname, hid_t vt, size_t vs, int n)
{
    hid_t          m   = H5I_INVALID_HID;
    unsigned char *val = NULL, *out = NULL;
    hsize_t        count;
    herr_t         ret;
    bool           ex;
    int            i, k;

    if (NULL == (val = malloc(vs)) || NULL == (out = malloc(vs)))
        goto error;
    if ((m = H5Mcreate(file, mname, H5T_NATIVE_INT, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        goto error;
    /* Empty map. */
    k = 12345;
    H5E_BEGIN_TRY
    {
        ret = H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0 || H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != 0)
        goto error;
    for (i = 0; i < n; i++) {
        memset(val, i % 251 + 1, vs);
        k = i * 2;
        if (H5Mput(m, H5T_NATIVE_INT, &k, vt, val, H5P_DEFAULT) < 0)
            goto error;
    }
    /* Odd keys are absent, as are keys far outside the stored range. */
    for (i = 0; i < n; i += 3) {
        k = i * 2 + 1;
        H5E_BEGIN_TRY
        {
            ret = H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0)
            goto error;
    }
    k = -77;
    H5E_BEGIN_TRY
    {
        ret = H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (ret >= 0 || H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != (hsize_t)n)
        goto error;
    /* Delete every third present key. */
    for (i = 0; i < n; i += 3) {
        k = i * 2;
        if (H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT) < 0)
            goto error;
        H5E_BEGIN_TRY
        {
            ret = H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0)
            goto error;
    }
    if (H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != (hsize_t)(n - (n + 2) / 3))
        goto error;
    for (i = 0; i < n; i++) {
        k = i * 2;
        if (H5Mexists(m, H5T_NATIVE_INT, &k, &ex, H5P_DEFAULT) < 0 || ex != (i % 3 != 0))
            goto error;
        if (i % 3) {
            memset(val, i % 251 + 1, vs);
            if (H5Mget(m, H5T_NATIVE_INT, &k, vt, out, H5P_DEFAULT) < 0 || memcmp(val, out, vs))
                goto error;
        }
    }
    if (H5Mclose(m) < 0)
        goto error;
    free(val);
    free(out);
    return 0;
error:
    free(val);
    free(out);
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
    }
    H5E_END_TRY
    return 1;
}

/* Shrink a depth-1 tree to empty, failing a missing-key delete before every
 * present-key delete. A missing-key delete must never disturb the tree shape. */
static int
delete_collapse(hid_t fapl, const char *name, int n, bool reverse)
{
    hid_t   file = H5I_INVALID_HID, m = H5I_INVALID_HID;
    hsize_t count;
    herr_t  ret;
    bool    ex;
    int     i, j, k, v, out;

    if ((file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 ||
        (m = H5Mcreate(file, reverse ? "collapse_rev" : "collapse", H5T_NATIVE_INT, H5T_NATIVE_INT,
                       H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        goto error;
    for (i = 0; i < n; i++) {
        k = i * 2;
        v = i + 1000;
        if (H5Mput(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
            goto error;
    }
    for (i = 0; i < n; i++) {
        int cur = reverse ? n - 1 - i : i;
        k       = cur * 2 + 1; /* absent */
        H5E_BEGIN_TRY
        {
            ret = H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0)
            goto error;
        k = cur * 2;
        if (H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT) < 0 || H5Mget_count(m, &count, H5P_DEFAULT) < 0 ||
            count != (hsize_t)(n - i - 1))
            goto error;
        /* Spot check survivors, and a missing delete after the removal. */
        j = reverse ? 0 : n - 1;
        if (i < n - 1) {
            k = j * 2;
            if (H5Mget(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != j + 1000)
                goto error;
        }
        k = cur * 2;
        H5E_BEGIN_TRY
        {
            ret = H5Mdelete(m, H5T_NATIVE_INT, &k, H5P_DEFAULT);
        }
        H5E_END_TRY
        if (ret >= 0)
            goto error;
    }
    /* Reopen: the emptied tree must still accept inserts and verify. */
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0 || (file = H5Fopen(name, H5F_ACC_RDWR, fapl)) < 0 ||
        (m = H5Mopen(file, reverse ? "collapse_rev" : "collapse", H5P_DEFAULT)) < 0 ||
        H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != 0)
        goto error;
    for (i = 0; i < n; i++) {
        k = i * 2;
        v = i + 7;
        if (H5Mput(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &v, H5P_DEFAULT) < 0)
            goto error;
    }
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0 || (file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0 ||
        (m = H5Mopen(file, reverse ? "collapse_rev" : "collapse", H5P_DEFAULT)) < 0 ||
        H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != (hsize_t)n)
        goto error;
    for (i = 0; i < n; i++) {
        k = i * 2;
        if (H5Mexists(m, H5T_NATIVE_INT, &k, &ex, H5P_DEFAULT) < 0 || !ex ||
            H5Mget(m, H5T_NATIVE_INT, &k, H5T_NATIVE_INT, &out, H5P_DEFAULT) < 0 || out != i + 7)
            goto error;
    }
    if (H5Mclose(m) < 0 || H5Fclose(file) < 0)
        goto error;
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

static int
test_delete_single_descent(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, vt = H5I_INVALID_HID;

    TESTING("delete of missing and present keys, root collapse, multi-level maps, huge pairs");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if (delete_map(file, "small", H5T_NATIVE_INT, sizeof(int), 900))
        TEST_ERROR;
    if ((vt = huge_str_type()) < 0 || delete_map(file, "huge", vt, HUGE_LEN, 90))
        TEST_ERROR;
    if (H5Tclose(vt) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    vt = H5I_INVALID_HID;
    if (delete_collapse(fapl, name, 300, false) || delete_collapse(fapl, name, 300, true))
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Tclose(vt);
        H5Fclose(file);
    }
    H5E_END_TRY
    return 1;
}

/* ---- callbacks overwrite other keys' values during iteration ---- */
typedef struct {
    int            n, vs, nvisits;
    hid_t          vt;
    unsigned char *val;
    unsigned char *exp;  /* expected fill byte per key */
    int           *seen; /* visit count per key */
    bool           ok;
} ow_t;

static herr_t
ow_cb(hid_t map_id, const void *key, void *op_data)
{
    ow_t *o = (ow_t *)op_data;
    int   k = *(const int *)key, targets[3], t;

    if (k < 0 || k >= o->n) {
        o->ok = false;
        return -1;
    }
    o->seen[k]++;
    o->nvisits++;
    /* Next key, a key far ahead and the previous key: visited or not yet visited. */
    targets[0] = (k + 1) % o->n;
    targets[1] = (k + o->n / 2) % o->n;
    targets[2] = (k + o->n - 1) % o->n;
    for (t = 0; t < 3; t++) {
        unsigned char fill = (unsigned char)(1 + (o->nvisits * 3 + t) % 250);
        memset(o->val, fill, (size_t)o->vs);
        if (H5Mput(map_id, H5T_NATIVE_INT, &targets[t], o->vt, o->val, H5P_DEFAULT) < 0) {
            o->ok = false;
            return -1;
        }
        o->exp[targets[t]] = fill;
    }
    return 0;
}

static int
overwrite_map(hid_t file, const char *mname, hid_t vt, int vs, int n)
{
    hid_t          m = H5I_INVALID_HID;
    ow_t           o;
    hsize_t        idx = 0, count;
    unsigned char *out = NULL;
    int            i, j;

    memset(&o, 0, sizeof(o));
    o.n  = n;
    o.vs = vs;
    o.vt = vt;
    o.ok = true;
    if (NULL == (o.val = malloc((size_t)vs)) || NULL == (out = malloc((size_t)vs)) ||
        NULL == (o.exp = malloc((size_t)n)) || NULL == (o.seen = calloc((size_t)n, sizeof(int))))
        goto error;
    if ((m = H5Mcreate(file, mname, H5T_NATIVE_INT, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0)
        goto error;
    for (i = 0; i < n; i++) {
        o.exp[i] = (unsigned char)(i % 251 + 1);
        memset(o.val, o.exp[i], (size_t)vs);
        if (H5Mput(m, H5T_NATIVE_INT, &i, vt, o.val, H5P_DEFAULT) < 0)
            goto error;
    }
    if (H5Miterate(m, &idx, H5T_NATIVE_INT, ow_cb, &o, H5P_DEFAULT) < 0 || !o.ok || idx != (hsize_t)n ||
        o.nvisits != n)
        goto error;
    for (i = 0; i < n; i++)
        if (o.seen[i] != 1)
            goto error;
    if (H5Mget_count(m, &count, H5P_DEFAULT) < 0 || count != (hsize_t)n)
        goto error;
    for (i = 0; i < n; i++) {
        if (H5Mget(m, H5T_NATIVE_INT, &i, vt, out, H5P_DEFAULT) < 0)
            goto error;
        for (j = 0; j < vs; j++)
            if (out[j] != o.exp[i])
                goto error;
    }
    if (H5Mclose(m) < 0)
        goto error;
    free(o.val);
    free(out);
    free(o.exp);
    free(o.seen);
    return 0;
error:
    free(o.val);
    free(out);
    free(o.exp);
    free(o.seen);
    H5E_BEGIN_TRY
    {
        H5Mclose(m);
    }
    H5E_END_TRY
    return 1;
}

static int
test_iterate_overwrite_values(hid_t fapl)
{
    char  name[1024];
    hid_t file = H5I_INVALID_HID, vt = H5I_INVALID_HID, mt = H5I_INVALID_HID;

    TESTING("iterate: callbacks overwrite other keys' managed and huge values");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((mt = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(mt, 100) < 0 ||
        overwrite_map(file, "managed", mt, 100, 300))
        TEST_ERROR;
    if ((vt = huge_str_type()) < 0 || overwrite_map(file, "huge", vt, HUGE_LEN, 40))
        TEST_ERROR;
    if (H5Tclose(vt) < 0 || H5Tclose(mt) < 0 || H5Fclose(file) < 0)
        TEST_ERROR;
    PASSED();
    return 0;
error:
    H5E_BEGIN_TRY
    {
        H5Tclose(vt);
        H5Tclose(mt);
        H5Fclose(file);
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

    nerrors += test_many(fapl);
    nerrors += test_convert(fapl);
    nerrors += test_upsert_opens(fapl);
    nerrors += test_delete_missing(fapl);
    nerrors += test_iterate(fapl);
    nerrors += test_iterate_batches(fapl);
    nerrors += test_iterate_heap_classes(fapl);
    nerrors += test_put_update(fapl);
    nerrors += test_delete_single_descent(fapl);
    nerrors += test_iterate_overwrite_values(fapl);
    nerrors += test_anon_link(fapl);
    nerrors += test_tiny(fapl);
    nerrors += test_huge(fapl);
    nerrors += test_reject(fapl);
    nerrors += test_getters(fapl);
    nerrors += test_collision(fapl);
    nerrors += test_generic(fapl);
    nerrors += test_modes(fapl);
    nerrors += test_register_failure(fapl);
    nerrors += test_generic_register_failure(fapl);
    nerrors += test_link_failure(fapl);
    nerrors += test_lazy_lifecycle(fapl);
    nerrors += test_lazy_handles(fapl);
    nerrors += test_lazy_copy(fapl);
    nerrors += test_map_decode(fapl);
    nerrors += test_heap_cap_mismatch(fapl);
    nerrors += test_alternate_index(fapl, 1, false);
    nerrors += test_alternate_index(fapl, 2, false);
    nerrors += test_alternate_index(fapl, 0, false);
    nerrors += test_alternate_index(fapl, 1, true);
    nerrors += test_bad_storage();
    nerrors += test_copy_storage(fapl);
    nerrors += test_copy_groups(fapl);
    nerrors += test_copy_failure(fapl);
    nerrors += test_enumerate(fapl);
    nerrors += test_strong_close(fapl);
    nerrors += test_capabilities(fapl);
    nerrors += test_swmr_open_map(fapl);
    nerrors += test_foreign_maps(fapl);

    h5_cleanup(FILENAME, fapl);
    if (nerrors) {
        printf("***** %d MAP TEST%s FAILED! *****\n", nerrors, nerrors > 1 ? "S" : "");
        return 1;
    }
    printf("All map tests passed.\n");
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
