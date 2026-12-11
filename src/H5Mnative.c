/* Copyright by The HDF Group. All rights reserved.
 * See the LICENSE file in the source distribution for terms of use.
 */

/* Experimental serial native maps. The index and heap are opened per operation,
 * so no per-handle copy of mutable storage state can hide another handle's writes.
 */
#include "H5Mmodule.h"
#define H5O_FRIEND
#define H5B2_FRIEND
#define H5T_FRIEND

#include "H5private.h"
#include "H5B2pkg.h"
#include "H5CXprivate.h"
#include "H5Eprivate.h"
#include "H5FOprivate.h"
#include "H5Iprivate.h"
#include "H5Lprivate.h"
#include "H5MMprivate.h"
#include "H5Mnativeprivate.h"
#include "H5Opkg.h"
#include "H5Pprivate.h"
#include "H5Tpkg.h"

typedef struct H5M_native_shared_t {
    size_t count;
} H5M_native_shared_t;

struct H5M_native_t {
    H5O_loc_t            oloc;
    H5G_name_t           path;
    H5O_map_t           *info;
    H5M_native_shared_t *shared;
    hid_t                mapl_id;
};

static H5M_native_t *H5M__native_create(H5F_t *f, const H5M_native_create_t *crt);
static void         *H5M__obj_open(const H5G_loc_t *loc, H5I_type_t *opened_type);
static void         *H5M__obj_create(H5F_t *f, void *crt, H5G_loc_t *loc);
static H5O_loc_t    *H5M__obj_oloc(hid_t id);
static htri_t        H5M__obj_isa(const H5O_t *oh);
static herr_t        H5M__obj_size(const H5O_loc_t *loc, H5O_t *oh, H5_ih_info_t *size);

const H5O_obj_class_t H5O_OBJ_MAP[1] = {{H5O_TYPE_MAP, "map", NULL, NULL, H5M__obj_isa, H5M__obj_open,
                                         H5M__obj_create, H5M__obj_oloc, H5M__obj_size, NULL}};

static herr_t
H5M__heap_open(H5F_t *f, const H5O_map_t *info, H5HF_t **heap)
{
    size_t id_len;
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    *heap = NULL;
    if (NULL == (*heap = H5HF_open(f, info->heap_addr)) || H5HF_get_id_len(*heap, &id_len) < 0 ||
        id_len != H5M_NATIVE_HEAP_ID_LEN)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map heap identifier width");
    if (H5HF_get_max_direct_size(*heap) != info->heap_block_size)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "map heap block size does not match its layout");
