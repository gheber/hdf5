/* Copyright by The HDF Group. All rights reserved.
 * See the LICENSE file in the source distribution for terms of use.
 */

/*
 * Purpose: Map object header message (experimental format).
 *
 * Layout: version(1)=0, hash algorithm(1)=1 (lookup3-64), heap ID length(1)=16,
 *         layout flags(1), seed(4), key encoded size(4), value encoded size(4),
 *         heap address, index address (file address size each), then the raw
 *         key datatype message followed by the raw value datatype message.
 *         The datatype messages are embedded, never separate header messages.
 */

#define H5T_FRIEND     /* H5T_t is needed for the type checks */
#include "H5Omodule.h" /* This source code file is part of the H5O module */

#include "H5private.h"   /* Generic Functions   */
#include "H5Eprivate.h"  /* Error handling      */
#include "H5FLprivate.h" /* Free lists          */
#include "H5Opkg.h"      /* Object headers      */
#include "H5Tpkg.h"      /* Datatypes           */
#include "H5Mnativeprivate.h"

#define H5O_MAP_VERSION            0
#define H5O_MAP_FIXED_SIZE         (1 + 1 + 1 + 1 + 4 + 4 + 4)
#define H5O_MAP_FLAG_HEAP_CAP_MASK 0x03u

/* Bits 0..1 encode the heap cap; bits 2..7 are reserved. */
static const size_t H5O_map_heap_caps[] = {H5M_CRT_HEAP_MAX_DIRECT_SIZE_DEF, 8192, 16384, 32768};

static void  *H5O__map_decode(H5F_t *f, H5O_t *open_oh, unsigned mesg_flags, unsigned *ioflags, size_t p_size,
                              const uint8_t *p);
static herr_t H5O__map_encode(H5F_t *f, bool disable_shared, size_t p_size, uint8_t *p, const void *_mesg);
static void  *H5O__map_copy(const void *_mesg, void *_dest);
static size_t H5O__map_size(const H5F_t *f, bool disable_shared, const void *_mesg);
static herr_t H5O__map_reset(void *_mesg);
static herr_t H5O__map_free(void *_mesg);
static herr_t H5O__map_delete(H5F_t *f, H5O_t *open_oh, void *_mesg);
static void  *H5O__map_copy_file(H5F_t *file_src, void *native_src, H5F_t *file_dst, bool *recompute_size,
                                 unsigned *mesg_flags, H5O_copy_t *cpy_info, void *udata);
static herr_t H5O__map_debug(H5F_t *f, const void *_mesg, FILE *stream, int indent, int fwidth);

const H5O_msg_class_t H5O_MSG_MAP[1] = {{
    H5O_MAP_ID,         /* message id number              */
    "map",              /* message name for debugging     */
    sizeof(H5O_map_t),  /* native message size            */
    0,                  /* messages are not shareable     */
    H5O__map_decode,    /* decode message                 */
    H5O__map_encode,    /* encode message                 */
    H5O__map_copy,      /* copy the native value          */
    H5O__map_size,      /* size of raw message            */
    H5O__map_reset,     /* reset method                   */
    H5O__map_free,      /* free method                    */
    H5O__map_delete,    /* file delete method             */
    NULL,               /* link method                    */
    NULL,               /* set share method               */
    NULL,               /* can share method               */
    NULL,               /* pre copy native value to file  */
    H5O__map_copy_file, /* copy native value to file      */
    NULL,               /* post copy native value to file */
    NULL,               /* get creation index             */
    NULL,               /* set creation index             */
    H5O__map_debug      /* debug the message              */
}};

H5FL_DEFINE_STATIC(H5O_map_t);

