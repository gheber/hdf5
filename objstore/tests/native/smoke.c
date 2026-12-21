#include <stdio.h>
#include <string.h>
#include "objstore_vfd.h"

int smoke_genesis(const char *, const char *, const char *);

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x);                                   \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

static int
read_view(os_store_t *store, os_mode_t mode, const char *selector, int edited)
{
    os_txn_t *t = NULL;
    hid_t     file, p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(os_begin(store, mode, selector, NULL, "logical.h5", 1, &t) == OS_OK);
    CHECK(H5Pset_fapl_objstore(p, t) >= 0 && os_open(t, p, &file) == OS_OK);
    CHECK(H5Pclose(p) >= 0);
    CHECK(H5Lexists(file, "edited", H5P_DEFAULT) == edited);
    CHECK(os_close(t) == OS_OK && os_publish(t) == OS_REFUSED);
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK && !t);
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
    CHECK(os_begin(s, OS_UPDATE, "main", NULL, "logical.h5", 1, &t) == OS_REFUSED && !t);
    CHECK(read_view(s, OS_BRANCH, "main", 0) == 0);
    CHECK(os_store_bind_journal(s, journal, "native", "01000000000000000000000000000000") == OS_OK);
    CHECK(os_begin(s, 4, "main", NULL, "logical.h5", 1, &t) == OS_INVALID && !t);
    CHECK(os_begin(s, -1, "main", NULL, "logical.h5", 1, &t) == OS_INVALID && !t);
    CHECK(os_begin(s, OS_UPDATE, "empty", NULL, "logical.h5", 0, &t) == OS_OK);
    CHECK(H5Pset_fapl_objstore(p, t) >= 0);
    CHECK(os_open(t, p, &f) == OS_REFUSED && f == H5I_INVALID_HID);
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_BUSY);
    CHECK(H5Pclose(p) >= 0 && os_free(&t) == OS_OK);

    p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(os_begin(s, OS_UPDATE, "main", NULL, "logical.h5", 1, &t) == OS_OK);
    CHECK(os_store_free(&s) == OS_BUSY && H5Pset_fapl_objstore(p, t) >= 0);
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
    hid_t g = H5Gcreate2(f, "edited", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g >= 0 && H5Gclose(g) >= 0 && H5Fflush(f, H5F_SCOPE_LOCAL) >= 0);
    CHECK(os_close(t) == OS_OK && os_publish(t) == OS_REFUSED);
    CHECK(os_info(t, &after) == OS_OK && after.state == OS_CLOSED && !after.owns_file && !after.attachments &&
          after.eof == after.eoa && after.borrows == 1);
    CHECK(read_view(s, OS_BRANCH, "main", 0) == 0);
    CHECK(os_decide(t, 1) == OS_OK && os_publish(t) == OS_OK);
    CHECK(os_info(t, &after) == OS_OK && after.state == OS_PUBLISHED && strlen(after.attempted) == 64 &&
          strlen(after.operation) == 32);
    CHECK(os_free(&t) == OS_BUSY && H5Pclose(retained) >= 0 && os_free(&t) == OS_OK);
    CHECK(read_view(s, OS_BRANCH, "main", 1) == 0);
    CHECK(read_view(s, OS_COMMIT, before.pin, 0) == 0);
    CHECK(read_view(s, OS_COMMIT, after.attempted, 1) == 0);

    for (int i = 0; i < 2; ++i) {
        CHECK(os_begin(s, OS_FORK, before.pin, "left", NULL, 0, &t) == OS_OK);
        CHECK(os_decide(t, 1) == OS_OK && os_publish(t) == (i ? OS_LOST : OS_OK));
        CHECK(os_free(&t) == OS_OK);
    }
    CHECK(read_view(s, OS_BRANCH, "left", 0) == 0);
    p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(os_begin(s, OS_UPDATE, "main", NULL, "logical.h5", 0, &t) == OS_OK);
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
