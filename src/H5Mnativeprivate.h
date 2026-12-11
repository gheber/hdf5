/* Copyright by The HDF Group. All rights reserved.
 * See the LICENSE file in the source distribution for terms of use.
 */
#ifndef H5Mnativeprivate_H
#define H5Mnativeprivate_H

#include "H5Mprivate.h"
#include "H5B2private.h"
#include "H5Gprivate.h"
#include "H5HFprivate.h"

/* Experimental format constants, not allocations in the published format. */
#define H5M_NATIVE_HEAP_ID_LEN     16
#define H5M_NATIVE_RECORD_SIZE     (8 + H5M_NATIVE_HEAP_ID_LEN)
#define H5M_NATIVE_HASH_LOOKUP3_64 1
#define H5M_NATIVE_MAX_PAIR        ((size_t)1024 * 1024)

typedef struct H5O_map_t {
    H5T_t   *key_type;
    H5T_t   *val_type;
    haddr_t  heap_addr;
    haddr_t  index_addr;
    uint32_t seed;
    size_t   heap_block_size;
} H5O_map_t;

typedef struct H5M_native_rec_t {
    uint64_t hash;
    uint8_t  id[H5M_NATIVE_HEAP_ID_LEN];
} H5M_native_rec_t;

typedef struct H5M_native_ud_t {
    H5M_native_rec_t rec;
    H5HF_t          *heap;
    const uint8_t   *key;
    size_t           key_size;
    size_t           pair_size;
} H5M_native_ud_t;

typedef struct H5M_native_t H5M_native_t;
typedef struct H5M_native_create_t {
    hid_t key_type_id;
    hid_t val_type_id;
    hid_t mcpl_id;
    hid_t mapl_id;
} H5M_native_create_t;

H5_DLLVAR const H5B2_class_t H5M_BT2[1];
H5_DLL herr_t                H5M_native_check_type(const H5T_t *dt, size_t *size);
H5_DLL herr_t        H5M_native_storage_open(H5F_t *f, const H5O_map_t *info, H5HF_t **heap, H5B2_t **tree);
H5_DLL herr_t        H5M_native_storage_copy(H5F_t *src, const H5O_map_t *info, H5F_t *dst, H5O_map_t *copy);
H5_DLL H5O_loc_t    *H5M_native_oloc(void *map);
H5_DLL H5G_name_t   *H5M_native_nameof(void *map);
H5_DLL H5M_native_t *H5M_native_open(const H5G_loc_t *loc, hid_t mapl_id);
H5_DLL herr_t        H5M_native_close(H5M_native_t *map);
H5_DLL herr_t H5VL__native_map_optional(void *obj, H5VL_optional_args_t *args, hid_t dxpl_id, void **req);

#endif