static void *
H5O__map_decode(H5F_t *f, H5O_t *open_oh, unsigned H5_ATTR_UNUSED mesg_flags,
                unsigned H5_ATTR_UNUSED *ioflags, size_t p_size, const uint8_t *p)
{
    H5O_map_t *map = NULL;
    size_t     sizeof_addr;
    size_t     fixed;
    size_t     remain;
    size_t     key_enc, val_enc, key_mem, val_mem;
    uint32_t   u32;
    uint8_t    layout;
    void      *ret_value = NULL;

    FUNC_ENTER_PACKAGE

    assert(f);
    assert(p);

    sizeof_addr = H5F_SIZEOF_ADDR(f);
    fixed       = H5O_MAP_FIXED_SIZE + 2 * sizeof_addr; /* sizeof_addr is a small file constant */
    if (p_size < fixed)
        HGOTO_ERROR(H5E_OHDR, H5E_OVERFLOW, NULL, "map message too short");

    if (*p++ != H5O_MAP_VERSION)
        HGOTO_ERROR(H5E_OHDR, H5E_VERSION, NULL, "bad version number for map message");
    if (*p++ != H5M_NATIVE_HASH_LOOKUP3_64)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "unsupported map hash algorithm");
    if (*p++ != H5M_NATIVE_HEAP_ID_LEN)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "unsupported map heap ID length");
    layout = *p++;
    if (layout & ~H5O_MAP_FLAG_HEAP_CAP_MASK)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "unknown layout flags in map message");

    if (NULL == (map = H5FL_CALLOC(H5O_map_t)))
        HGOTO_ERROR(H5E_RESOURCE, H5E_NOSPACE, NULL, "memory allocation failed");
    map->heap_block_size = H5O_map_heap_caps[layout];

    UINT32DECODE(p, map->seed);
    UINT32DECODE(p, u32);
    key_enc = u32;
    UINT32DECODE(p, u32);
    val_enc = u32;
    H5F_addr_decode(f, &p, &map->heap_addr);
    H5F_addr_decode(f, &p, &map->index_addr);
    if (H5_addr_defined(map->heap_addr) != H5_addr_defined(map->index_addr))
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "inconsistent storage addresses in map message");

    remain = p_size - fixed;
    if (key_enc == 0 || val_enc == 0 || key_enc > remain || val_enc > remain - key_enc)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "bad encoded datatype sizes in map message");
    if (open_oh && open_oh->version == H5O_VERSION_1) {
        if (p_size != H5O_ALIGN_OLD(fixed + key_enc + val_enc))
            HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "invalid map message padding length");
        for (size_t i = key_enc + val_enc; i < remain; i++)
            if (p[i] != 0)
                HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "nonzero map message padding");
    }
    else if (val_enc != remain - key_enc)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "trailing bytes in map message");

    if (NULL == (map->key_type = (H5T_t *)H5O_msg_decode(f, open_oh, H5O_DTYPE_ID, key_enc, p)))
        HGOTO_ERROR(H5E_OHDR, H5E_CANTDECODE, NULL, "can't decode map key datatype");
    p += key_enc;
    if (NULL == (map->val_type = (H5T_t *)H5O_msg_decode(f, open_oh, H5O_DTYPE_ID, val_enc, p)))
        HGOTO_ERROR(H5E_OHDR, H5E_CANTDECODE, NULL, "can't decode map value datatype");

    if (H5M_native_check_type(map->key_type, &key_mem) < 0 ||
        H5M_native_check_type(map->val_type, &val_mem) < 0 || H5T_is_named(map->key_type) ||
        H5T_is_named(map->val_type))
        HGOTO_ERROR(H5E_OHDR, H5E_UNSUPPORTED, NULL, "unsupported map datatype");
    if (key_enc != H5O_msg_raw_size(f, H5O_DTYPE_ID, true, map->key_type) ||
        val_enc != H5O_msg_raw_size(f, H5O_DTYPE_ID, true, map->val_type))
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "map datatype size does not match its encoding");
    if (val_mem > H5M_NATIVE_MAX_PAIR - key_mem)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, NULL, "map key/value pair exceeds maximum size");

    ret_value = map;

done:
    if (!ret_value && map) {
        H5O__map_reset(map);
        H5FL_FREE(H5O_map_t, map);
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

static herr_t
H5O__map_encode(H5F_t *f, bool H5_ATTR_UNUSED disable_shared, size_t p_size, uint8_t *p, const void *_mesg)
{
    const H5O_map_t *map = (const H5O_map_t *)_mesg;
    size_t           key_enc, val_enc, total, layout;
    herr_t           ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE

    assert(f);
    assert(p);
    assert(map && map->key_type && map->val_type);

    if (H5_addr_defined(map->heap_addr) != H5_addr_defined(map->index_addr))
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, FAIL, "inconsistent map storage addresses");
    for (layout = 0; layout < NELMTS(H5O_map_heap_caps); layout++)
        if (H5O_map_heap_caps[layout] == map->heap_block_size)
            break;
    if (layout == NELMTS(H5O_map_heap_caps))
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, FAIL, "invalid map heap block size");

    if (0 == (key_enc = H5O_msg_raw_size(f, H5O_DTYPE_ID, true, map->key_type)) ||
        0 == (val_enc = H5O_msg_raw_size(f, H5O_DTYPE_ID, true, map->val_type)))
        HGOTO_ERROR(H5E_OHDR, H5E_CANTCOUNT, FAIL, "can't size map datatypes");
    if (key_enc > UINT32_MAX || val_enc > UINT32_MAX)
        HGOTO_ERROR(H5E_OHDR, H5E_OVERFLOW, FAIL, "encoded map datatype too large");
    total = H5O_MAP_FIXED_SIZE + 2 * (size_t)H5F_SIZEOF_ADDR(f) + key_enc + val_enc;
    if (p_size < total)
        HGOTO_ERROR(H5E_OHDR, H5E_OVERFLOW, FAIL, "output buffer too small for map message");

    *p++ = H5O_MAP_VERSION;
    *p++ = H5M_NATIVE_HASH_LOOKUP3_64;
    *p++ = H5M_NATIVE_HEAP_ID_LEN;
    *p++ = (uint8_t)layout;
    UINT32ENCODE(p, map->seed);
    UINT32ENCODE(p, (uint32_t)key_enc);
    UINT32ENCODE(p, (uint32_t)val_enc);
    H5F_addr_encode(f, &p, map->heap_addr);
    H5F_addr_encode(f, &p, map->index_addr);

    if (H5O_msg_encode(f, H5O_DTYPE_ID, true, p, map->key_type) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CANTENCODE, FAIL, "can't encode map key datatype");
    p += key_enc;
    if (H5O_msg_encode(f, H5O_DTYPE_ID, true, p, map->val_type) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CANTENCODE, FAIL, "can't encode map value datatype");
    if (p_size != SIZE_MAX)
        memset(p + val_enc, 0, p_size - total);

