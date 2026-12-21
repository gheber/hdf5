#pragma once
#include <stdint.h>
#include <hdf5.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Serialize calls and finish all transactions before H5close. */
typedef struct os_store os_store_t;
typedef struct os_txn   os_txn_t;
typedef enum { OS_COMMIT, OS_BRANCH, OS_UPDATE, OS_FORK } os_mode_t;
typedef enum { OS_OK, OS_INVALID, OS_BUSY, OS_ERROR, OS_REFUSED, OS_LOST, OS_UNKNOWN } os_result_t;
typedef enum {
    OS_READY,
    OS_OPENING,
    OS_ACTIVE,
    OS_CLOSING,
    OS_CLOSED,
    OS_ELIGIBLE,
    OS_FAILED,
    OS_RELEASED,
    OS_ABORTED,
    OS_PUBLISHED,
    OS_DEFEATED,
    OS_UNRESOLVED
} os_state_t;
typedef struct {
    os_state_t state;
    uint64_t   serial, borrows, attachments, eoa, eof, first_failure;
    int        owns_file, veto;
    char       pin[65], attempted[65], callback[16], code[32], reason[32];
} os_info_t;

os_result_t os_store_open(const char *lineage, const char *external, os_store_t **out);
os_result_t os_store_free(os_store_t **store);
/* Pass an OS_* mode as an integer so invalid C inputs can be rejected. */
os_result_t os_begin(os_store_t *store, int mode, const char *selector, const char *new_branch,
                     const char *name, int verify, os_txn_t **out);
herr_t      H5Pset_fapl_objstore(hid_t fapl, os_txn_t *t);
/* The file id is borrowed. Close children and extra references before os_close. */
os_result_t os_open(os_txn_t *t, hid_t fapl, hid_t *file);
os_result_t os_close(os_txn_t *t);
/* Close never publishes. Approve explicitly or veto with app_ok=0. */
os_result_t os_decide(os_txn_t *t, int app_ok);
/* OS_UNKNOWN retains the transaction and store for inspection only. */
os_result_t os_publish(os_txn_t *t);
os_result_t os_release(os_txn_t *t);
os_result_t os_abort(os_txn_t *t);
os_result_t os_info(const os_txn_t *t, os_info_t *out);
os_result_t os_free(os_txn_t **t);

#ifdef __cplusplus
}
#endif
