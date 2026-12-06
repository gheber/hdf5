/*
 * Standalone checks for the GET heap-read reuse experiment. Run in a fresh
 * external directory against each library variant. Private queries verify the
 * actual heap ID class; malformed pairs use valid heap objects, not forged IDs.
 */
#define H5HF_FRIEND
#include "hdf5.h"
#include "H5private.h"
#include "H5ACprivate.h"
#include "H5CXprivate.h"
#include "H5HFpkg.h"
#include "H5Mnativeprivate.h"
#include "H5Oprivate.h"
#include "H5VLprivate.h"

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED %s line %d\n", #c, __LINE__);                                            \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)

static const unsigned char keys[2][8] = {{0xcc, 0x27, 0, 0, 0, 0, 0, 0}, {0xc7, 0xcf, 1, 0, 0, 0, 0, 0}};

static herr_t
copy_record(const void *record, void *out)
{
    *(H5M_native_rec_t *)out = *(const H5M_native_rec_t *)record;
    return 0;
}

static herr_t
replace_record(void *record, void *in, bool *changed)
{
    *(H5M_native_rec_t *)record = *(const H5M_native_rec_t *)in;
    *changed                    = true;
    return 0;
}

static hid_t
make_fapl(void)
{
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(fapl >= 0 && H5Pset_fapl_sec2(fapl) >= 0);
    CHECK(H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    return fapl;
}

static hid_t
string_type(size_t size)
{
    hid_t type = H5Tcopy(H5T_C_S1);
    CHECK(type >= 0 && H5Tset_size(type, size) >= 0);
    CHECK(H5Tset_strpad(type, H5T_STR_NULLPAD) >= 0);
    return type;
}

static void
fill_value(unsigned char *value, size_t len, unsigned version)
{
    for (size_t i = 0; i < len; i++)
        value[i] = (unsigned char)((i * 37 + version * 71) % 256);
}

static void
verify_get(hid_t map, hid_t kt, hid_t vt, unsigned which, size_t len, unsigned version)
{
    unsigned char  key[8], saved[8];
    unsigned char *out = malloc(len + 2), *expected = malloc(len);
    CHECK(out && expected);
    memcpy(key, keys[which], sizeof(key));
    memcpy(saved, key, sizeof(key));
    fill_value(expected, len, version);
    memset(out, 0xa5, len + 2);
    CHECK(H5Mget(map, kt, key, vt, out + 1, H5P_DEFAULT) >= 0);
    CHECK(!memcmp(out + 1, expected, len) && out[0] == 0xa5 && out[len + 1] == 0xa5);
    CHECK(!memcmp(key, saved, sizeof(key)));
    free(expected);
    free(out);
}

static void
verify_missing(hid_t map, hid_t kt, hid_t vt, unsigned which, size_t len)
{
    unsigned char *out = malloc(len + 2);
    herr_t         status;
    bool           exists = true;
    CHECK(out);
    memset(out, 0xa5, len + 2);
    H5E_BEGIN_TRY
    {
        status = H5Mget(map, kt, keys[which], vt, out + 1, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    for (size_t i = 0; i < len + 2; i++)
        CHECK(out[i] == 0xa5);
    CHECK(H5Mexists(map, kt, keys[which], &exists, H5P_DEFAULT) >= 0 && !exists);
    free(out);
}

static unsigned
verify_heap_class(hid_t map, size_t pair_size)
{
    H5CX_node_t      ctx = {{0}, NULL};
    H5O_loc_t       *loc;
    H5O_map_t       *info;
    H5HF_t          *heap;
    H5B2_t          *tree;
    H5M_native_ud_t  ud = {0};
    H5M_native_rec_t record;
    bool             found = false;
    size_t           len;
    unsigned         kind, expected;

    CHECK(H5CX_push(&ctx) >= 0);
    CHECK((loc = H5M_native_oloc(H5VL_object(map))) != NULL);
    CHECK(H5AC_ignore_tags(loc->file) >= 0);
    CHECK((info = H5O_msg_read(loc, H5O_MAP_ID, NULL)) != NULL);
    CHECK(H5M_native_storage_open(loc->file, info, &heap, &tree) >= 0);
    ud.heap      = heap;
    ud.key       = keys[0];
    ud.key_size  = sizeof(keys[0]);
    ud.pair_size = pair_size;
    ud.rec.hash  = H5_checksum_lookup3(ud.key, ud.key_size, info->seed);
    CHECK(H5B2_find(tree, &ud, &found, copy_record, &record) >= 0 && found);
    CHECK(H5HF_get_obj_len(heap, record.id, &len) >= 0 && len == pair_size);
    kind     = record.id[0] & H5HF_ID_TYPE_MASK;
    expected = pair_size <= heap->hdr->tiny_max_len   ? H5HF_ID_TYPE_TINY
               : pair_size <= heap->hdr->max_man_size ? H5HF_ID_TYPE_MAN
                                                      : H5HF_ID_TYPE_HUGE;
    CHECK(kind == expected && heap->hdr->checksum_dblocks);
    CHECK(heap->hdr->max_man_size == 4096);
    CHECK(H5B2_close(tree) >= 0 && H5HF_close(heap) >= 0);
    H5O_msg_free(H5O_MAP_ID, info);
    CHECK(H5CX_pop(false) >= 0);
    return kind;
}

static void
collision_case(size_t len)
{
    char           filename[80];
    hid_t          fapl = make_fapl(), kt = string_type(8), vt = string_type(len);
    hid_t          file, first, second;
    unsigned char *value = malloc(len), *alias = malloc(len + 2);
    unsigned       kind;
    hsize_t        count;
    CHECK(value && alias);
    CHECK(snprintf(filename, sizeof(filename), "reuse_v%zu.h5", len) > 0);
    CHECK((file = H5Fcreate(filename, H5F_ACC_EXCL, H5P_DEFAULT, fapl)) >= 0);
    CHECK((first = H5Mcreate(file, "m", kt, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    CHECK((second = H5Mopen(file, "m", H5P_DEFAULT)) >= 0);
    for (unsigned i = 0; i < 2; i++) {
        fill_value(value, len, i);
        CHECK(H5Mput(first, kt, keys[i], vt, value, H5P_DEFAULT) >= 0);
    }
    kind = verify_heap_class(first, 8 + len);
    /* Both colliding keys become cached extrema after repeated alternating reads. */
    for (unsigned i = 0; i < 24; i++)
        verify_get(first, kt, vt, i % 2, len, i % 2);
    if (len >= 8) {
        memset(alias, 0xa5, len + 2);
        memcpy(alias + 1, keys[1], 8);
        fill_value(value, len, 1);
        CHECK(H5Mget(first, kt, alias + 1, vt, alias + 1, H5P_DEFAULT) >= 0);
        CHECK(!memcmp(alias + 1, value, len) && alias[0] == 0xa5 && alias[len + 1] == 0xa5);
    }
    fill_value(value, len, 2);
    CHECK(H5Mput(second, kt, keys[0], vt, value, H5P_DEFAULT) >= 0);
    verify_get(first, kt, vt, 0, len, 2);
    verify_get(first, kt, vt, 1, len, 1);
    CHECK(H5Mdelete(second, kt, keys[1], H5P_DEFAULT) >= 0);
    verify_missing(first, kt, vt, 1, len);
    verify_get(first, kt, vt, 0, len, 2);
    CHECK(H5Mget_count(first, &count, H5P_DEFAULT) >= 0 && count == 1);
    CHECK(H5Mclose(first) >= 0 && H5Mclose(second) >= 0 && H5Fclose(file) >= 0);
    CHECK((file = H5Fopen(filename, H5F_ACC_RDONLY, fapl)) >= 0);
    CHECK((first = H5Mopen(file, "m", H5P_DEFAULT)) >= 0);
    verify_get(first, kt, vt, 0, len, 2);
    verify_missing(first, kt, vt, 1, len);
    CHECK(H5Mclose(first) >= 0 && H5Fclose(file) >= 0);
    CHECK(H5Tclose(kt) >= 0 && H5Tclose(vt) >= 0 && H5Pclose(fapl) >= 0);
    CHECK(remove(filename) == 0);
    free(value);
    free(alias);
    printf("PASS collision value_bytes=%zu pair_bytes=%zu heap_class=%u\n", len, len + 8, kind);
}

/* A one-record tree avoids comparing another object's correct length during restore. */
static void
swap_pair(hid_t map, size_t query_size, size_t replacement_size, H5M_native_rec_t *saved,
          H5M_native_rec_t *temporary, bool restore)
{
    H5CX_node_t     ctx = {{0}, NULL};
    H5O_loc_t      *loc;
    H5O_map_t      *info;
    H5HF_t         *heap;
    H5B2_t         *tree;
    H5M_native_ud_t ud    = {0};
    bool            found = false;
    unsigned char  *pair  = NULL;

    CHECK(H5CX_push(&ctx) >= 0);
    CHECK((loc = H5M_native_oloc(H5VL_object(map))) != NULL);
    CHECK(H5AC_ignore_tags(loc->file) >= 0);
    CHECK((info = H5O_msg_read(loc, H5O_MAP_ID, NULL)) != NULL);
    CHECK(H5M_native_storage_open(loc->file, info, &heap, &tree) >= 0);
    ud.heap      = heap;
    ud.key       = keys[0];
    ud.key_size  = sizeof(keys[0]);
    ud.pair_size = query_size;
    ud.rec.hash  = H5_checksum_lookup3(ud.key, ud.key_size, info->seed);
    if (!restore) {
        CHECK(H5B2_find(tree, &ud, &found, copy_record, saved) >= 0 && found);
        CHECK((pair = calloc(1, replacement_size)) != NULL && replacement_size >= 8);
        memcpy(pair, keys[0], 8);
        temporary->hash = saved->hash;
        CHECK(H5HF_insert(heap, replacement_size, pair, temporary->id) >= 0);
        CHECK(H5B2_modify(tree, &ud, false, replace_record, temporary) >= 0);
        free(pair);
    }
    else {
        CHECK(H5B2_modify(tree, &ud, false, replace_record, saved) >= 0);
        CHECK(H5HF_remove(heap, temporary->id) >= 0);
    }
    CHECK(H5B2_close(tree) >= 0 && H5HF_close(heap) >= 0);
    H5O_msg_free(H5O_MAP_ID, info);
    CHECK(H5CX_pop(false) >= 0);
}

static void
malformed_case(size_t len, bool longer)
{
    char             filename[80];
    hid_t            fapl = make_fapl(), kt = string_type(8), vt = string_type(len);
    hid_t            file, map;
    unsigned char   *value = malloc(len), *out = malloc(len + 2);
    H5M_native_rec_t saved, temporary;
    size_t           actual = longer ? len + 9 : len + 7;
    herr_t           status;
    CHECK(value && out);
    CHECK(snprintf(filename, sizeof(filename), "reuse_bad_v%zu_%u.h5", len, (unsigned)longer) > 0);
    CHECK((file = H5Fcreate(filename, H5F_ACC_EXCL, H5P_DEFAULT, fapl)) >= 0);
    CHECK((map = H5Mcreate(file, "m", kt, vt, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    fill_value(value, len, 3);
    CHECK(H5Mput(map, kt, keys[0], vt, value, H5P_DEFAULT) >= 0);
    swap_pair(map, len + 8, actual, &saved, &temporary, false);
    memset(out, 0xa5, len + 2);
    H5E_BEGIN_TRY
    {
        status = H5Mget(map, kt, keys[0], vt, out + 1, H5P_DEFAULT);
    }
    H5E_END_TRY
    CHECK(status < 0);
    for (size_t i = 0; i < len + 2; i++)
        CHECK(out[i] == 0xa5);
    swap_pair(map, actual, 0, &saved, &temporary, true);
    verify_get(map, kt, vt, 0, len, 3);
    CHECK(H5Mclose(map) >= 0 && H5Fclose(file) >= 0);
    CHECK(H5Tclose(kt) >= 0 && H5Tclose(vt) >= 0 && H5Pclose(fapl) >= 0);
    CHECK(remove(filename) == 0);
    free(value);
    free(out);
    printf("PASS malformed expected=%zu actual=%zu output_preserved=yes restored=yes\n", len + 8, actual);
}

int
main(void)
{
    const size_t sizes[]     = {1, 7, 8, 64, 4088, 4089, 8192, 1048568};
    const size_t bad_sizes[] = {1, 64, 8192};
    CHECK(H5open() >= 0);
    CHECK(H5_checksum_lookup3(keys[0], 8, 0) == H5_checksum_lookup3(keys[1], 8, 0));
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        collision_case(sizes[i]);
    for (size_t i = 0; i < sizeof(bad_sizes) / sizeof(bad_sizes[0]); i++) {
        malformed_case(bad_sizes[i], false);
        malformed_case(bad_sizes[i], true);
    }
    CHECK(H5close() >= 0);
    puts("All heap-read reuse checks passed.");
    return 0;
}
