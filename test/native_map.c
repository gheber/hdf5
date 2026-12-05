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

#define FILENAME_BASE "native_map"
#define N_BIG         2000
#define HUGE_LEN      8192

static const char *FILENAME[] = {FILENAME_BASE, NULL};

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
    hid_t x;
    int   nerr = 0;

    TESTING("rejected types, wrong object kinds, libver bounds, H5Ocopy");
    if ((file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    if ((vl = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(vl, H5T_VARIABLE) < 0)
        TEST_ERROR;
    if ((cmp = H5Tcreate(H5T_COMPOUND, 8)) < 0 || H5Tinsert(cmp, "a", 0, H5T_NATIVE_INT) < 0)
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

    /* H5Ocopy must fail safely and leave the map usable */
    H5E_BEGIN_TRY
    {
        x = H5Ocopy(file, "m", file, "m_copy", H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (x >= 0) {
        /* copy unexpectedly succeeded */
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
    if (H5Fclose(file) < 0 || H5Pclose(bad_fapl) < 0 || H5Tclose(vl) < 0 || H5Tclose(cmp) < 0)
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

/* Two distinct eight-byte keys with the same lookup3 hash at seed zero. */
static int
test_collision(hid_t fapl)
{
    const unsigned char keys[2][8] = {{0xcc, 0x27, 0, 0, 0, 0, 0, 0}, {0xc7, 0xcf, 1, 0, 0, 0, 0, 0}};
    char                name[1024];
    hid_t               file = H5I_INVALID_HID, map = H5I_INVALID_HID, kt = H5I_INVALID_HID;
    int                 values[2] = {42, 99}, out = 0;
    hsize_t             count;
    bool                exists;

    TESTING("full-key collision tie break, replacement and deletion");
    if (H5_checksum_lookup3(keys[0], 8, 0) != H5_checksum_lookup3(keys[1], 8, 0))
        TEST_ERROR;
    if ((kt = H5Tcopy(H5T_C_S1)) < 0 || H5Tset_size(kt, 8) < 0 ||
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
    char           name[1024];
    hid_t          fapl = H5I_INVALID_HID, file = H5I_INVALID_HID, map = H5I_INVALID_HID;
    const char    *magic[]   = {"BTHD", "BTHD", "FRHP"};
    const size_t   lengths[] = {38, 38, 146}, offsets[] = {10, 5, 5};
    const unsigned values[] = {1, 0, 32}; /* Short record, wrong class, long heap ID */
    int            key = 1, val = 2;

    TESTING("reject checksum-valid wrong index widths/classes and heap ID width");
    if ((fapl = H5Pcreate(H5P_FILE_ACCESS)) < 0 || H5Pset_fapl_sec2(fapl) < 0 ||
        H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) < 0)
        TEST_ERROR;
    for (unsigned i = 0; i < 3; i++) {
        if ((file = make_file(fapl, name, sizeof(name))) < 0 ||
            (map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                             H5P_DEFAULT)) < 0 ||
            H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &val, H5P_DEFAULT) < 0 || H5Mclose(map) < 0 ||
            H5Fclose(file) < 0)
            TEST_ERROR;
        map = file = H5I_INVALID_HID;
        if (patch_storage(name, magic[i], lengths[i], offsets[i], values[i]) < 0 ||
            (file = H5Fopen(name, H5F_ACC_RDONLY, fapl)) < 0)
            TEST_ERROR;
        H5E_BEGIN_TRY
        {
            map = H5Mopen(file, "m", H5P_DEFAULT);
        }
        H5E_END_TRY
        if (map >= 0 || H5Fclose(file) < 0)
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

    TESTING("strong file close and SWMR rejected; exists propagates conversion errors");
    if ((fapl = H5Pcopy(input_fapl)) < 0 || H5Pset_fclose_degree(fapl, H5F_CLOSE_STRONG) < 0 ||
        (file = make_file(fapl, name, sizeof(name))) < 0)
        TEST_ERROR;
    H5E_BEGIN_TRY
    {
        map = H5Mcreate(file, "m", H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    }
    H5E_END_TRY
    if (map >= 0 || H5Fclose(file) < 0 || H5Pset_fclose_degree(fapl, H5F_CLOSE_WEAK) < 0)
        TEST_ERROR;
    file = H5I_INVALID_HID;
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
    nerrors += test_bad_storage();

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
