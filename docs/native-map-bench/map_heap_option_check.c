/* Standalone tests for the isolated map heap block creation option.
 * Run in a fresh external directory. Private reads retain normal metadata tags.
 * This is not a permanent library test and does not alter global heap defaults.
 */
#define H5HF_FRIEND
#define H5B2_FRIEND
#include "map_heap_option.h"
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
static unsigned groups;
static void
passed(const char *name)
{
    groups++;
    printf("PASS %s\n", name);
    fflush(stdout);
}

static hid_t
fapl(void)
{
    hid_t p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_fapl_sec2(p) >= 0);
    CHECK(H5Pset_libver_bounds(p, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    return p;
}

static void
properties(void)
{
    const size_t bad[]  = {0, 1, 1024, 4096, 8191, 8193, 12288, 65535, 65537, 131072, SIZE_MAX};
    const size_t caps[] = {8192, 16384, 32768, 65536};
    hid_t        p = H5Pcreate(H5P_MAP_CREATE), wrong = H5Pcreate(H5P_MAP_ACCESS);
    size_t       got = 0;
    CHECK(p >= 0 && wrong >= 0);
    CHECK(H5Pget_map_heap_block_size(p, &got) >= 0 && got == 65536);
    CHECK(H5Pget_map_heap_block_size(H5P_MAP_CREATE_DEFAULT, &got) >= 0 && got == 65536);
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        size_t encoded_size = 0;
        void  *encoded;
        hid_t  copy, decoded;
        CHECK(H5Pset_map_heap_block_size(p, caps[i]) >= 0);
        CHECK(H5Pget_map_heap_block_size(p, &got) >= 0 && got == caps[i]);
        CHECK((copy = H5Pcopy(p)) >= 0 && H5Pequal(copy, p) > 0);
        CHECK(H5Pencode2(p, NULL, &encoded_size, H5P_DEFAULT) >= 0 && encoded_size > 0);
        CHECK((encoded = malloc(encoded_size)) != NULL);
        CHECK(H5Pencode2(p, encoded, &encoded_size, H5P_DEFAULT) >= 0);
        CHECK((decoded = H5Pdecode(encoded)) >= 0);
        CHECK(H5Pget_map_heap_block_size(decoded, &got) >= 0 && got == caps[i]);
        CHECK(H5Pequal(decoded, p) > 0);
        CHECK(H5Pset_map_heap_block_size(copy, 65536) >= 0);
        CHECK(H5Pget_map_heap_block_size(p, &got) >= 0 && got == caps[i]);
        CHECK(H5Pclose(copy) >= 0 && H5Pclose(decoded) >= 0);
        free(encoded);
    }
    CHECK(H5Pset_map_heap_block_size(p, 8192) >= 0);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        herr_t status;
        H5E_BEGIN_TRY
        {
            status = H5Pset_map_heap_block_size(p, bad[i]);
        }
        H5E_END_TRY
        CHECK(status < 0 && H5Pget_map_heap_block_size(p, &got) >= 0 && got == 8192);
    }
    {
        herr_t a, b, c, d, e;
        got = 123;
        H5E_BEGIN_TRY
        {
            a = H5Pset_map_heap_block_size(wrong, 8192);
            b = H5Pget_map_heap_block_size(wrong, &got);
            c = H5Pget_map_heap_block_size(p, NULL);
            d = H5Pset_map_heap_block_size(H5I_INVALID_HID, 8192);
            e = H5Pget_map_heap_block_size(H5I_INVALID_HID, &got);
        }
        H5E_END_TRY
        CHECK(a < 0 && b < 0 && c < 0 && d < 0 && e < 0 && got == 123);
    }
    CHECK(H5Pget_map_heap_block_size(H5P_MAP_CREATE_DEFAULT, &got) >= 0 && got == 65536);
    CHECK(H5Pclose(p) >= 0 && H5Pclose(wrong) >= 0);
    passed("creation property validation, defaults, copying and encoding");
}

static herr_t
record_copy(const void *record, void *data)
{
    *(H5M_native_rec_t *)data = *(const H5M_native_rec_t *)record;
    return 0;
}

