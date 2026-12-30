#include "test_map.h"
#include <stdio.h>
#include <string.h>
#include "objstore_vfd.h"

enum { span_bytes = 1 << 20 };
static unsigned char payload[span_bytes];
int                  smoke_map(const char *, const char *, const char *, haddr_t, int);
int                  smoke_genesis(const char *, const char *, const char *);

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x);                                   \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static int
check_view(os_txn_t *t, int edited, int passes)
{
    hid_t file, p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore(p, t) >= 0 && os_open(t, p, &file) == OS_OK);
    CHECK(H5Pclose(p) >= 0);
    CHECK(H5Lexists(file, "edited", H5P_DEFAULT) == edited);
    if (edited) {
        hid_t d = H5Dopen2(file, "aligned", H5P_DEFAULT);
        CHECK(d >= 0);
        for (int pass = 0; pass < passes; ++pass) {
            memset(payload, 0, sizeof(payload));
            CHECK(H5Dread(d, H5T_NATIVE_UCHAR, H5S_ALL, H5S_ALL, H5P_DEFAULT, payload) >= 0);
            for (size_t i = 0; i < sizeof(payload); ++i)
                CHECK(payload[i] == (unsigned char)(1 + i % 251));
        }
        CHECK(H5Dclose(d) >= 0);
    }
    CHECK(os_close(t) == OS_OK && os_publish(t) == OS_REFUSED);
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK && !t);
    return 0;
}

static int
read_view(os_store_t *store, os_mode_t mode, const char *selector, int edited)
{
    os_txn_t *t = NULL;
    CHECK(test_begin(store, mode, selector, NULL, "logical.h5", 1, &t) == OS_OK);
    return check_view(t, edited, 1);
}

static int
cached_args(os_store_t *s, const char *tip)
{
    os_txn_t    *t       = NULL;
    const size_t sizes[] = {0, 1, span_bytes / 4096};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        CHECK(os_begin_read_cached(s, OS_BRANCH, "main", "logical.h5", 1, sizes[i], &t) == OS_OK && t);
        CHECK(check_view(t, 1, 2) == 0);
        CHECK(os_begin_read_cached(s, OS_COMMIT, tip, "logical.h5", 1, sizes[i], &t) == OS_OK && t);
        CHECK(check_view(t, 1, 2) == 0);
    }
    // Writers and unknown modes are not readers.
    const int bad_modes[] = {OS_UPDATE, OS_FORK, -1, 4};
    for (size_t i = 0; i < sizeof(bad_modes) / sizeof(*bad_modes); ++i) {
        t = (os_txn_t *)&t;
        CHECK(os_begin_read_cached(s, bad_modes[i], "main", "logical.h5", 1, 4, &t) == OS_INVALID && !t);
    }
    CHECK(os_begin_read_cached(s, OS_BRANCH, "main", "logical.h5", 1, 4, NULL) == OS_INVALID);
    CHECK(os_begin_read_cached(s, OS_UPDATE, "main", "logical.h5", 1, 4, NULL) == OS_INVALID);
    t = (os_txn_t *)&t;
    CHECK(os_begin_read_cached(NULL, OS_BRANCH, "main", "logical.h5", 1, 4, &t) == OS_INVALID && !t);
    t = (os_txn_t *)&t;
    CHECK(os_begin_read_cached(s, OS_BRANCH, NULL, "logical.h5", 1, 4, &t) == OS_INVALID && !t);
    t = (os_txn_t *)&t;
    CHECK(os_begin_read_cached(s, OS_COMMIT, tip, NULL, 1, 4, &t) == OS_INVALID && !t);
    t = (os_txn_t *)&t;
    CHECK(os_begin_read_cached(s, OS_COMMIT, tip, "", 1, 4, &t) == OS_INVALID && !t);
    t = (os_txn_t *)&t;
    CHECK(os_begin_read_cached(s, OS_COMMIT, tip, "logical.h5", 2, 4, &t) == OS_INVALID && !t);
    t = (os_txn_t *)&t;
    CHECK(os_begin_read_cached(s, OS_COMMIT, "main", "logical.h5", 1, 4, &t) == OS_INVALID && !t);
    t = (os_txn_t *)&t;
    CHECK(os_begin_read_cached(s, OS_BRANCH, "bad branch!", "logical.h5", 1, 4, &t) == OS_INVALID && !t);
    return 0;
}

