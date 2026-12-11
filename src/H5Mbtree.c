/* Copyright by The HDF Group. All rights reserved.
 * See the LICENSE file in the source distribution for terms of use.
 */

/*
 * Purpose: v2 B-tree class for the native map index.
 *
 * Records are {64-bit hash, 16-byte fractal heap ID}.  The heap object holds
 * the encoded key bytes followed by the encoded value bytes.  Order is by hash
 * first, then (on equal hash) by the first key_size bytes of the heap object,
 * compared lexicographically.
 */

#include "H5Mmodule.h" /* This source code file is part of the H5M module */

#include "H5private.h"  /* Generic Functions */
#include "H5Eprivate.h" /* Error handling    */
#include "H5Mnativeprivate.h"

static herr_t H5M__bt2_store(void *nrecord, const void *udata);
static herr_t H5M__bt2_compare(const void *rec1, const void *rec2, int *result);
static herr_t H5M__bt2_encode(uint8_t *raw, const void *nrecord, void *ctx);
static herr_t H5M__bt2_decode(const uint8_t *raw, void *nrecord, void *ctx);
static herr_t H5M__bt2_debug(FILE *stream, int indent, int fwidth, const void *record, const void *ctx);

const H5B2_class_t H5M_BT2[1] = {{
    H5B2_MAP_ID,              /* Type of B-tree */
    "H5B2_MAP_ID",            /* Name of B-tree class */
    sizeof(H5M_native_rec_t), /* Size of native record */
    NULL,                     /* No client callback context */
    NULL,                     /* No client callback context to destroy */
    H5M__bt2_store,           /* Record storage callback */
    H5M__bt2_compare,         /* Record comparison callback */
    H5M__bt2_encode,          /* Record encoding callback */
    H5M__bt2_decode,          /* Record decoding callback */
    H5M__bt2_debug            /* Record debugging callback */
}};

/* Operator data for comparing the lookup key against a stored heap object */
typedef struct H5M_bt2_cmp_t {
    const H5M_native_ud_t *ud;
    int                    cmp; /* <0, 0, >0: lookup key vs stored key */
} H5M_bt2_cmp_t;

static herr_t
H5M__bt2_store(void *nrecord, const void *udata)
{
    FUNC_ENTER_PACKAGE_NOERR

    *(H5M_native_rec_t *)nrecord = ((const H5M_native_ud_t *)udata)->rec;

    FUNC_LEAVE_NOAPI(SUCCEED)
}

static herr_t
H5M__bt2_key_op(const void *obj, size_t obj_len, void *_op_data)
{
    H5M_bt2_cmp_t *op        = (H5M_bt2_cmp_t *)_op_data;
    herr_t         ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE

    if (obj_len != op->ud->pair_size)
        HGOTO_ERROR(H5E_BTREE, H5E_BADVALUE, FAIL, "map heap object size does not match expected pair size");
    if (op->ud->key_size == 0 || op->ud->key_size > obj_len)
        HGOTO_ERROR(H5E_BTREE, H5E_BADVALUE, FAIL, "invalid map key size");

    {
        int c   = memcmp(op->ud->key, obj, op->ud->key_size);
        op->cmp = (c < 0) ? -1 : (c > 0) ? 1 : 0;
    }

done:
    FUNC_LEAVE_NOAPI(ret_value)
}

/* rec1 is always the lookup/insert user data, rec2 a stored native record */
static herr_t
H5M__bt2_compare(const void *rec1, const void *rec2, int *result)
{
    const H5M_native_ud_t  *ud        = (const H5M_native_ud_t *)rec1;
    const H5M_native_rec_t *rec       = (const H5M_native_rec_t *)rec2;
    herr_t                  ret_value = SUCCEED;

    FUNC_ENTER_PACKAGE

    if (ud->rec.hash < rec->hash)
        *result = -1;
    else if (ud->rec.hash > rec->hash)
        *result = 1;
    else {
        H5M_bt2_cmp_t op;

        if (!ud->heap || !ud->key)
            HGOTO_ERROR(H5E_BTREE, H5E_BADVALUE, FAIL, "hash collision needs heap and key for tie break");

        op.ud  = ud;
        op.cmp = 0;
        if (H5HF_op(ud->heap, rec->id, H5M__bt2_key_op, &op) < 0)
            HGOTO_ERROR(H5E_BTREE, H5E_CANTCOMPARE, FAIL, "can't compare map keys");
        *result = op.cmp;
    }

done:
    FUNC_LEAVE_NOAPI(ret_value)
}

static herr_t
H5M__bt2_encode(uint8_t *raw, const void *nrecord, void H5_ATTR_UNUSED *ctx)
{
    const H5M_native_rec_t *rec = (const H5M_native_rec_t *)nrecord;

    FUNC_ENTER_PACKAGE_NOERR

    UINT64ENCODE(raw, rec->hash);
    H5MM_memcpy(raw, rec->id, H5M_NATIVE_HEAP_ID_LEN);

    FUNC_LEAVE_NOAPI(SUCCEED)
}

static herr_t
H5M__bt2_decode(const uint8_t *raw, void *nrecord, void H5_ATTR_UNUSED *ctx)
{
    H5M_native_rec_t *rec = (H5M_native_rec_t *)nrecord;

    FUNC_ENTER_PACKAGE_NOERR

    UINT64DECODE(raw, rec->hash);
    H5MM_memcpy(rec->id, raw, H5M_NATIVE_HEAP_ID_LEN);

    FUNC_LEAVE_NOAPI(SUCCEED)
}

static herr_t
H5M__bt2_debug(FILE *stream, int indent, int fwidth, const void *record, const void H5_ATTR_UNUSED *ctx)
{
    const H5M_native_rec_t *rec = (const H5M_native_rec_t *)record;
    unsigned                u;

    FUNC_ENTER_PACKAGE_NOERR

    fprintf(stream, "%*s%-*s 0x%016" PRIx64 "\n", indent, "", fwidth, "Hash:", rec->hash);
    fprintf(stream, "%*s%-*s ", indent, "", fwidth, "Heap ID:");
    for (u = 0; u < H5M_NATIVE_HEAP_ID_LEN; u++)
        fprintf(stream, "%02x", (unsigned)rec->id[u]);
    fprintf(stream, "\n");

    FUNC_LEAVE_NOAPI(SUCCEED)
}