static void
geometry(hid_t m, size_t cap, hsize_t count, unsigned id_type)
{
    H5CX_node_t      ctx = {{0}, NULL};
    H5O_loc_t       *loc;
    H5O_map_t       *info;
    H5HF_t          *heap;
    H5B2_t          *tree;
    haddr_t          tag;
    H5M_native_rec_t record;
    hid_t            cp;
    size_t           stored = 0;
    CHECK((cp = H5Mget_create_plist(m)) >= 0);
    CHECK(H5Pget_map_heap_block_size(cp, &stored) >= 0 && stored == cap);
    CHECK(H5Pclose(cp) >= 0);
    CHECK(H5CX_push(&ctx) >= 0 && (loc = H5M_native_oloc(H5VL_object(m))) != NULL);
    H5AC_tag(loc->addr, &tag);
    CHECK((info = H5O_msg_read(loc, H5O_MAP_ID, NULL)) != NULL);
    CHECK(H5M_native_storage_open(loc->file, info, &heap, &tree) >= 0);
    CHECK(heap->hdr->man_dtable.cparam.max_direct_size == cap);
    CHECK(heap->hdr->man_dtable.cparam.start_block_size == 1024);
    CHECK(heap->hdr->man_dtable.cparam.width == 4 && heap->hdr->man_dtable.cparam.max_index == 40);
    CHECK(heap->hdr->checksum_dblocks && heap->hdr->max_man_size == 4096 && heap->hdr->id_len == 16);
    CHECK(heap->hdr->file_rc == 1 && tree->hdr->file_rc == 1);
    if (count) {
        CHECK(H5B2_index(tree, H5_ITER_INC, 0, record_copy, &record) >= 0);
        CHECK((record.id[0] & H5HF_ID_TYPE_MASK) == id_type);
        CHECK((id_type == H5HF_ID_TYPE_TINY   ? heap->hdr->tiny_nobjs
               : id_type == H5HF_ID_TYPE_HUGE ? heap->hdr->huge_nobjs
                                              : heap->hdr->man_nobjs) == count);
    }
    CHECK(H5B2_close(tree) >= 0 && H5HF_close(heap) >= 0);
    H5O_msg_free(H5O_MAP_ID, info);
    H5AC_tag(tag, NULL);
    CHECK(H5CX_pop(false) >= 0);
}

static void
make_value(unsigned char *v, size_t bytes, uint64_t key, unsigned version)
{
    for (size_t b = 0; b < bytes; b++)
        v[b] = (unsigned char)((b * 37 + (size_t)key * 71 + version * 19) % 256);
}

static void
put(hid_t m, hid_t type, size_t bytes, uint64_t key, unsigned version)
{
    unsigned char *v = malloc(bytes);
    CHECK(v);
    make_value(v, bytes, key, version);
    CHECK(H5Mput(m, H5T_NATIVE_UINT64, &key, type, v, H5P_DEFAULT) >= 0);
    free(v);
}

static void
get(hid_t m, hid_t type, size_t bytes, uint64_t key, unsigned version)
{
    unsigned char *v = malloc(bytes + 2), *expected = malloc(bytes);
    CHECK(v && expected);
    memset(v, 0xa5, bytes + 2);
    make_value(expected, bytes, key, version);
    CHECK(H5Mget(m, H5T_NATIVE_UINT64, &key, type, v + 1, H5P_DEFAULT) >= 0);
    CHECK(memcmp(v + 1, expected, bytes) == 0 && v[0] == 0xa5 && v[bytes + 1] == 0xa5);
    free(v);
    free(expected);
}

typedef struct iter_t {
    unsigned char *seen;
    size_t         n, count;
} iter_t;
static herr_t
visit(hid_t map, const void *key, void *data)
{
    iter_t  *it = data;
    uint64_t k;
    (void)map;
    memcpy(&k, key, sizeof(k));
    CHECK(k < it->n - 1 || k == it->n + 1);
    CHECK(!it->seen[k]);
    it->seen[k] = 1;
    it->count++;
    return 0;
}