int
smoke_run(const char *root, const char *external, const char *path, const char *journal)
{
    os_store_t *s = NULL;
    os_txn_t   *t = NULL;
    os_info_t   before, after;
    hid_t       p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_sec2(p) >= 0);
    hid_t f = H5Fcreate(path, H5F_ACC_EXCL, H5P_DEFAULT, p);
    CHECK(f >= 0 && H5Fclose(f) >= 0);
    CHECK(smoke_genesis(root, external, path) == 0);
    CHECK(os_store_open(root, external, &s) == OS_OK);
    CHECK(test_begin(s, OS_UPDATE, "main", NULL, "logical.h5", 1, &t) == OS_REFUSED && !t);
    CHECK(read_view(s, OS_BRANCH, "main", 0) == 0);
    CHECK(os_store_bind_journal(s, journal, "native", "01000000000000000000000000000000") == OS_OK);
    CHECK(os_begin_with_map(s, OS_UPDATE, "main", NULL, "logical.h5", 1, -1, &t) == OS_INVALID && !t);
    CHECK(os_begin_with_map(s, OS_UPDATE, "main", NULL, "logical.h5", 1, OS_MAP_SCOPED_ADAPTIVE + 1, &t) ==
              OS_INVALID &&
          !t);
    CHECK(test_begin(s, 4, "main", NULL, "logical.h5", 1, &t) == OS_INVALID && !t);
    CHECK(test_begin(s, -1, "main", NULL, "logical.h5", 1, &t) == OS_INVALID && !t);
    CHECK(test_begin(s, OS_UPDATE, "empty", NULL, "logical.h5", 0, &t) == OS_OK);
    CHECK(H5Pset_fapl_objstore(p, t) >= 0);
    CHECK(os_open(t, p, &f) == OS_REFUSED && f == H5I_INVALID_HID);
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_BUSY);
    CHECK(H5Pclose(p) >= 0 && os_free(&t) == OS_OK);

    p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(test_begin(s, OS_UPDATE, "main", NULL, "logical.h5", 1, &t) == OS_OK);
    CHECK(os_store_free(&s) == OS_BUSY && H5Pset_fapl_objstore(p, t) >= 0);
    CHECK(H5Pset_alignment(p, span_bytes, span_bytes) >= 0);
    hid_t copy = H5Pcopy(p);
    CHECK(os_info(t, &before) == OS_OK && before.borrows == 2);
    H5E_BEGIN_TRY
    {
        f = H5Fopen("logical.h5", H5F_ACC_RDWR, p);
    }
    H5E_END_TRY;
    CHECK(f < 0 && os_open(t, copy, &f) == OS_OK);
    CHECK(H5Pclose(copy) >= 0 && H5Pclose(p) >= 0);
    hid_t retained = H5Fget_access_plist(f);
    CHECK(retained >= 0);
    hsize_t count = span_bytes;
    hid_t   space = H5Screate_simple(1, &count, NULL);
    hid_t   d     = H5Dcreate2(f, "aligned", H5T_STD_U8LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(d >= 0 && H5Sclose(space) >= 0);
    for (size_t i = 0; i < sizeof(payload); ++i)
        payload[i] = (unsigned char)(1 + i % 251);
    CHECK(H5Dwrite(d, H5T_NATIVE_UCHAR, H5S_ALL, H5S_ALL, H5P_DEFAULT, payload) >= 0);
    haddr_t offset = H5Dget_offset(d);
    CHECK(offset != HADDR_UNDEF && offset % span_bytes == 0 && H5Dclose(d) >= 0);
    hid_t g = H5Gcreate2(f, "edited", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g >= 0 && H5Gclose(g) >= 0 && H5Fflush(f, H5F_SCOPE_LOCAL) >= 0);
    CHECK(os_close(t) == OS_OK && os_publish(t) == OS_REFUSED);
    CHECK(os_info(t, &after) == OS_OK && after.state == OS_CLOSED && !after.owns_file && !after.attachments &&
          after.eof == after.eoa && after.borrows == 1);
    CHECK(read_view(s, OS_BRANCH, "main", 0) == 0);
    CHECK(os_decide(t, 1) == OS_OK && os_publish(t) == OS_OK);
    CHECK(os_info(t, &after) == OS_OK && after.state == OS_PUBLISHED && strlen(after.attempted) == 64 &&
          strlen(after.operation) == 32);
    const char *map = getenv("OBJSTORE_TEST_MAP");
    CHECK(smoke_map(root, external, after.attempted, offset, map && !strcmp(map, "hybrid")) == 0);
    CHECK(os_free(&t) == OS_BUSY && H5Pclose(retained) >= 0 && os_free(&t) == OS_OK);
    CHECK(read_view(s, OS_BRANCH, "main", 1) == 0);
    CHECK(read_view(s, OS_COMMIT, before.pin, 0) == 0);
    CHECK(read_view(s, OS_COMMIT, after.attempted, 1) == 0);
    CHECK(cached_args(s, after.attempted) == 0);

    for (int i = 0; i < 2; ++i) {
        CHECK(test_begin(s, OS_FORK, before.pin, "left", NULL, 0, &t) == OS_OK);
        CHECK(os_decide(t, 1) == OS_OK && os_publish(t) == (i ? OS_LOST : OS_OK));
        CHECK(os_free(&t) == OS_OK);
    }
    CHECK(read_view(s, OS_BRANCH, "left", 0) == 0);
    p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(test_begin(s, OS_UPDATE, "main", NULL, "logical.h5", 0, &t) == OS_OK);
    CHECK(H5Pset_fapl_objstore(p, t) >= 0 && os_open(t, p, &f) == OS_OK && H5Pclose(p) >= 0);
    g = H5Gopen2(f, "edited", H5P_DEFAULT);
    CHECK(g >= 0);
    os_result_t close_status;
    H5E_BEGIN_TRY
    {
        close_status = os_close(t);
    }
    H5E_END_TRY;
    CHECK(close_status == OS_BUSY && os_release(t) == OS_BUSY);
    CHECK(os_info(t, &after) == OS_OK && after.veto && after.owns_file && after.attachments == 1);
    CHECK(H5Gclose(g) >= 0 && os_release(t) == OS_OK && os_release(t) == OS_OK);
    CHECK(os_publish(t) == OS_REFUSED && os_abort(t) == OS_OK && os_free(&t) == OS_OK);
    CHECK(os_store_free(&s) == OS_OK && !s);
    return 0;
}