done:
    FUNC_LEAVE_NOAPI(ret_value)
}

static void *
H5O__map_copy(const void *_mesg, void *_dest)
{
    const H5O_map_t *src       = (const H5O_map_t *)_mesg;
    H5O_map_t       *dest      = (H5O_map_t *)_dest;
    H5T_t           *key       = NULL;
    H5T_t           *val       = NULL;
    bool             allocated = false;
    void            *ret_value = NULL;

    FUNC_ENTER_PACKAGE

    assert(src);

    if (NULL == (key = H5T_copy(src->key_type, H5T_COPY_TRANSIENT)) ||
        NULL == (val = H5T_copy(src->val_type, H5T_COPY_TRANSIENT)))
        HGOTO_ERROR(H5E_OHDR, H5E_CANTCOPY, NULL, "can't copy map datatypes");
    if (!dest) {
        if (NULL == (dest = H5FL_MALLOC(H5O_map_t)))
            HGOTO_ERROR(H5E_RESOURCE, H5E_NOSPACE, NULL, "memory allocation failed");
        allocated = true;
    }

    *dest          = *src;
    dest->key_type = key;
    dest->val_type = val;
    key = val = NULL;
    ret_value = dest;

done:
    if (!ret_value) {
        if (key && H5T_close_real(key) < 0)
            HDONE_ERROR(H5E_OHDR, H5E_CANTFREE, NULL, "can't release key datatype");
        if (val && H5T_close_real(val) < 0)
            HDONE_ERROR(H5E_OHDR, H5E_CANTFREE, NULL, "can't release value datatype");
        if (allocated)
            H5FL_FREE(H5O_map_t, dest);
    }
    FUNC_LEAVE_NOAPI(ret_value)
}

static size_t
H5O__map_size(const H5F_t *f, bool H5_ATTR_UNUSED disable_shared, const void *_mesg)
{
    const H5O_map_t *map = (const H5O_map_t *)_mesg;
    size_t           key_enc, val_enc;
    size_t           ret_value = 0;

    FUNC_ENTER_PACKAGE

    if (!map->key_type || !map->val_type)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, 0, "map message has no datatypes");
    if (0 == (key_enc = H5O_msg_raw_size(f, H5O_DTYPE_ID, true, map->key_type)) ||
        0 == (val_enc = H5O_msg_raw_size(f, H5O_DTYPE_ID, true, map->val_type)))
        HGOTO_ERROR(H5E_OHDR, H5E_CANTCOUNT, 0, "can't size map datatypes");

    ret_value = H5O_MAP_FIXED_SIZE + 2 * (size_t)H5F_SIZEOF_ADDR(f) + key_enc + val_enc;

done:
    FUNC_LEAVE_NOAPI(ret_value)
}

/* Frees nested datatypes but not the struct itself */
static herr_t
H5O__map_reset(void *_mesg)
{
    H5O_map_t *map       = (H5O_map_t *)_mesg;
    herr_t     ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE

    assert(map);

    if (map->key_type && H5T_close_real(map->key_type) < 0)
        HDONE_ERROR(H5E_OHDR, H5E_CANTFREE, FAIL, "can't release map key datatype");
    if (map->val_type && H5T_close_real(map->val_type) < 0)
        HDONE_ERROR(H5E_OHDR, H5E_CANTFREE, FAIL, "can't release map value datatype");
    memset(map, 0, sizeof(*map));
    map->heap_addr       = HADDR_UNDEF;
    map->index_addr      = HADDR_UNDEF;
    map->heap_block_size = H5M_CRT_HEAP_MAX_DIRECT_SIZE_DEF;

    FUNC_LEAVE_NOAPI(ret_value)
}