static void
verify_contents(hid_t m, hid_t type, size_t bytes, size_t n)
{
    hsize_t  count, index = 0;
    bool     exists  = true;
    uint64_t missing = n - 1;
    iter_t   it      = {calloc(n + 2, 1), n, 0};
    CHECK(it.seen);
    CHECK(H5Mget_count(m, &count, H5P_DEFAULT) >= 0 && count == n);
    for (uint64_t k = 0; k < n - 1; k++)
        get(m, type, bytes, k, k == 0 ? 1 : 0);
    get(m, type, bytes, n + 1, 2);
    CHECK(H5Mexists(m, H5T_NATIVE_UINT64, &missing, &exists, H5P_DEFAULT) >= 0 && !exists);
    CHECK(H5Miterate(m, &index, H5T_NATIVE_UINT64, visit, &it, H5P_DEFAULT) >= 0 && index == n &&
          it.count == n);
    free(it.seen);
}

static void
one_case(hid_t file, hid_t destination, hid_t p, size_t cap, size_t bytes)
{
    char     name[80], empty[80];
    hid_t    cp = H5Pcreate(H5P_MAP_CREATE), type = H5Tcopy(H5T_C_S1), m, other, copy, reopened;
    size_t   n       = bytes == 64 ? 1024 : 24;
    unsigned id_type = bytes == 1 ? H5HF_ID_TYPE_TINY : bytes > 4088 ? H5HF_ID_TYPE_HUGE : H5HF_ID_TYPE_MAN;
    uint64_t last    = n - 1;
    CHECK(cp >= 0 && type >= 0 && H5Tset_size(type, bytes) >= 0 && H5Tset_strpad(type, H5T_STR_NULLPAD) >= 0);
    CHECK(H5Pset_map_heap_block_size(cp, cap) >= 0);
    CHECK(snprintf(name, sizeof(name), "m_c%zu_v%zu", cap, bytes) > 0);
    CHECK(snprintf(empty, sizeof(empty), "empty_c%zu_v%zu", cap, bytes) > 0);
    CHECK((m = H5Mcreate(file, name, H5T_NATIVE_UINT64, type, H5P_DEFAULT, cp, H5P_DEFAULT)) >= 0);
    CHECK(H5Pset_map_heap_block_size(cp, cap == 8192 ? 65536 : 8192) >= 0);
    geometry(m, cap, 0, 0);
    CHECK(H5Ocopy(file, name, destination, empty, H5P_DEFAULT, H5P_DEFAULT) >= 0);
    CHECK((copy = H5Mopen(destination, empty, H5P_DEFAULT)) >= 0);
    geometry(copy, cap, 0, 0);
    CHECK(H5Mclose(copy) >= 0);
    CHECK((reopened = H5Freopen(file)) >= 0 && (other = H5Mopen(reopened, name, H5P_DEFAULT)) >= 0);
    for (uint64_t k = 0; k < n; k++)
        put(m, type, bytes, k, 0);
    put(other, type, bytes, 0, 1);
    get(m, type, bytes, 0, 1);
    CHECK(H5Mdelete(other, H5T_NATIVE_UINT64, &last, H5P_DEFAULT) >= 0);
    put(m, type, bytes, n + 1, 2);
    verify_contents(other, type, bytes, n);
    geometry(m, cap, n, id_type);
    CHECK(H5Mclose(other) >= 0 && H5Fclose(reopened) >= 0);
    CHECK(H5Ocopy(file, name, destination, name, H5P_DEFAULT, H5P_DEFAULT) >= 0);
    CHECK((copy = H5Mopen(destination, name, H5P_DEFAULT)) >= 0);
    geometry(copy, cap, n, id_type);
    verify_contents(copy, type, bytes, n);
    CHECK(H5Mclose(copy) >= 0 && H5Mclose(m) >= 0 && H5Pclose(cp) >= 0 && H5Tclose(type) >= 0);
    (void)p;
    printf("PASS cap=%zu value=%zu updates, visibility, iteration, heap class and empty/populated copy\n",
           cap, bytes);
    groups++;
    fflush(stdout);
}

