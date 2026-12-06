/* Standalone persistent storage handle experiment. No production test hooks.
 * Private probes count live wrappers; public operations verify their lifetime.
 * argv[1] is 0 for baseline, 1 for a persistent-handle variant.
 */
#define H5HF_FRIEND
#define H5B2_FRIEND
#include "hdf5.h"
#include "H5private.h"
#include "H5ACprivate.h"
#include "H5B2pkg.h"
#include "H5CXprivate.h"
#include "H5HFpkg.h"
#include "H5Mnativeprivate.h"
#include "H5Oprivate.h"
#include "H5VLprivate.h"

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #c);                                           \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)
static bool persistent;

static hid_t
fapl_for(H5F_close_degree_t degree)
{
    hid_t p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_fapl_sec2(p) >= 0);
    CHECK(H5Pset_libver_bounds(p, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    CHECK(H5Pset_fclose_degree(p, degree) >= 0);
    return p;
}

static hid_t
value_type(size_t bytes)
{
    hid_t t = H5Tcopy(H5T_C_S1);
    CHECK(t >= 0 && H5Tset_size(t, bytes) >= 0 && H5Tset_strpad(t, H5T_STR_NULLPAD) >= 0);
    return t;
}

static void
value_for(unsigned char *p, size_t size, uint64_t key, unsigned version)
{
    for (size_t b = 0; b < size; b++)
        p[b] = (unsigned char)((b * 37 + (size_t)key * 71 + version * 19) % 256);
}

static void
put(hid_t m, hid_t t, size_t size, uint64_t key, unsigned version)
{
    unsigned char *v = malloc(size);
    CHECK(v);
    value_for(v, size, key, version);
    CHECK(H5Mput(m, H5T_NATIVE_UINT64, &key, t, v, H5P_DEFAULT) >= 0);
    free(v);
}

static void
get(hid_t m, hid_t t, size_t size, uint64_t key, unsigned version)
{
    unsigned char *v = malloc(size + 2), *want = malloc(size);
    CHECK(v && want);
    value_for(want, size, key, version);
    memset(v, 0xa5, size + 2);
    CHECK(H5Mget(m, H5T_NATIVE_UINT64, &key, t, v + 1, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(v + 1, want, size) && v[0] == 0xa5 && v[size + 1] == 0xa5);
    free(v);
    free(want);
}

static void
count(hid_t m, hsize_t expected)
{
    hsize_t n;
    CHECK(H5Mget_count(m, &n, H5P_DEFAULT) >= 0 && n == expected);
}

static void
missing(hid_t m, hid_t t, size_t size, uint64_t key)
{
    bool           exists = true;
    herr_t         status;
    unsigned char *v = malloc(size);
    CHECK(v);
    memset(v, 0xa5, size);
    CHECK(H5Mexists(m, H5T_NATIVE_UINT64, &key, &exists, H5P_DEFAULT) >= 0 && !exists);
    H5E_BEGIN_TRY
    {
        status = H5Mget(m, H5T_NATIVE_UINT64, &key, t, v, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    for (size_t i = 0; i < size; i++)
        CHECK(v[i] == 0xa5);
    free(v);
}

static void
wrappers(hid_t m, size_t map_handles)
{
    H5CX_node_t ctx = {{0}, NULL};
    H5O_loc_t  *loc;
    H5O_map_t  *info;
    H5HF_t     *heap;
    H5B2_t     *tree;
    haddr_t     previous_tag;
    size_t      expected = 1 + (persistent ? map_handles : 0);
    CHECK(H5CX_push(&ctx) >= 0);
    CHECK((loc = H5M_native_oloc(H5VL_object(m))) != NULL);
    H5AC_tag(loc->addr, &previous_tag);
    CHECK((info = H5O_msg_read(loc, H5O_MAP_ID, NULL)) != NULL);
    CHECK(H5M_native_storage_open(loc->file, info, &heap, &tree) >= 0);
    CHECK(heap->hdr->file_rc == expected && tree->hdr->file_rc == expected);
    CHECK(heap->hdr->checksum_dblocks && heap->hdr->max_man_size == 4096);
    CHECK(heap->hdr->man_dtable.cparam.max_direct_size == 65536);
    CHECK(H5B2_close(tree) >= 0 && H5HF_close(heap) >= 0);
    H5O_msg_free(H5O_MAP_ID, info);
    H5AC_tag(previous_tag, NULL);
    CHECK(H5CX_pop(false) >= 0);
}

/* A new H5F_t must not inherit an inner huge-object B-tree tied to a freed H5F_t. */
static void
visibility(size_t bytes, bool unlink_first, bool close_creator_first)
{
    char           name[100];
    hid_t          p = fapl_for(H5F_CLOSE_WEAK), t = value_type(bytes), f, f2, a, b, c;
    const uint64_t entries = 1024;
    CHECK(snprintf(name, sizeof(name), "handle-v%zu-u%d-c%d.h5", bytes, (int)unlink_first,
                   (int)close_creator_first) > 0);
    CHECK((f = H5Fcreate(name, H5F_ACC_EXCL, H5P_DEFAULT, p)) >= 0);
    CHECK((a = H5Mcreate(f, "m", H5T_NATIVE_UINT64, t, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    CHECK((b = H5Mopen(f, "m", H5P_DEFAULT)) >= 0);
    CHECK((f2 = H5Freopen(f)) >= 0 && (c = H5Mopen(f2, "m", H5P_DEFAULT)) >= 0);
    wrappers(a, 3);
    for (uint64_t k = 0; k < entries; k++) {
        put(k % 2 ? a : c, t, bytes, k, 0);
        get(b, t, bytes, k, 0);
        if (k % 128 == 0) {
            count(a, k + 1);
            count(c, k + 1);
        }
    }
    for (uint64_t k = 0; k < entries; k += 3) {
        put(b, t, bytes, k, 1);
        get(a, t, bytes, k, 1);
        get(c, t, bytes, k, 1);
    }
    CHECK(H5Fflush(f2, H5F_SCOPE_GLOBAL) >= 0 && H5Oflush(b) >= 0);
    for (uint64_t k = 1; k < entries; k++) {
        CHECK(H5Mdelete(k % 2 ? b : c, H5T_NATIVE_UINT64, &k, H5P_DEFAULT) >= 0);
        if (k % 128 == 0) {
            missing(a, t, bytes, k);
            count(c, entries - k);
        }
    }
    count(a, 1);
    count(b, 1);
    count(c, 1);
    get(c, t, bytes, 0, 1);
    if (unlink_first)
        CHECK(H5Ldelete(f, "m", H5P_DEFAULT) >= 0);
    if (close_creator_first) {
        CHECK(H5Mclose(a) >= 0 && H5Mclose(b) >= 0);
        wrappers(c, 1);
        CHECK(H5Fclose(f) >= 0);
        get(c, t, bytes, 0, 1);
        put(c, t, bytes, 0, 2);
        get(c, t, bytes, 0, 2);
        CHECK(H5Mclose(c) >= 0 && H5Fclose(f2) >= 0);
    }
    else {
        CHECK(H5Mclose(c) >= 0 && H5Fclose(f2) >= 0);
        get(a, t, bytes, 0, 1);
        CHECK(H5Mclose(b) >= 0);
        wrappers(a, 1);
        put(a, t, bytes, 0, 2);
        get(a, t, bytes, 0, 2);
        CHECK(H5Mclose(a) >= 0 && H5Fclose(f) >= 0);
    }
    CHECK((f = H5Fopen(name, H5F_ACC_RDONLY, p)) >= 0);
    if (unlink_first)
        CHECK(H5Lexists(f, "m", H5P_DEFAULT) == 0);
    else {
        CHECK((a = H5Mopen(f, "m", H5P_DEFAULT)) >= 0);
        get(a, t, bytes, 0, 2);
        CHECK(H5Mclose(a) >= 0);
    }
    CHECK(H5Fclose(f) >= 0 && H5Tclose(t) >= 0 && H5Pclose(p) >= 0 && remove(name) == 0);
    printf("PASS visibility value_bytes=%zu unlink=%d creator_first=%d\n", bytes, (int)unlink_first,
           (int)close_creator_first);
    fflush(stdout);
}

static void
strong(size_t bytes)
{
    hid_t p = fapl_for(H5F_CLOSE_STRONG), t = value_type(bytes), f, f2, a, b, anon;
    CHECK((f = H5Fcreate("handle-strong.h5", H5F_ACC_EXCL, H5P_DEFAULT, p)) >= 0);
    CHECK((a = H5Mcreate(f, "m", H5T_NATIVE_UINT64, t, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    put(a, t, bytes, 0, 0);
    CHECK((f2 = H5Freopen(f)) >= 0 && (b = H5Mopen(f2, "m", H5P_DEFAULT)) >= 0);
    CHECK((anon = H5Mcreate_anon(f, H5T_NATIVE_UINT64, t, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    put(anon, t, bytes, 0, 1);
    CHECK(H5Fclose(f) >= 0 && H5Iis_valid(a) == 0 && H5Iis_valid(anon) == 0 && H5Iis_valid(b) > 0);
    wrappers(b, 1);
    get(b, t, bytes, 0, 0);
    put(b, t, bytes, 0, 2);
    get(b, t, bytes, 0, 2);
    CHECK(H5Fclose(f2) >= 0 && H5Iis_valid(b) == 0);
    CHECK(H5Tclose(t) >= 0 && H5Pclose(p) >= 0 && remove("handle-strong.h5") == 0);
    printf("PASS strong_close value_bytes=%zu\n", bytes);
    fflush(stdout);
}

static void
weak_and_readonly(void)
{
    hid_t         p = fapl_for(H5F_CLOSE_WEAK), t = value_type(64), f, a;
    uint64_t      k     = 0;
    unsigned char v[64] = {0};
    herr_t        status;
    CHECK((f = H5Fcreate("handle-weak.h5", H5F_ACC_EXCL, H5P_DEFAULT, p)) >= 0);
    CHECK((a = H5Mcreate(f, "m", H5T_NATIVE_UINT64, t, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    put(a, t, 64, 0, 0);
    CHECK(H5Fclose(f) >= 0);
    get(a, t, 64, 0, 0);
    put(a, t, 64, 0, 1);
    CHECK(H5Mclose(a) >= 0);
    CHECK((f = H5Fopen("handle-weak.h5", H5F_ACC_RDONLY, p)) >= 0 && (a = H5Mopen(f, "m", H5P_DEFAULT)) >= 0);
    H5E_BEGIN_TRY
    {
        status = H5Mput(a, H5T_NATIVE_UINT64, &k, t, v, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    get(a, t, 64, 0, 1);
    CHECK(H5Mclose(a) >= 0 && H5Fclose(f) >= 0 && H5Tclose(t) >= 0 && H5Pclose(p) >= 0);
    CHECK(remove("handle-weak.h5") == 0);
    puts("PASS weak_close_and_readonly");
}

static void
empty_huge(void)
{
    hid_t    p = fapl_for(H5F_CLOSE_WEAK), t = value_type(8192), f, f2, a, b;
    uint64_t k = 0;
    CHECK((f = H5Fcreate("handle-empty-huge.h5", H5F_ACC_EXCL, H5P_DEFAULT, p)) >= 0);
    CHECK((a = H5Mcreate(f, "m", H5T_NATIVE_UINT64, t, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    CHECK((f2 = H5Freopen(f)) >= 0 && (b = H5Mopen(f2, "m", H5P_DEFAULT)) >= 0);
    put(a, t, 8192, 0, 0);
    CHECK(H5Mdelete(b, H5T_NATIVE_UINT64, &k, H5P_DEFAULT) >= 0);
    count(a, 0);
    count(b, 0);
    CHECK(H5Mclose(a) >= 0 && H5Fclose(f) >= 0);
    wrappers(b, 1);
    missing(b, t, 8192, 0);
    put(b, t, 8192, 0, 1);
    get(b, t, 8192, 0, 1);
    CHECK(H5Mclose(b) >= 0 && H5Fclose(f2) >= 0);
    CHECK((f = H5Fopen("handle-empty-huge.h5", H5F_ACC_RDONLY, p)) >= 0);
    CHECK((a = H5Mopen(f, "m", H5P_DEFAULT)) >= 0);
    get(a, t, 8192, 0, 1);
    CHECK(H5Mclose(a) >= 0 && H5Fclose(f) >= 0 && H5Tclose(t) >= 0 && H5Pclose(p) >= 0);
    CHECK(remove("handle-empty-huge.h5") == 0);
    puts("PASS empty_huge_tracker_recreated_by_survivor");
}

int
main(int argc, char **argv)
{
    const size_t sizes[] = {1, 64, 4088, 4089, 8192};
    CHECK(argc == 2 && H5open() >= 0);
    persistent = atoi(argv[1]) != 0;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        for (unsigned u = 0; u < 2; u++)
            for (unsigned c = 0; c < 2; c++)
                visibility(sizes[i], u != 0, c != 0);
    strong(64);
    strong(8192);
    weak_and_readonly();
    empty_huge();
    CHECK(H5close() >= 0);
    puts("All persistent-handle checks passed.");
    return 0;
}