static herr_t
H5O__map_free(void *_mesg)
{
    FUNC_ENTER_PACKAGE_NOERR

    assert(_mesg);
    _mesg = H5FL_FREE(H5O_map_t, _mesg);
    (void)_mesg;

    FUNC_LEAVE_NOAPI(SUCCEED)
}

/* The parent closes any open B-tree/heap handles before deleting the object */
static herr_t
H5O__map_delete(H5F_t *f, H5O_t H5_ATTR_UNUSED *open_oh, void *_mesg)
{
    H5O_map_t *map       = (H5O_map_t *)_mesg;
    H5HF_t    *heap      = NULL;
    H5B2_t    *tree      = NULL;
    herr_t     ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE

    assert(f);
    assert(map);

    if (H5M_native_storage_open(f, map, &heap, &tree) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_BADVALUE, FAIL, "invalid native map storage");
    if (!heap)
        HGOTO_DONE(SUCCEED);
    if (H5B2_close(tree) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CLOSEERROR, FAIL, "can't close map index");
    tree = NULL;
    if (H5HF_close(heap) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CLOSEERROR, FAIL, "can't close map heap");
    heap = NULL;

    if (H5_addr_defined(map->index_addr) && H5B2_delete(f, map->index_addr, NULL, NULL, NULL) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CANTDELETE, FAIL, "unable to delete map index");
    if (H5_addr_defined(map->heap_addr) && H5HF_delete(f, map->heap_addr) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CANTDELETE, FAIL, "unable to delete map heap");

done:
    if (tree)
        H5B2_close(tree);
    if (heap)
        H5HF_close(heap);
    FUNC_LEAVE_NOAPI(ret_value)
}

/* Embedded datatypes stay transient; storage addresses and heap identifiers
 * must be rebuilt even when the source and destination are in the same file. */
static void *
H5O__map_copy_file(H5F_t *file_src, void *native_src, H5F_t *file_dst, bool *recompute_size,
                   unsigned H5_ATTR_UNUSED *mesg_flags, H5O_copy_t H5_ATTR_UNUSED *cpy_info,
                   void H5_ATTR_UNUSED *udata)
{
    H5O_map_t *dest      = NULL;
    void      *ret_value = NULL;

    FUNC_ENTER_PACKAGE_TAG(H5AC__COPIED_TAG)

    if (NULL == (dest = H5O__map_copy(native_src, NULL)))
        HGOTO_ERROR(H5E_OHDR, H5E_CANTCOPY, NULL, "can't copy map datatypes");
    dest->heap_addr = dest->index_addr = HADDR_UNDEF;
    if (H5T_set_version(file_dst, dest->key_type) < 0 || H5T_set_version(file_dst, dest->val_type) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CANTSET, NULL, "can't set copied map datatype versions");
    if (H5M_native_storage_copy(file_src, native_src, file_dst, dest) < 0)
        HGOTO_ERROR(H5E_OHDR, H5E_CANTCOPY, NULL, "can't copy map storage");

    /* Address widths and embedded datatype encodings can differ between files. */
    *recompute_size = true;
    ret_value       = dest;

done:
    if (!ret_value && dest) {
        H5O__map_reset(dest);
        H5FL_FREE(H5O_map_t, dest);
    }
    FUNC_LEAVE_NOAPI_TAG(ret_value)
}

static herr_t
H5O__map_debug(H5F_t H5_ATTR_UNUSED *f, const void *_mesg, FILE *stream, int indent, int fwidth)
{
    const H5O_map_t *map = (const H5O_map_t *)_mesg;

    FUNC_ENTER_PACKAGE_NOERR

    assert(map);
    assert(stream);

    fprintf(stream, "%*s%-*s %" PRIu32 "\n", indent, "", fwidth, "Hash seed:", map->seed);
    fprintf(stream, "%*s%-*s %" PRIuHADDR "\n", indent, "", fwidth, "Heap address:", map->heap_addr);
    fprintf(stream, "%*s%-*s %" PRIuHADDR "\n", indent, "", fwidth, "Index address:", map->index_addr);
    fprintf(stream, "%*s%-*s %zu bytes\n", indent, "", fwidth, "Heap block cap:", map->heap_block_size);
    if (map->key_type)
        fprintf(stream, "%*s%-*s %zu bytes\n", indent, "", fwidth, "Key size:", H5T_get_size(map->key_type));
    if (map->val_type)
        fprintf(stream, "%*s%-*s %zu bytes\n", indent, "", fwidth,
                "Value size:", H5T_get_size(map->val_type));

    FUNC_LEAVE_NOAPI(SUCCEED)
}