static void
reopen_case(hid_t f, hid_t dst, size_t cap, size_t bytes)
{
    char     name[80];
    hid_t    type    = H5Tcopy(H5T_C_S1), m;
    size_t   n       = bytes == 64 ? 1024 : 24;
    unsigned id_type = bytes == 1 ? H5HF_ID_TYPE_TINY : bytes > 4088 ? H5HF_ID_TYPE_HUGE : H5HF_ID_TYPE_MAN;
    CHECK(type >= 0 && H5Tset_size(type, bytes) >= 0 && H5Tset_strpad(type, H5T_STR_NULLPAD) >= 0);
    CHECK(snprintf(name, sizeof(name), "m_c%zu_v%zu", cap, bytes) > 0);
    CHECK((m = H5Mopen(f, name, H5P_DEFAULT)) >= 0);
    geometry(m, cap, n, id_type);
    verify_contents(m, type, bytes, n);
    CHECK(H5Mclose(m) >= 0);
    CHECK((m = H5Mopen(dst, name, H5P_DEFAULT)) >= 0);
    geometry(m, cap, n, id_type);
    verify_contents(m, type, bytes, n);
    CHECK(H5Mclose(m) >= 0);
    CHECK(H5Tclose(type) >= 0);
}

/* Private mutation of the stored scalar on an EMPTY map; the original is restored before any flush or close.
 */
static void
stored_cap_controls(hid_t f, hid_t dst, size_t cap)
{
    const hsize_t bad[] = {4096, 12288, 131072};
    char          name[80];
    hid_t         cp = H5Pcreate(H5P_MAP_CREATE), m;
    CHECK(cp >= 0 && H5Pset_map_heap_block_size(cp, cap) >= 0);
    CHECK(snprintf(name, sizeof(name), "stored_c%zu", cap) > 0);
    CHECK((m = H5Mcreate(f, name, H5T_NATIVE_UINT64, H5T_NATIVE_INT, H5P_DEFAULT, cp, H5P_DEFAULT)) >= 0);
    CHECK(H5Pclose(cp) >= 0);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        H5CX_node_t ctx = {{0}, NULL};
        H5O_loc_t  *loc;
        H5O_map_t  *info;
        H5HF_t     *heap;
        H5B2_t     *tree;
        haddr_t     tag;
        hsize_t     original;
        hid_t       plist;
        herr_t      st_copy;
        char        dname[96];
        CHECK(snprintf(dname, sizeof(dname), "%s_bad%zu", name, i) > 0);
        CHECK(H5CX_push(&ctx) >= 0 && (loc = H5M_native_oloc(H5VL_object(m))) != NULL);
        H5AC_tag(loc->addr, &tag);
        CHECK((info = H5O_msg_read(loc, H5O_MAP_ID, NULL)) != NULL);
        CHECK(H5M_native_storage_open(loc->file, info, &heap, &tree) >= 0);
        original = heap->hdr->man_dtable.cparam.max_direct_size;
        CHECK(original == cap);
        heap->hdr->man_dtable.cparam.max_direct_size = bad[i];
        H5AC_tag(tag, NULL);
        CHECK(H5CX_pop(false) >= 0);
        H5E_BEGIN_TRY
        {
            plist   = H5Mget_create_plist(m);
            st_copy = H5Ocopy(f, name, dst, dname, H5P_DEFAULT, H5P_DEFAULT);
        }
        H5E_END_TRY
        CHECK(plist < 0 && st_copy < 0 && H5Lexists(dst, dname, H5P_DEFAULT) == 0);
        CHECK(H5CX_push(&ctx) >= 0);
        H5AC_tag(loc->addr, &tag);
        heap->hdr->man_dtable.cparam.max_direct_size = original;
        CHECK(H5B2_close(tree) >= 0 && H5HF_close(heap) >= 0);
        H5O_msg_free(H5O_MAP_ID, info);
        H5AC_tag(tag, NULL);
        CHECK(H5CX_pop(false) >= 0);
        geometry(m, cap, 0, 0);
    }
    put(m, H5T_NATIVE_INT, sizeof(int), 7, 0);
    get(m, H5T_NATIVE_INT, sizeof(int), 7, 0);
    CHECK(H5Mclose(m) >= 0);
    printf("PASS cap=%zu stored-scalar mutation controls on empty map\n", cap);
    groups++;
    fflush(stdout);
}

