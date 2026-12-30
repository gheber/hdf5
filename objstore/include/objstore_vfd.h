#pragma once
#include <stddef.h>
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
    OS_UNRESOLVED,
    OS_DETACHED
} os_state_t;
/* What the store proved. Only OS_PROOF_OK and OS_PROOF_LOST resolve a transaction. */
typedef enum { OS_PROOF_UNKNOWN, OS_PROOF_OK, OS_PROOF_LOST } os_proof_t;
typedef struct {
    os_proof_t outcome;
    int        retryable;         /* The ref still showed the original condition. Not an authorization. */
    int        backend_violation; /* The store broke the token contract. Do not retry. */
    int        attempted;         /* os_retry_exact entered the sender, even if delivery is uncertain. */
} os_recovery_t;
typedef struct {
    os_state_t state;
    uint64_t   serial, borrows, attachments, eoa, eof, first_failure;
    int        owns_file, veto;
    char       pin[65], attempted[65], callback[16], code[32], reason[32];
    char       operation[33]; /* 32 hex digits when prepared, otherwise empty. Not proof of a send. */
} os_info_t;

os_result_t os_store_open(const char *lineage, const char *external, os_store_t **out);
/* Read-only S3 view of exact commits. Invalid arguments return OS_INVALID first: bucket and region
 * must be nonempty and loopback_port at most 65535. Only then, without an S3 build
 * (OBJSTORE_WITH_S3), it returns OS_REFUSED.
 * lineage and external both NULL select an all-S3 store: commits, nodes, packs and external files
 * all come from the bucket. Both set select a routed store: the lineage objects of an already
 * imported commit stay in those existing local directories (never created here) and only external
 * files come from the bucket. Nothing is copied between them, and there is no fallback.
 * Prefixes may be NULL ("lineage", "external"). immutable_keys lists relative external keys that
 * need no S3 version pin. A nonzero loopback_port selects anonymous HTTP on 127.0.0.1 (fixtures).
 * Only OS_COMMIT transactions are accepted: other modes and os_store_bind_journal return OS_REFUSED.
 * The store owns the S3 client. Free it after every transaction is freed. */
typedef struct {
    const char        *bucket, *region, *lineage_prefix, *external_prefix;
    const char *const *immutable_keys;
    size_t             immutable_key_count;
    unsigned           loopback_port;
} os_s3_config_t;
os_result_t os_store_open_s3(const os_s3_config_t *s3, const char *lineage, const char *external,
                             os_store_t **out);
/* Qualification only: attach to a provisioned lineage on 127.0.0.1 (port 1..65535).
 * Each attach requires experiments/publish/<nanoseconds> with a decimal Unix timestamp
 * (no leading zero) between now minus five minutes and now, inclusive.
 * Automatically binds the private journal directory. Other builds return OS_REFUSED. */
typedef struct {
    const char *bucket, *region, *prefix, *lineage_id, *journal_dir;
    unsigned    loopback_port, max_requests, max_retries, timeout_ms;
} os_s3_slot_config_t;
os_result_t os_store_open_s3_slots(const os_s3_slot_config_t *s3, os_store_t **out);

/* Required before OS_UPDATE or OS_FORK. The store holds the directory lock until free.
 * The directory must be private, durable and outside the store. Supply a stable namespace
 * and 32 hex digits identifying the lineage. Readers need no journal. */
os_result_t os_store_bind_journal(os_store_t *store, const char *directory, const char *store_namespace,
                                  const char *lineage_id);
os_result_t os_store_free(os_store_t **store);

typedef enum { OS_MAP_FIXED, OS_MAP_HYBRID, OS_MAP_SCOPED, OS_MAP_SCOPED_ADAPTIVE } os_map_policy_t;
/* os_begin uses OS_MAP_FIXED. Integer mode and policy allow rejection of invalid C inputs. */
os_result_t os_begin_with_map(os_store_t *store, int mode, const char *selector, const char *new_branch,
                              const char *name, int verify, int policy, os_txn_t **out);
os_result_t os_begin(os_store_t *store, int mode, const char *selector, const char *new_branch,
                     const char *name, int verify, os_txn_t **out);
/* Opt in for one OS_COMMIT or OS_BRANCH reader. Zero pages selects the uncached path.
 * Nonzero capacity maps logical page p to slot p % max_pages. Collisions replace the old page.
 * Hits recheck pack size, not same-size mutations. Packs must remain immutable. */
os_result_t os_begin_read_cached(os_store_t *store, int mode, const char *selector, const char *name,
                                 int verify, size_t max_pages, os_txn_t **out);
herr_t      H5Pset_fapl_objstore(hid_t fapl, os_txn_t *t);
/* The file id is borrowed. Close children and extra references before os_close. */
os_result_t os_open(os_txn_t *t, hid_t fapl, hid_t *file);
os_result_t os_close(os_txn_t *t);
/* Close never publishes. Approve explicitly or veto with app_ok=0. */
os_result_t os_decide(os_txn_t *t, int app_ok);
/* OS_UNKNOWN retains the transaction and store. A reason of
 * "journal_uncertain" means no send, but an intent may survive. Do not discard it. */
os_result_t os_publish(os_txn_t *t);
/* Transfer unknown delivery to the original durable journal. Close all borrows first.
 * Success permits os_free but does not resolve publication or retire the intent. */
os_result_t os_detach(os_txn_t *t);
/* Recovery of an OS_UNRESOLVED update or fork after an intent was recorded (reason is not
 * "journal_uncertain"). Both reload the original journal record, require the checksum installed at
 * publication, and use that single load. Neither retires the record. Close FAPL borrows
 * afterwards; os_free still needs them released.
 * os_reconcile never writes. It returns OS_OK (now OS_PUBLISHED), OS_LOST (now OS_DEFEATED) only when
 * the store proves it, otherwise OS_UNKNOWN and the transaction stays OS_UNRESOLVED. walk_limit
 * bounds the ancestry walk and must be nonzero.
 * os_retry_exact is the caller's explicit authorization for one identical submission, and only when a
 * fresh read shows the original condition. A 412 on the retry is OS_UNKNOWN, never OS_LOST: call
 * os_reconcile. OS_BUSY: not recoverable now (no intent digest, record not verifiable is OS_UNKNOWN
 * instead), recovery already in progress. OS_REFUSED: not OS_UNRESOLVED. */
os_result_t os_reconcile(os_txn_t *t, uint64_t walk_limit, os_recovery_t *out);
os_result_t os_retry_exact(os_txn_t *t, os_recovery_t *out);
os_result_t os_release(os_txn_t *t);
os_result_t os_abort(os_txn_t *t);
os_result_t os_info(const os_txn_t *t, os_info_t *out);
os_result_t os_free(os_txn_t **t);

#ifdef __cplusplus
}
#endif
