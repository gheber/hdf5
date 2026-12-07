/* Experimental creation API for the isolated heap-block test only.
 * Not a production HDF5 header or an adopted API.
 */
#ifndef MAP_HEAP_OPTION_H
#define MAP_HEAP_OPTION_H
#include "hdf5.h"
#define MAP_HEAP_OPTION_NAME    "map_heap_max_direct_size"
#define MAP_HEAP_OPTION_DEFAULT ((size_t)65536)
#ifdef __cplusplus
extern "C" {
#endif
/* Only powers of two from 8192 through 65536 bytes. Default: 65536.
 * This is a maximum, not a fixed allocation size. Start blocks remain 1024.
 */
H5_DLL herr_t H5Pset_map_heap_block_size(hid_t mcpl_id, size_t bytes);
H5_DLL herr_t H5Pget_map_heap_block_size(hid_t mcpl_id, size_t *bytes);
#ifdef __cplusplus
}
#endif
#endif