int
main(void)
{
    const size_t caps[] = {65536, 32768, 16384, 8192}, values[] = {1, 64, 4088, 4089, 8192};
    hid_t        p, f, dst, cp, m;
    size_t       invalid = 4096;
    CHECK(H5open() >= 0);
    properties();
    p = fapl();
    CHECK((f = H5Fcreate("option-source.h5", H5F_ACC_EXCL, H5P_DEFAULT, p)) >= 0);
    CHECK((dst = H5Fcreate("option-copy.h5", H5F_ACC_EXCL, H5P_DEFAULT, p)) >= 0);
    CHECK((cp = H5Pcreate(H5P_MAP_CREATE)) >= 0 && H5Pset(cp, MAP_HEAP_OPTION_NAME, &invalid) >= 0);
    H5E_BEGIN_TRY
    {
        m = H5Mcreate(f, "invalid", H5T_NATIVE_UINT64, H5T_NATIVE_INT, H5P_DEFAULT, cp, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(m < 0 && H5Lexists(f, "invalid", H5P_DEFAULT) == 0 && H5Pclose(cp) >= 0);
    CHECK((m = H5Mcreate(f, "default", H5T_NATIVE_UINT64, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT,
                         H5P_DEFAULT)) >= 0);
    geometry(m, 65536, 0, 0);
    CHECK(H5Mclose(m) >= 0);
    CHECK((cp = H5Pcreate(H5P_MAP_CREATE)) >= 0 && H5Pset_map_heap_block_size(cp, 8192) >= 0);
    CHECK((m = H5Mcreate_anon(f, H5T_NATIVE_UINT64, H5T_NATIVE_INT, cp, H5P_DEFAULT)) >= 0);
    geometry(m, 8192, 0, 0);
    CHECK(H5Olink(m, f, "anonymous", H5P_DEFAULT, H5P_DEFAULT) >= 0);
    CHECK(H5Mclose(m) >= 0 && H5Pclose(cp) >= 0);
    passed("invalid generic property rejected before link, unchanged default and anonymous creation");
    for (size_t c = 0; c < 4; c++)
        for (size_t v = 0; v < 5; v++)
            one_case(f, dst, p, caps[c], values[v]);
    for (size_t c = 0; c < 4; c++)
        stored_cap_controls(f, dst, caps[c]);
    CHECK(H5Fclose(f) >= 0 && H5Fclose(dst) >= 0);
    CHECK((f = H5Fopen("option-source.h5", H5F_ACC_RDONLY, p)) >= 0);
    CHECK((dst = H5Fopen("option-copy.h5", H5F_ACC_RDONLY, p)) >= 0);
    for (size_t c = 0; c < 4; c++)
        for (size_t v = 0; v < 5; v++)
            reopen_case(f, dst, caps[c], values[v]);
    CHECK((m = H5Mopen(f, "default", H5P_DEFAULT)) >= 0);
    geometry(m, 65536, 0, 0);
    CHECK(H5Mclose(m) >= 0);
    CHECK((m = H5Mopen(f, "anonymous", H5P_DEFAULT)) >= 0);
    geometry(m, 8192, 0, 0);
    CHECK(H5Mclose(m) >= 0);
    CHECK(H5Fclose(f) >= 0 && H5Fclose(dst) >= 0 && H5Pclose(p) >= 0);
    CHECK(remove("option-source.h5") == 0 && remove("option-copy.h5") == 0);
    passed("read-only reopen preserves source, copy, default and anonymous geometry and bytes");
    CHECK(H5close() >= 0);
    printf("All %u creation-option groups passed.\n", groups);
    return 0;
}