done:
    if (ret_value < 0 && *heap) {
        H5HF_close(*heap);
        *heap = NULL;
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

static herr_t
H5M__tree_open(H5F_t *f, const H5O_map_t *info, H5B2_t **tree)
{
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    *tree = NULL;
    if (NULL == (*tree = H5B2_open_checked(f, info->index_addr, NULL, H5M_BT2)) ||
        (*tree)->hdr->cls->id != H5B2_MAP_ID || (*tree)->hdr->rrec_size != H5M_NATIVE_RECORD_SIZE)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map index class or record width");
done:
    if (ret_value < 0 && *tree) {
        H5B2_close(*tree);
        *tree = NULL;
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

/* Validate both storage headers before invoking any record callbacks.
 * An unmaterialized map succeeds with both handles set to NULL. */
herr_t
H5M_native_storage_open(H5F_t *f, const H5O_map_t *info, H5HF_t **heap, H5B2_t **tree)
{
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_NOAPI(FAIL)
    *heap = NULL;
    *tree = NULL;
    if (H5_addr_defined(info->heap_addr) != H5_addr_defined(info->index_addr))
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "inconsistent map storage addresses");
    if (!H5M_valid_heap_block_size(info->heap_block_size))
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map heap block size");
    if (!H5_addr_defined(info->heap_addr))
        HGOTO_DONE(SUCCEED);
    if (H5M__heap_open(f, info, heap) < 0 || H5M__tree_open(f, info, tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid native map storage");
done:
    if (ret_value < 0) {
        if (*tree)
            H5B2_close(*tree);
        if (*heap)
            H5HF_close(*heap);
        *tree = NULL;
        *heap = NULL;
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

static herr_t
H5M__check_file(H5F_t *f, bool write)
{
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    if (write && !(H5F_INTENT(f) & H5F_ACC_RDWR))
        HGOTO_ERROR(H5E_MAP, H5E_WRITEERROR, FAIL, "map file is read-only");
    if (H5F_INTENT(f) & (H5F_ACC_SWMR_WRITE | H5F_ACC_SWMR_READ))
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "native map prototype does not support SWMR");
    if (H5F_HAS_FEATURE(f, H5FD_FEAT_HAS_MPI))
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "native map prototype is serial only");
    if (H5F_HIGH_BOUND(f) < H5F_LIBVER_LATEST)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "native map prototype requires latest format high bound");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

/* The caller owns any handles and addresses returned, even on failure. */
static herr_t
H5M__storage_create(H5F_t *f, H5O_map_t *info, H5HF_t **heap, H5B2_t **tree)
{
    H5HF_create_t hc        = {0};
    H5B2_create_t bc        = {H5M_BT2, 4096, H5M_NATIVE_RECORD_SIZE, 100, 40};
    herr_t        ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE
    assert(!H5_addr_defined(info->heap_addr) && !H5_addr_defined(info->index_addr));
    hc.managed.width            = H5O_FHEAP_MAN_WIDTH;
    hc.managed.start_block_size = H5O_FHEAP_MAN_START_BLOCK_SIZE;
    hc.managed.max_direct_size  = info->heap_block_size;
    hc.managed.max_index        = H5O_FHEAP_MAN_MAX_INDEX;
    hc.managed.start_root_rows  = H5O_FHEAP_MAN_START_ROOT_ROWS;
    hc.checksum_dblocks         = true;
    hc.max_man_size             = H5O_FHEAP_MAX_MAN_SIZE;
    hc.id_len                   = H5M_NATIVE_HEAP_ID_LEN;
    hc.pline.version            = H5O_PLINE_VERSION_2;
    if (NULL == (*heap = H5HF_create(f, &hc)) || H5HF_get_heap_addr(*heap, &info->heap_addr) < 0 ||
        NULL == (*tree = H5B2_create(f, &bc, NULL)) || H5B2_get_addr(*tree, &info->index_addr) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, FAIL, "can't create map storage");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

/* Return the size on success if requested. Committed input types are allowed;
 * the map message stores a transient copy, never a committed reference. */
herr_t
H5M_native_check_type(const H5T_t *type, size_t *size)
{
    H5T_class_t cls;
    size_t      type_size;
    herr_t      ret_value = SUCCEED;
    FUNC_ENTER_NOAPI(FAIL)
    cls = H5T_get_class(type, false);
    if (cls != H5T_INTEGER && cls != H5T_FLOAT && cls != H5T_BITFIELD && cls != H5T_STRING)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "native maps require fixed atomic datatypes");
    type_size = H5T_get_size(type);
    if (H5T_is_variable_str(type) != false || type_size == 0 || type_size > H5M_NATIVE_MAX_PAIR)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "invalid or oversized map datatype");
    /* A no-op conversion preserves padding, so reject padded numeric types
     * rather than giving the padding accidental key identity semantics. */
    if (cls != H5T_STRING) {
        /* The datatype message encodes numeric precision in 16 bits. */
        if (type_size > UINT16_MAX / 8)
            HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL,
                        "numeric map datatype precision exceeds encoding limit");
        if (H5T_get_offset(type) != 0 || H5T_get_precision(type) != 8 * type_size)
            HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "padded numeric map datatypes are not supported");
        if (cls == H5T_FLOAT) {
            const H5T_atomic_t *atomic = &type->shared->u.atomic;

            /* Float field positions and widths use bytes; the bias uses 32 bits. */
            if (atomic->u.f.sign > UINT8_MAX || atomic->u.f.epos > UINT8_MAX ||
                atomic->u.f.esize > UINT8_MAX || atomic->u.f.mpos > UINT8_MAX ||
                atomic->u.f.msize > UINT8_MAX || atomic->u.f.ebias > UINT32_MAX)
                HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL,
                            "floating-point map datatype fields exceed encoding limits");
        }
    }
    if (size)
        *size = type_size;
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

#ifdef H5_HAVE_MAP_API
/* Nontrivial conversions use a separate aligned buffer, never the caller's storage. */
static herr_t
H5M__convert(const H5T_t *src, const H5T_t *dst, const void *in, void *out)
{
    H5T_path_t *path;
    void       *buf = NULL, *bkg = NULL;
    max_align_t stack_buf[256 / sizeof(max_align_t)], stack_bkg[256 / sizeof(max_align_t)];
    size_t      n;
    herr_t      ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    if (!in || !out || H5M_native_check_type(src, NULL) < 0 || H5M_native_check_type(dst, NULL) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "unsupported datatype or null map buffer");
    /* Use the datatype layer's no-op policy, including forced conversions. */
    if (NULL == (path = H5T_path_find(src, dst)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTCONVERT, FAIL, "can't find map conversion path");
    if (H5T_path_noop(path)) {
        H5MM_memcpy(out, in, H5T_get_size(src));
        HGOTO_DONE(SUCCEED);
    }
    n = MAX(H5T_get_size(src), H5T_get_size(dst));
    if (n <= sizeof(stack_buf)) {
        buf = stack_buf;
        bkg = stack_bkg;
        memset(buf, 0, n);
        memset(bkg, 0, n);
    }
    else if (NULL == (buf = H5MM_calloc(n)) || NULL == (bkg = H5MM_calloc(n)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, FAIL, "can't allocate conversion buffers");
    H5MM_memcpy(buf, in, H5T_get_size(src));
    if (H5T_convert(path, src, dst, 1, 0, 0, buf, bkg) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCONVERT, FAIL, "can't convert map element");
    H5MM_memcpy(out, buf, H5T_get_size(dst));
done:
    if (buf != (void *)stack_buf)
        H5MM_xfree(buf);
    if (bkg != (void *)stack_bkg)
        H5MM_xfree(bkg);
    FUNC_LEAVE_NOAPI(ret_value)
}
#endif /* H5_HAVE_MAP_API */

H5O_loc_t *
H5M_native_oloc(void *obj)
{
    FUNC_ENTER_NOAPI_NOINIT_NOERR
    FUNC_LEAVE_NOAPI(obj ? &((H5M_native_t *)obj)->oloc : NULL)
}

H5G_name_t *
H5M_native_nameof(void *obj)
{
    FUNC_ENTER_NOAPI_NOINIT_NOERR
    FUNC_LEAVE_NOAPI(obj ? &((H5M_native_t *)obj)->path : NULL)
}

static H5M_native_t *
H5M__native_create(H5F_t *f, const H5M_native_create_t *crt)
{
    H5M_native_t   *map = NULL;
    H5T_t          *key, *val;
    H5O_map_t       initial;
    H5P_genplist_t *plist;
    H5O_pline_t     pline;
    bool            header = false, inserted = false, top = false;
    size_t          key_size, val_size, max_block_size;
    H5M_native_t   *ret_value = NULL;
    FUNC_ENTER_PACKAGE
    if (H5M__check_file(f, true) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, NULL, "unsupported file for native map creation");
    if (NULL == (key = H5I_object_verify(crt->key_type_id, H5I_DATATYPE)) ||
        NULL == (val = H5I_object_verify(crt->val_type_id, H5I_DATATYPE)))
        HGOTO_ERROR(H5E_MAP, H5E_BADTYPE, NULL, "invalid map datatype ID");
    if (H5M_native_check_type(key, &key_size) < 0 || H5M_native_check_type(val, &val_size) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, NULL, "unsupported map datatype");
    if (val_size > H5M_NATIVE_MAX_PAIR - key_size)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, NULL, "map pair exceeds one MiB");
    plist = H5I_object(crt->mcpl_id);
    if (!plist || H5P_peek(plist, H5O_CRT_PIPELINE_NAME, &pline) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_BADTYPE, NULL, "invalid map creation property list");
    if (H5P_get_map_heap_block_size(plist, &max_block_size) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, NULL, "invalid map heap block size");
    if (pline.nused)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, NULL, "map heap filters are not supported");
    if (NULL == (map = H5MM_calloc(sizeof(*map))))
        HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, NULL, "can't allocate map");
    map->mapl_id   = H5I_INVALID_HID;
    map->oloc.addr = HADDR_UNDEF;
    if (NULL == (map->shared = H5MM_calloc(sizeof(*map->shared))))
        HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, NULL, "can't allocate map state");
    memset(&initial, 0, sizeof(initial));
    initial.key_type  = key;
    initial.val_type  = val;
    initial.heap_addr = initial.index_addr = HADDR_UNDEF;
    initial.heap_block_size                = max_block_size;
    if (NULL == (map->info = H5O_msg_copy(H5O_MAP_ID, &initial, NULL)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, NULL, "can't copy map datatypes");
    if (H5T_set_version(f, map->info->key_type) < 0 || H5T_set_version(f, map->info->val_type) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTSET, NULL, "can't set datatype encoding version");
    if ((map->mapl_id = H5P_copy_plist(H5I_object(crt->mapl_id), false)) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, NULL, "can't copy map access properties");
    if (H5O_create(f, 256, 1, crt->mcpl_id, &map->oloc) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, NULL, "can't create map header");
    header = true;
    if (H5O_msg_create(&map->oloc, H5O_MAP_ID, H5O_MSG_FLAG_FAIL_IF_UNKNOWN_ALWAYS, 0, map->info) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, NULL, "can't create map message");
    if (H5FO_top_incr(f, map->oloc.addr) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTINC, NULL, "can't count open map");
    top = true;
    if (H5FO_insert(f, map->oloc.addr, map->shared, true) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTINSERT, NULL, "can't track open map");
    inserted           = true;
    map->shared->count = 1;
    ret_value          = map;
done:
    if (!ret_value && map) {
        if (header) {
            H5O_dec_rc_by_loc(&map->oloc);
            if (top)
                H5FO_top_decr(f, map->oloc.addr);
            if (inserted)
                H5FO_delete(f, map->oloc.addr);
            else
                H5O_delete(f, map->oloc.addr);
            H5O_close(&map->oloc, NULL);
        }
        if (map->mapl_id >= 0)
            H5I_dec_ref(map->mapl_id);
        if (map->info)
            H5O_msg_free(H5O_MAP_ID, map->info);
        H5MM_xfree(map->shared);
        H5MM_xfree(map);
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

/* Like H5G_open, a successful open consumes the supplied location. */
H5M_native_t *
H5M_native_open(const H5G_loc_t *loc, hid_t mapl_id)
{
    H5M_native_t        *map    = NULL;
    H5M_native_shared_t *shared = NULL;
    H5HF_t              *heap   = NULL;
    H5B2_t              *tree   = NULL;
    bool                 opened = false, inserted = false, top = false, copied = false;
    H5M_native_t        *ret_value = NULL;
    FUNC_ENTER_NOAPI_TAG(loc->oloc->addr, NULL)
    if (H5M__check_file(loc->oloc->file, false) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, NULL, "unsupported map file");
    if (NULL == (map = H5MM_calloc(sizeof(*map))))
        HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, NULL, "can't allocate map");
    map->mapl_id = H5I_INVALID_HID;
    if (NULL == (map->info = H5O_msg_read(loc->oloc, H5O_MAP_ID, NULL)))
        HGOTO_ERROR(H5E_MAP, H5E_BADTYPE, NULL, "object is not a native map");
    if (H5M_native_check_type(map->info->key_type, NULL) < 0 ||
        H5M_native_check_type(map->info->val_type, NULL) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, NULL, "unsupported stored map datatype");
    if (H5M_native_storage_open(loc->oloc->file, map->info, &heap, &tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, NULL, "invalid native map storage");
    /* The caller still owns loc until all fallible storage cleanup is done. */
    if (tree && H5B2_close(tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map index");
    tree = NULL;
    if (heap && H5HF_close(heap) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map heap");
    heap = NULL;
    if (mapl_id == H5P_DEFAULT)
        mapl_id = H5P_MAP_ACCESS_DEFAULT;
    if ((map->mapl_id = H5P_copy_plist(H5I_object(mapl_id), false)) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, NULL, "can't copy map access properties");
    shared = H5FO_opened(loc->oloc->file, loc->oloc->addr);
    if (!shared) {
        if (NULL == (shared = H5MM_calloc(sizeof(*shared))))
            HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, NULL, "can't allocate shared map state");
        if (H5FO_insert(loc->oloc->file, loc->oloc->addr, shared, false) < 0) {
            H5MM_xfree(shared);
            shared = NULL;
            HGOTO_ERROR(H5E_MAP, H5E_CANTINSERT, NULL, "can't track map");
        }
        inserted = true;
    }
    if (H5FO_top_count(loc->oloc->file, loc->oloc->addr) == 0) {
        if (H5O_open(loc->oloc) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, NULL, "can't open map header");
        opened = true;
    }
    if (H5FO_top_incr(loc->oloc->file, loc->oloc->addr) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTINC, NULL, "can't count map handle");
    top = true;
    if (H5O_loc_copy_shallow(&map->oloc, loc->oloc) < 0 ||
        H5G_name_copy(&map->path, loc->path, H5_COPY_SHALLOW) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, NULL, "can't take map location");
    copied      = true;
    map->shared = shared;
    shared->count++;
    ret_value = map;
done:
    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, NULL, "can't close map heap");
    if (!ret_value && map) {
        if (top)
            H5FO_top_decr(loc->oloc->file, loc->oloc->addr);
        if (inserted) {
            H5FO_delete(loc->oloc->file, loc->oloc->addr);
            H5MM_xfree(shared);
        }
        if (opened)
            H5O_close(loc->oloc, NULL);
        if (copied) {
            H5O_loc_free(&map->oloc);
            H5G_name_free(&map->path);
        }
        if (map->mapl_id >= 0)
            H5I_dec_ref(map->mapl_id);
        if (map->info)
            H5O_msg_free(H5O_MAP_ID, map->info);
        H5MM_xfree(map);
    }
    FUNC_LEAVE_NOAPI_TAG(ret_value)
}

herr_t
H5M_native_close(H5M_native_t *map)
{
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_NOAPI(FAIL)
    assert(map && map->shared && map->shared->count);
    if (H5FO_top_decr(map->oloc.file, map->oloc.addr) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTDEC, FAIL, "can't decrement map handle count");
    if (--map->shared->count == 0) {
        if (H5FO_delete(map->oloc.file, map->oloc.addr) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't release tracked map");
        H5MM_xfree(map->shared);
    }
    if (H5FO_top_count(map->oloc.file, map->oloc.addr) == 0) {
        if (H5O_close(&map->oloc, NULL) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map header");
    }
    else if (H5O_loc_free(&map->oloc) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTFREE, FAIL, "can't free map location");
    if (H5G_name_free(&map->path) < 0 || H5I_dec_ref(map->mapl_id) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CANTFREE, FAIL, "can't free map access state");
    H5O_msg_free(H5O_MAP_ID, map->info);
    H5MM_xfree(map);
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

#ifdef H5_HAVE_MAP_API
static H5M_native_t *
H5M__open_name(const H5G_loc_t *loc, const char *name, hid_t mapl_id)
{
    H5O_loc_t     oloc;
    H5G_name_t    path;
    H5G_loc_t     target    = {&oloc, &path};
    bool          found     = false;
    H5M_native_t *ret_value = NULL;
    FUNC_ENTER_PACKAGE
    H5G_loc_reset(&target);
    if (H5G_loc_find(loc, name, &target) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_NOTFOUND, NULL, "can't find map");
    found = true;
    if (NULL == (ret_value = H5M_native_open(&target, mapl_id)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, NULL, "can't open map");
done:
    if (!ret_value && found)
        H5G_loc_free(&target);
    FUNC_LEAVE_NOAPI(ret_value)
}
#endif /* H5_HAVE_MAP_API */

static htri_t
H5M__obj_isa(const H5O_t *oh)
{
    htri_t ret_value = FAIL;
    FUNC_ENTER_PACKAGE
    if ((ret_value = H5O_msg_exists_oh(oh, H5O_MAP_ID)) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't identify map object");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

static void *
H5M__obj_open(const H5G_loc_t *loc, H5I_type_t *opened_type)
{
    void *ret_value = NULL;
    FUNC_ENTER_PACKAGE
    *opened_type = H5I_MAP;
    if (H5M_init() < 0 || NULL == (ret_value = H5M_native_open(loc, H5P_MAP_ACCESS_DEFAULT)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, NULL, "can't open native map object");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

static void *
H5M__obj_create(H5F_t *f, void *crt, H5G_loc_t *loc)
{
    H5M_native_t *ret_value = NULL;
    FUNC_ENTER_PACKAGE
    if (NULL == (ret_value = H5M__native_create(f, crt)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, NULL, "can't create map object");
    loc->oloc = &ret_value->oloc;
    loc->path = &ret_value->path;
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

static H5O_loc_t *
H5M__obj_oloc(hid_t id)
{
    H5O_loc_t *ret_value = NULL;
    FUNC_ENTER_PACKAGE
    if (NULL == (ret_value = H5M_native_oloc(H5VL_object(id))))
        HGOTO_ERROR(H5E_MAP, H5E_BADTYPE, NULL, "not a native map");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

static herr_t
H5M__obj_size(const H5O_loc_t *loc, H5O_t *oh, H5_ih_info_t *size)
{
    H5O_map_t *info      = NULL;
    H5HF_t    *heap      = NULL;
    H5B2_t    *tree      = NULL;
    herr_t     ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    if (NULL == (info = H5O_msg_read_oh(loc->file, oh, H5O_MAP_ID, NULL)) ||
        H5M_native_storage_open(loc->file, info, &heap, &tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't open map storage for sizing");
    if (!heap)
        size->heap_size = size->index_size = 0;
    else if (H5HF_size(heap, &size->heap_size) < 0 || H5B2_size(tree, &size->index_size) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't get map storage sizes");
done:
    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map heap");
    if (info)
        H5O_msg_free(H5O_MAP_ID, info);
    FUNC_LEAVE_NOAPI(ret_value)
}

#ifdef H5_HAVE_MAP_API
static herr_t
H5M__record_copy(const void *record, void *out)
{
    FUNC_ENTER_PACKAGE_NOERR
    *(H5M_native_rec_t *)out = *(const H5M_native_rec_t *)record;
    FUNC_LEAVE_NOAPI(SUCCEED)
}

typedef struct H5M_update_t {
    H5M_native_rec_t replacement;
    H5M_native_rec_t old;
    bool             replaced;
} H5M_update_t;

/* Called for an existing record only; a fresh insert never reaches it. */
static herr_t
H5M__record_update(void *record, void *op_data, bool *changed)
{
    H5M_update_t *upd = (H5M_update_t *)op_data;
    FUNC_ENTER_PACKAGE_NOERR
    upd->old                    = *(const H5M_native_rec_t *)record;
    *(H5M_native_rec_t *)record = upd->replacement;
    upd->replaced               = true;
    *changed                    = true;
    FUNC_LEAVE_NOAPI(SUCCEED)
}

typedef struct H5M_key_read_t {
    size_t key_size;
    size_t expected;
    void  *buf;
} H5M_key_read_t;

static herr_t
H5M__key_read_cb(const void *obj, size_t obj_len, void *op_data)
{
    H5M_key_read_t *kr        = (H5M_key_read_t *)op_data;
    herr_t          ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    if (obj_len != kr->expected || kr->key_size > obj_len)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map pair length");
    H5MM_memcpy(kr->buf, obj, kr->key_size);
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

/* Read only the key prefix of a stored pair, checking the full pair length. */
static herr_t
H5M__key_read(H5HF_t *heap, const H5M_native_rec_t *rec, size_t key_size, size_t expected_pair_size,
              void *key_buf)
{
    H5M_key_read_t kr = {key_size, expected_pair_size, key_buf};
    size_t         len;
    herr_t         ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    /* Check the stored length first so a malformed huge object is never allocated. */
    if (H5HF_get_obj_len(heap, rec->id, &len) < 0 || len != expected_pair_size || key_size > len)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map pair length");
    if (H5HF_op(heap, rec->id, H5M__key_read_cb, &kr) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_READERROR, FAIL, "can't read map key");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

typedef struct H5M_batch_t {
    H5M_native_rec_t *recs;
    hsize_t           n;
    hsize_t           cap;
} H5M_batch_t;

static int
H5M__batch_collect(const void *record, void *op_data)
{
    H5M_batch_t *b         = (H5M_batch_t *)op_data;
    int          ret_value = 0;
    FUNC_ENTER_PACKAGE_NOERR
    if (b->n >= b->cap)
        ret_value = -1;
    else
        b->recs[b->n++] = *(const H5M_native_rec_t *)record;
    FUNC_LEAVE_NOAPI(ret_value)
}
#endif /* H5_HAVE_MAP_API */

/* All heap reads check the stored length before copying to a fixed buffer. */
static herr_t
H5M__pair_read(H5HF_t *heap, const H5M_native_rec_t *rec, size_t expected, void *buf)
{
    size_t len;
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    if (H5HF_get_obj_len(heap, rec->id, &len) < 0 || len != expected)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map pair length");
    if (H5HF_read(heap, rec->id, buf) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_READERROR, FAIL, "can't read map pair");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}

typedef struct H5M_copy_ud_t {
    H5HF_t         *src_heap;
    H5B2_t         *dst_tree;
    H5M_native_ud_t dst;
    uint8_t        *pair;
    uint32_t        seed;
} H5M_copy_ud_t;

static herr_t
H5M__copy_record(const void *record, void *op_data)
{
    const H5M_native_rec_t *rec       = (const H5M_native_rec_t *)record;
    H5M_copy_ud_t          *ud        = (H5M_copy_ud_t *)op_data;
    herr_t                  ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE

    if (H5M__pair_read(ud->src_heap, rec, ud->dst.pair_size, ud->pair) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_READERROR, FAIL, "can't read copied map pair");
    ud->dst.rec.hash = H5_checksum_lookup3_64(ud->pair, ud->dst.key_size, ud->seed);
    if (ud->dst.rec.hash != rec->hash)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "map record hash does not match stored key");
    if (H5HF_insert(ud->dst.heap, ud->dst.pair_size, ud->pair, ud->dst.rec.id) < 0 ||
        H5B2_insert(ud->dst_tree, &ud->dst) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTINSERT, FAIL, "can't copy map pair");

done:
    FUNC_LEAVE_NOAPI(ret_value)
}

/* No conversion may change key identity or value encodings. Storage allocated
 * here remains private until the message copy callback returns successfully. */
herr_t
H5M_native_storage_copy(H5F_t *src, const H5O_map_t *info, H5F_t *dst, H5O_map_t *copy)
{
    H5HF_t       *src_heap = NULL, *dst_heap = NULL;
    H5B2_t       *src_tree = NULL, *dst_tree = NULL;
    H5M_copy_ud_t ud = {0};
    size_t        key_size, val_size;
    hsize_t       src_count, dst_count;
    herr_t        ret_value = SUCCEED;

    FUNC_ENTER_NOAPI_TAG(H5AC__COPIED_TAG, FAIL)

    assert(!H5_addr_defined(copy->heap_addr) && !H5_addr_defined(copy->index_addr));
    if (H5M__check_file(src, false) < 0 || H5M__check_file(dst, true) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "unsupported file for native map copy");
    if (H5M_native_check_type(info->key_type, &key_size) < 0 ||
        H5M_native_check_type(info->val_type, &val_size) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "unsupported copied map datatypes");
    if (val_size > H5M_NATIVE_MAX_PAIR - key_size)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "copied map pair exceeds one MiB");
    if (H5M_native_storage_open(src, info, &src_heap, &src_tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open source map storage");
    if (!src_tree)
        HGOTO_DONE(SUCCEED);
    if (H5B2_get_nrec(src_tree, &src_count) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't count source map entries");
    if (src_count == 0)
        HGOTO_DONE(SUCCEED);
    if (H5M__storage_create(dst, copy, &dst_heap, &dst_tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, FAIL, "can't create copied map storage");
    if (NULL == (ud.pair = H5MM_malloc(key_size + val_size)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, FAIL, "can't allocate map copy buffer");
    ud.src_heap      = src_heap;
    ud.dst_tree      = dst_tree;
    ud.dst.heap      = dst_heap;
    ud.dst.key       = ud.pair;
    ud.dst.key_size  = key_size;
    ud.dst.pair_size = key_size + val_size;
    ud.seed          = info->seed;
    if (H5B2_iterate(src_tree, H5M__copy_record, &ud) < 0 || H5B2_get_nrec(dst_tree, &dst_count) < 0 ||
        src_count != dst_count)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, FAIL, "can't copy all map index records");

done:
    if (src_tree && H5B2_close(src_tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close source map index");
    if (src_heap && H5HF_close(src_heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close source map heap");
    if (dst_tree && H5B2_close(dst_tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close copied map index");
    if (dst_heap && H5HF_close(dst_heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close copied map heap");
    if (ret_value < 0) {
        if (H5_addr_defined(copy->index_addr) && H5B2_delete(dst, copy->index_addr, NULL, NULL, NULL) < 0)
            HDONE_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't delete failed map index copy");
        if (H5_addr_defined(copy->heap_addr) && H5HF_delete(dst, copy->heap_addr) < 0)
            HDONE_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't delete failed map heap copy");
        copy->heap_addr = copy->index_addr = HADDR_UNDEF;
    }
    H5MM_xfree(ud.pair);
    FUNC_LEAVE_NOAPI_TAG(ret_value)
}

#ifdef H5_HAVE_MAP_API
/* H5Freopen and other map handles share the object header cache, not this
 * handle's copy of the message. Materialized addresses never move. */
static herr_t
H5M__refresh_storage(H5M_native_t *map)
{
    H5O_map_t *live      = NULL;
    H5HF_t    *heap      = NULL;
    H5B2_t    *tree      = NULL;
    herr_t     ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE
    if (H5_addr_defined(map->info->heap_addr))
        HGOTO_DONE(SUCCEED);
    if (NULL == (live = H5O_msg_read(&map->oloc, H5O_MAP_ID, NULL)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't read live map storage addresses");
    if (live->heap_block_size != map->info->heap_block_size ||
        H5M_native_storage_open(map->oloc.file, live, &heap, &tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid live map storage");
done:
    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close live map index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close live map heap");
    if (live) {
        if (ret_value >= 0) {
            map->info->heap_addr  = live->heap_addr;
            map->info->index_addr = live->index_addr;
        }
        H5O_msg_free(H5O_MAP_ID, live);
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

/* The caller has validated and converted the pair and set the object tag. */
static herr_t
H5M__first_put(H5M_native_t *map, H5M_native_ud_t *ud, const void *pair)
{
    H5F_t    *f         = map->oloc.file;
    H5O_map_t updated   = *map->info;
    H5HF_t   *heap      = NULL;
    H5B2_t   *tree      = NULL;
    bool      published = false;
    herr_t    ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE
    if (H5M__storage_create(f, &updated, &heap, &tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, FAIL, "can't create first map storage");
    ud->heap = heap;
    if (H5HF_insert(heap, ud->pair_size, pair, ud->rec.id) < 0 || H5B2_insert(tree, ud) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTINSERT, FAIL, "can't store first map pair");
    if (H5O_msg_write(&map->oloc, H5O_MAP_ID, H5O_MSG_FLAG_FAIL_IF_UNKNOWN_ALWAYS, H5O_UPDATE_TIME,
                      &updated) < 0) {
        H5O_map_t *live = H5O_msg_read(&map->oloc, H5O_MAP_ID, NULL);

        /* A write can fail after copying the native message (e.g. updating
         * timestamps). Restore the old message before freeing its new storage. */
        if (!live || live->heap_addr == updated.heap_addr) {
            if (H5O_msg_write(&map->oloc, H5O_MAP_ID, H5O_MSG_FLAG_FAIL_IF_UNKNOWN_ALWAYS, 0, map->info) <
                0) {
                /* If rollback also fails, don't free potentially referenced blocks. */
                published = true;
                HDONE_ERROR(H5E_MAP, H5E_CANTUPDATE, FAIL, "can't restore empty map message");
            }
        }
        if (live)
            H5O_msg_free(H5O_MAP_ID, live);
        HGOTO_ERROR(H5E_MAP, H5E_CANTUPDATE, FAIL, "can't publish map storage");
    }
    map->info->heap_addr  = updated.heap_addr;
    map->info->index_addr = updated.index_addr;
    published             = true;

done:
    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map heap");
    if (!published) {
        if (H5_addr_defined(updated.index_addr) && H5B2_delete(f, updated.index_addr, NULL, NULL, NULL) < 0)
            HDONE_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't discard unpublished map index");
        if (H5_addr_defined(updated.heap_addr) && H5HF_delete(f, updated.heap_addr) < 0)
            HDONE_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't discard unpublished map heap");
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

/* PUT/GET/EXISTS/DELETE share the same canonical key lookup. */
static herr_t
H5M__operate(H5M_native_t *map, int op, hid_t key_id, const void *key, hid_t val_id, const void *value_in,
             void *value_out, bool *exists)
{
    H5HF_t          *heap = NULL;
    H5B2_t          *tree = NULL;
    uint8_t         *pair = NULL;
    max_align_t      stack_pair[256 / sizeof(max_align_t)];
    H5T_t           *key_mem, *val_mem = NULL;
    H5M_native_ud_t  ud;
    H5M_native_rec_t old;
    H5M_update_t     upd;
    bool             found = false, new_pair = false, published = false;
    size_t           key_size  = H5T_get_size(map->info->key_type);
    size_t           pair_size = key_size + H5T_get_size(map->info->val_type);
    size_t           buf_size  = (op == H5VL_MAP_EXISTS || op == H5VL_MAP_SPECIFIC) ? key_size : pair_size;
    herr_t           ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE_TAG(map->oloc.addr)
    memset(&ud, 0, sizeof(ud));
    memset(&upd, 0, sizeof(upd));
    if (H5M__check_file(map->oloc.file, op == H5VL_MAP_PUT || op == H5VL_MAP_SPECIFIC) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "unsupported map file access");
    if (NULL == (key_mem = H5I_object_verify(key_id, H5I_DATATYPE)))
        HGOTO_ERROR(H5E_MAP, H5E_BADTYPE, FAIL, "invalid key memory datatype");
    if (op == H5VL_MAP_PUT || op == H5VL_MAP_GET_VAL)
        if (NULL == (val_mem = H5I_object_verify(val_id, H5I_DATATYPE)))
            HGOTO_ERROR(H5E_MAP, H5E_BADTYPE, FAIL, "invalid value memory datatype");
    if (op == H5VL_MAP_GET_VAL && (!value_out || H5M_native_check_type(val_mem, NULL) < 0))
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map output buffer or datatype");
    if (op == H5VL_MAP_EXISTS && !exists)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map existence output buffer");
    if (buf_size <= sizeof(stack_pair)) {
        pair = (uint8_t *)stack_pair;
        memset(pair, 0, buf_size);
    }
    else if (NULL == (pair = H5MM_calloc(buf_size)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, FAIL, "can't allocate map pair");
    if (H5M__convert(key_mem, map->info->key_type, key, pair) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCONVERT, FAIL, "can't convert map key");
    /* Convert before touching storage so a conversion failure has nothing to undo. */
    if (op == H5VL_MAP_PUT && H5M__convert(val_mem, map->info->val_type, value_in, pair + key_size) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCONVERT, FAIL, "can't convert map value");
    if (H5M__refresh_storage(map) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't refresh map storage");
    ud.key       = pair;
    ud.key_size  = key_size;
    ud.pair_size = pair_size;
    ud.rec.hash  = H5_checksum_lookup3_64(pair, key_size, map->info->seed);
    if (!H5_addr_defined(map->info->heap_addr)) {
        if (op == H5VL_MAP_PUT) {
            if (H5M__first_put(map, &ud, pair) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTINSERT, FAIL, "can't insert first map pair");
            HGOTO_DONE(SUCCEED);
        }
        if (op == H5VL_MAP_EXISTS) {
            *exists = false;
            HGOTO_DONE(SUCCEED);
        }
        HGOTO_ERROR(H5E_MAP, H5E_NOTFOUND, FAIL, "key is not in map");
    }
    if (H5M_native_storage_open(map->oloc.file, map->info, &heap, &tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open map storage");
    ud.heap = heap;
    if (op == H5VL_MAP_PUT) {
        if (H5HF_insert(heap, pair_size, pair, ud.rec.id) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTINSERT, FAIL, "can't store map pair");
        new_pair        = true;
        upd.replacement = ud.rec;
        /* Publish the new ID before freeing the old object. Tiny objects have
         * their bytes inside this ID and cannot be rewritten with H5HF_write. */
        if (H5B2_update(tree, &ud, H5M__record_update, &upd) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTUPDATE, FAIL, "can't publish map index record");
        published = true;
        if (upd.replaced && H5HF_remove(heap, upd.old.id) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't release replaced map pair");
    }
    else if (op == H5VL_MAP_SPECIFIC) {
        /* Look up first: H5B2_remove can collapse the root before it finds the key
         * missing, and then fails without fixing hdr->depth. */
        if (H5B2_find(tree, &ud, &found, H5M__record_copy, &old) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "map lookup failed");
        if (!found)
            HGOTO_ERROR(H5E_MAP, H5E_NOTFOUND, FAIL, "key is not in map");
        if (H5B2_remove(tree, &ud, NULL, NULL) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't delete map index record");
        if (H5HF_remove(heap, old.id) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTDELETE, FAIL, "can't delete map pair");
    }
    else {
        if (H5B2_find(tree, &ud, &found, H5M__record_copy, &old) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "map lookup failed");
        if (op == H5VL_MAP_EXISTS) {
            *exists = found;
            HGOTO_DONE(SUCCEED);
        }
        if (!found)
            HGOTO_ERROR(H5E_MAP, H5E_NOTFOUND, FAIL, "key is not in map");
        if (H5M__pair_read(heap, &old, pair_size, pair) < 0 ||
            H5M__convert(map->info->val_type, val_mem, pair + key_size, value_out) < 0)
            HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't get map value");
    }
    if ((op == H5VL_MAP_PUT || op == H5VL_MAP_SPECIFIC) && H5O_touch(&map->oloc, false) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTUPDATE, FAIL, "can't update map modification time");
done:
    if (new_pair && !published && !upd.replaced && heap)
        H5HF_remove(heap, ud.rec.id);
    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map heap");
    if (pair && pair != (uint8_t *)stack_pair)
        H5MM_xfree(pair);
    FUNC_LEAVE_NOAPI_TAG(ret_value)
}

static herr_t
H5M__get(H5M_native_t *map, H5VL_map_args_t *args)
{
    H5B2_t         *tree   = NULL;
    H5HF_t         *heap   = NULL;
    H5T_t          *type   = NULL;
    hid_t           result = H5I_INVALID_HID;
    H5P_genplist_t *plist;
    herr_t          ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE_TAG(map->oloc.addr)
    switch (args->get.get_type) {
        case H5VL_MAP_GET_COUNT:
            if (H5M__refresh_storage(map) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't refresh map storage");
            if (!H5_addr_defined(map->info->index_addr)) {
                args->get.args.get_count.count = 0;
                break;
            }
            if (H5M__tree_open(map->oloc.file, map->info, &tree) < 0 ||
                H5B2_get_nrec(tree, &args->get.args.get_count.count) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't get map count");
            break;
        case H5VL_MAP_GET_KEY_TYPE:
        case H5VL_MAP_GET_VAL_TYPE:
            if (NULL == (type = H5T_copy(args->get.get_type == H5VL_MAP_GET_KEY_TYPE ? map->info->key_type
                                                                                     : map->info->val_type,
                                         H5T_COPY_TRANSIENT)))
                HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, FAIL, "can't copy map datatype");
            if ((result = H5I_register(H5I_DATATYPE, type, true)) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTREGISTER, FAIL, "can't register map datatype");
            type = NULL;
            if (args->get.get_type == H5VL_MAP_GET_KEY_TYPE)
                args->get.args.get_key_type.type_id = result;
            else
                args->get.args.get_val_type.type_id = result;
            break;
        case H5VL_MAP_GET_MCPL:
            if (H5M__refresh_storage(map) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't refresh map storage");
            if (H5_addr_defined(map->info->heap_addr) && H5M__heap_open(map->oloc.file, map->info, &heap) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open map heap");
            if ((result = H5P_copy_plist(H5I_object(H5P_MAP_CREATE_DEFAULT), true)) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, FAIL, "can't copy map creation properties");
            plist = H5I_object(result);
            if (H5O_get_create_plist(&map->oloc, plist) < 0 ||
                H5P_set(plist, H5M_CRT_HEAP_MAX_DIRECT_SIZE_NAME, &map->info->heap_block_size) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't get map creation properties");
            break;
        case H5VL_MAP_GET_MAPL:
            if ((result = H5P_copy_plist(H5I_object(map->mapl_id), true)) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, FAIL, "can't copy map access properties");
            args->get.args.get_mapl.mapl_id = result;
            break;
        default:
            HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "unknown map get operation");
    }
done:
    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map heap");
    /* Do not give the caller an ID if either storage close failed. */
    if (args->get.get_type == H5VL_MAP_GET_MCPL && result >= 0) {
        if (ret_value >= 0)
            args->get.args.get_mcpl.mcpl_id = result;
        else if (H5I_dec_app_ref(result) < 0)
            HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map creation properties");
    }
    if (type)
        H5T_close_real(type);
    FUNC_LEAVE_NOAPI_TAG(ret_value)
}

static herr_t
H5M__iterate(H5M_native_t *map, H5VL_map_args_t *args)
{
    H5M_native_t    *iter_map = NULL;
    H5O_loc_t        oloc;
    H5G_name_t       path;
    H5G_loc_t        src = {&map->oloc, &map->path}, dst = {&oloc, &path};
    H5B2_t          *tree = NULL;
    H5HF_t          *heap = NULL;
    H5T_t           *mem_type;
    H5M_native_rec_t batch[96];
    H5M_batch_t      batch_ud;
    uint8_t         *key_batch = NULL;
    void            *key_mem   = NULL;
    hsize_t          count, batch_cap = (hsize_t)NELMTS(batch);
    hid_t            id        = H5I_INVALID_HID;
    size_t           key_size  = H5T_get_size(map->info->key_type);
    size_t           pair_size = key_size + H5T_get_size(map->info->val_type);
    size_t           mem_size;
    bool             copied    = false;
    herr_t           ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE_TAG(map->oloc.addr)
    H5G_loc_reset(&dst);
    if (NULL == (mem_type = H5I_object_verify(args->specific.args.iterate.key_mem_type_id, H5I_DATATYPE)) ||
        H5M_native_check_type(mem_type, &mem_size) < 0 || !args->specific.args.iterate.op)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid map iteration arguments");
    if (H5M__refresh_storage(map) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't refresh map storage");
    if (!H5_addr_defined(map->info->heap_addr)) {
        if (args->specific.args.iterate.idx > 0)
            HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "iteration index exceeds map count");
        HGOTO_DONE(SUCCEED);
    }
    /* Keys are prefetched for a whole batch before any callback runs, because a
     * callback may overwrite a later key and free the heap object its ID names. */
    if (key_size > 4096)
        batch_cap = 1;
    else if (batch_cap > 4096 / key_size)
        batch_cap = 4096 / key_size;
    if (pair_size > H5O_FHEAP_MAX_MAN_SIZE && batch_cap > 16)
        batch_cap = 16;
    if (NULL == (key_batch = H5MM_malloc((size_t)batch_cap * key_size)) ||
        NULL == (key_mem = H5MM_malloc(mem_size)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTALLOC, FAIL, "can't allocate iteration buffers");
    if (H5G_loc_copy(&dst, &src, H5_COPY_DEEP) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTCOPY, FAIL, "can't copy iteration location");
    copied = true;
    if (NULL == (iter_map = H5M_native_open(&dst, map->mapl_id)))
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open iteration handle");
    copied = false;
    if ((id = H5VL_wrap_register(H5I_MAP, iter_map, true)) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTREGISTER, FAIL, "can't register iteration handle");
    if (H5M_native_storage_open(map->oloc.file, map->info, &heap, &tree) < 0 ||
        H5B2_get_nrec(tree, &count) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open iteration storage");
    if (args->specific.args.iterate.idx > count)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "iteration index exceeds map count");
    while (args->specific.args.iterate.idx < count) {
        hsize_t want = MIN(batch_cap, count - args->specific.args.iterate.idx);
        hsize_t i;

        batch_ud.recs = batch;
        batch_ud.n    = 0;
        batch_ud.cap  = want;
        /* All B-tree nodes are released when this returns, before any callback. */
        if (H5B2_iterate_range(tree, args->specific.args.iterate.idx, want, H5M__batch_collect, &batch_ud) <
                0 ||
            batch_ud.n != want)
            HGOTO_ERROR(H5E_MAP, H5E_CANTNEXT, FAIL, "can't read iteration records");
        for (i = 0; i < want; i++)
            if (H5M__key_read(heap, &batch[i], key_size, pair_size, key_batch + (size_t)i * key_size) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTNEXT, FAIL, "can't get iteration key");
        for (i = 0; i < want; i++) {
            if (H5M__convert(map->info->key_type, mem_type, key_batch + (size_t)i * key_size, key_mem) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTNEXT, FAIL, "can't get iteration key");
            args->specific.args.iterate.idx++;
            H5_BEFORE_USER_CB(FAIL)
                {
                    ret_value =
                        args->specific.args.iterate.op(id, key_mem, args->specific.args.iterate.op_data);
                }
            H5_AFTER_USER_CB(FAIL)
            if (ret_value != 0)
                break;
        }
        if (ret_value != 0)
            break;
    }
done:
    if (tree && H5B2_close(tree) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close iteration index");
    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close iteration heap");
    if (id >= 0) {
        if (H5I_dec_app_ref(id) < 0)
            HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close iteration ID");
    }
    else if (iter_map)
        H5M_native_close(iter_map);
    if (copied)
        H5G_loc_free(&dst);
    H5MM_xfree(key_mem);
    H5MM_xfree(key_batch);
    FUNC_LEAVE_NOAPI_TAG(ret_value)
}

herr_t
H5VL__native_map_optional(void *obj, H5VL_optional_args_t *cb, hid_t dxpl_id, void **req)
{
    H5VL_map_args_t    *args = cb->args;
    H5M_native_t       *map = obj, *temporary = NULL;
    H5G_loc_t           loc;
    H5M_native_create_t crt;
    H5O_obj_create_t    object_crt;
    herr_t              ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    if (req)
        *req = NULL;
    H5CX_set_dxpl(dxpl_id);
    if (!args && cb->op_type != H5VL_MAP_CLOSE)
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "missing map callback arguments");
    switch (cb->op_type) {
        case H5VL_MAP_CREATE:
            if (H5G_loc_real(obj, args->create.loc_params.obj_type, &loc) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_BADTYPE, FAIL, "invalid map creation location");
            crt.key_type_id = args->create.key_type_id;
            crt.val_type_id = args->create.val_type_id;
            crt.mcpl_id     = args->create.mcpl_id;
            crt.mapl_id     = args->create.mapl_id;
            if (args->create.name) {
                object_crt.obj_type = H5O_TYPE_MAP;
                object_crt.crt_info = &crt;
                object_crt.new_obj  = NULL;
                if (H5L_link_object(&loc, args->create.name, &object_crt, args->create.lcpl_id) < 0) {
                    /* Link insertion can fail after the object was created. */
                    temporary = object_crt.new_obj;
                    HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, FAIL, "can't create and link map");
                }
                args->create.map = object_crt.new_obj;
            }
            else {
                if (NULL == (map = H5M__native_create(loc.oloc->file, &crt)))
                    HGOTO_ERROR(H5E_MAP, H5E_CANTCREATE, FAIL, "can't create anonymous map");
                if (H5O_dec_rc_by_loc(&map->oloc) < 0) {
                    temporary = map;
                    HGOTO_ERROR(H5E_MAP, H5E_CANTDEC, FAIL, "can't unpin new map header");
                }
                args->create.map = map;
            }
            break;
        case H5VL_MAP_OPEN:
            if (H5G_loc_real(obj, args->open.loc_params.obj_type, &loc) < 0 ||
                NULL == (args->open.map = H5M__open_name(&loc, args->open.name, args->open.mapl_id)))
                HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open map");
            break;
        case H5VL_MAP_CLOSE:
            if (H5M_native_close(map) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close native map");
            break;
        case H5VL_MAP_GET:
            if (H5M__get(map, args) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't get native map properties");
            break;
        case H5VL_MAP_PUT:
            ret_value = H5M__operate(map, cb->op_type, args->put.key_mem_type_id, args->put.key,
                                     args->put.value_mem_type_id, args->put.value, NULL, NULL);
            break;
        case H5VL_MAP_GET_VAL:
            ret_value = H5M__operate(map, cb->op_type, args->get_val.key_mem_type_id, args->get_val.key,
                                     args->get_val.value_mem_type_id, NULL, args->get_val.value, NULL);
            break;
        case H5VL_MAP_EXISTS:
            ret_value = H5M__operate(map, cb->op_type, args->exists.key_mem_type_id, args->exists.key,
                                     H5I_INVALID_HID, NULL, NULL, &args->exists.exists);
            break;
        case H5VL_MAP_SPECIFIC:
            if (args->specific.specific_type == H5VL_MAP_DELETE)
                ret_value = H5M__operate(map, cb->op_type, args->specific.args.del.key_mem_type_id,
                                         args->specific.args.del.key, H5I_INVALID_HID, NULL, NULL, NULL);
            else if (args->specific.specific_type == H5VL_MAP_ITER) {
                if (args->specific.args.iterate.loc_params.type == H5VL_OBJECT_BY_NAME) {
                    if (H5G_loc_real(obj, args->specific.args.iterate.loc_params.obj_type, &loc) < 0 ||
                        NULL == (temporary = H5M__open_name(
                                     &loc, args->specific.args.iterate.loc_params.loc_data.loc_by_name.name,
                                     H5P_MAP_ACCESS_DEFAULT)))
                        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open map for iteration");
                    map = temporary;
                }
                ret_value = H5M__iterate(map, args);
            }
            else
                HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "unknown specific map operation");
            break;
        default:
            HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "unknown native map operation");
    }
done:
    if (temporary && H5M_native_close(temporary) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close temporary map");
    FUNC_LEAVE_NOAPI(ret_value)
}
#else  /* H5_HAVE_MAP_API */
herr_t
H5VL__native_map_optional(void H5_ATTR_UNUSED *obj, H5VL_optional_args_t H5_ATTR_UNUSED *cb,
                          hid_t H5_ATTR_UNUSED dxpl_id, void H5_ATTR_UNUSED **req)
{
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    HGOTO_ERROR(H5E_MAP, H5E_UNSUPPORTED, FAIL, "map API is not enabled");
done:
    FUNC_LEAVE_NOAPI(ret_value)
}
#endif /* H5_HAVE_MAP_API */
