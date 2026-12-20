#pragma once

/* Public C interface of the M0 probe VFD: a pread/pwrite file driver that
 * records every callback HDF5 makes. Needs only hdf5.h. */

#include <stddef.h>
#include <stdint.h>

#include "hdf5.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque, caller-owned transaction handle. Valid until objstore_probe_txn_free
 * returns OBJSTORE_PROBE_OK. */
typedef struct objstore_probe_txn objstore_probe_txn_t;

#define OBJSTORE_PROBE_OK      0
#define OBJSTORE_PROBE_BUSY    1 /* FAPL borrows or file attachments outstanding */
#define OBJSTORE_PROBE_INVALID 2 /* unknown or already freed handle */

#define OBJSTORE_PROBE_NA UINT64_MAX /* "not applicable" in numeric trace fields */

typedef enum {
    OBJSTORE_PROBE_FLMAP_DICHOTOMY = 0, /* what sec2 uses */
    OBJSTORE_PROBE_FLMAP_SINGLE    = 1  /* H5FD_FLMAP_SINGLE */
} objstore_probe_flmap_t;

/* One record per callback, plus one per borrow/attachment counter change.
 *  addr: address argument; for get_eoa/get_eof it is the RETURNED address.
 *  aux:  cmp -> serial of the second file; open -> flags; lock -> rw;
 *        query -> returned feature flags; counter events -> the new count.
 *  status: 0 success, -1 failure; for cmp the comparison result; for
 *        txn_free the OBJSTORE_PROBE_* code.
 *  mem_type / closing are -1 when the callback has no such argument. */
typedef struct {
    uint64_t seq;
    char     callback[32];
    uint64_t instance_id;
    uint64_t txn_serial;
    int      mem_type;
    uint64_t addr;
    uint64_t size;
    int      closing;
    uint64_t eoa_before, eoa_after;
    uint64_t eof_before, eof_after;
    int      status;
    uint64_t aux;
} objstore_probe_trace_record_t;

/* Feature flags the driver reports from its `query` callback. Non-zero means
 * the flag is reported. The defaults (all 1) are what the probe always did. */
typedef struct {
    int accumulate_metadata; /* H5FD_FEAT_ACCUMULATE_METADATA */
    int aggregate_metadata;  /* H5FD_FEAT_AGGREGATE_METADATA */
    int aggregate_smalldata; /* H5FD_FEAT_AGGREGATE_SMALLDATA */
    int data_sieve;          /* H5FD_FEAT_DATA_SIEVE */
} objstore_probe_features_t;

void objstore_probe_features_default(objstore_probe_features_t *out);

/* ---- driver ---- */

/* Registers (once per free-list map) and returns the driver id. */
hid_t objstore_probe_register(objstore_probe_flmap_t flmap);

/* Sets the driver on fapl, stores txn (NULL is accepted only for read-only
 * opens) and forces H5F_CLOSE_SEMI. The first form uses the build-time
 * default free-list map (OBJSTORE_PROBE_DEFAULT_FLMAP). */
herr_t H5Pset_fapl_objstore_probe(hid_t fapl, objstore_probe_txn_t *txn);
herr_t H5Pset_fapl_objstore_probe_flmap(hid_t fapl, objstore_probe_txn_t *txn, objstore_probe_flmap_t flmap);

/* As above, with explicit feature flags (NULL means defaults). The flags are
 * stored in the FAPL, so two FAPLs may differ. */
herr_t H5Pset_fapl_objstore_probe_ex(hid_t fapl, objstore_probe_txn_t *txn, objstore_probe_flmap_t flmap,
                                     const objstore_probe_features_t *features);

/* Experiment knob, default 1: open rejects a FAPL whose close degree is not
 * H5F_CLOSE_SEMI. Set 0 to observe what HDF5 itself does with WEAK. */
void objstore_probe_set_enforce_close_degree(int enforce);

/* ---- transactions ---- */

objstore_probe_txn_t *objstore_probe_txn_create(void);
/* Returns OBJSTORE_PROBE_BUSY while any FAPL borrow or attachment is held. */
int      objstore_probe_txn_free(objstore_probe_txn_t *txn);
/* The three accessors below accept any pointer value. For a handle that is
 * NULL, never created or already freed they return a sentinel and touch
 * nothing: OBJSTORE_PROBE_NA for the serial, -1 for the two counts. */
uint64_t objstore_probe_txn_serial(const objstore_probe_txn_t *txn);
int      objstore_probe_txn_fapl_borrows(const objstore_probe_txn_t *txn);
int      objstore_probe_txn_attachments(const objstore_probe_txn_t *txn);

/* Sticky error: the first failed write, flush or truncate on any file of the
 * transaction (real or injected). Never cleared. Returns 1 and fills the
 * outputs (either may be NULL) when set, 0 when not set, -1 for a bad handle.
 * seq is the trace sequence number of the failing callback record. */
int objstore_probe_txn_sticky_error(const objstore_probe_txn_t *txn, char *callback, size_t callback_cap,
                                    uint64_t *seq);

/* ---- trace ---- */

size_t objstore_probe_trace_size(void);
/* Returns 0 on success, nonzero when index is out of range. */
int  objstore_probe_trace_get(size_t index, objstore_probe_trace_record_t *out);
void objstore_probe_trace_clear(void); /* does not reset the sequence counter */
/* Writes the whole trace as JSON Lines. Returns 0 on success. */
int objstore_probe_trace_write_jsonl(const char *path);

/* ---- fault injection (off by default) ---- */

/* The nth (1-based) call of `callback` after this call fails once. Returns 0
 * on success. */
int  objstore_probe_fault_set(const char *callback, uint64_t nth);
/* As fault_set, but only calls whose `closing` argument equals closing_filter
 * are counted (0 or 1; -1 counts every call). Only flush and truncate carry
 * a closing argument. */
int objstore_probe_fault_set_closing(const char *callback, uint64_t nth, int closing_filter);
void objstore_probe_fault_clear(void);

#ifdef __cplusplus
}
#endif
