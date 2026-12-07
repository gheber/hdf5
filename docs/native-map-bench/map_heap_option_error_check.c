/* Isolated getter cleanup fault controls. Never link this helper into HDF5.
 * ELF interposition calls the real close, then injects a reported failure.
 * This isolates property-list ownership without leaking storage wrappers.
 */
#define _GNU_SOURCE
#include "map_heap_option.h"
#include "H5private.h"
#include "H5B2private.h"
#include "H5HFprivate.h"
#include "H5Iprivate.h"
#include <dlfcn.h>

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "FAILED %s line %d\n", #c, __LINE__);                                            \
            exit(2);                                                                                         \
        }                                                                                                    \
    } while (0)
static unsigned fail_kind, injections;

herr_t
H5B2_close(H5B2_t *tree)
{
    herr_t (*real_close)(H5B2_t *);
    void *symbol = dlsym(RTLD_NEXT, "H5B2_close");
    bool  fail   = fail_kind == 1;
    CHECK(symbol && sizeof(real_close) == sizeof(symbol));
    memcpy(&real_close, &symbol, sizeof(real_close));
    if (fail)
        fail_kind = 0;
    herr_t status = real_close(tree);
    if (fail) {
        CHECK(status >= 0);
        injections++;
        return -1;
    }
    return status;
}

herr_t
H5HF_close(H5HF_t *heap)
{
    herr_t (*real_close)(H5HF_t *);
    void *symbol = dlsym(RTLD_NEXT, "H5HF_close");
    bool  fail   = fail_kind == 2;
    CHECK(symbol && sizeof(real_close) == sizeof(symbol));
    memcpy(&real_close, &symbol, sizeof(real_close));
    if (fail)
        fail_kind = 0;
    herr_t status = real_close(heap);
    if (fail) {
        CHECK(status >= 0);
        injections++;
        return -1;
    }
    return status;
}

int
main(void)
{
    hid_t p, f, m, cp;
    CHECK(H5open() >= 0 && (p = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
    CHECK(H5Pset_libver_bounds(p, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    CHECK((f = H5Fcreate("getter-cleanup.h5", H5F_ACC_EXCL, H5P_DEFAULT, p)) >= 0);
    CHECK((m = H5Mcreate(f, "m", H5T_NATIVE_UINT64, H5T_NATIVE_INT, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) >=
          0);
    CHECK((cp = H5Mget_create_plist(m)) >= 0 && H5Pclose(cp) >= 0);
    for (unsigned kind = 1; kind <= 2; kind++)
        for (unsigned repeat = 0; repeat < 3; repeat++) {
            int64_t before = H5I_nmembers(H5I_GENPROP_LST), after;
            CHECK(before > 0);
            fail_kind = kind;
            H5E_BEGIN_TRY
            {
                cp = H5Mget_create_plist(m);
            }
            H5E_END_TRY
            CHECK(cp < 0 && fail_kind == 0);
            after = H5I_nmembers(H5I_GENPROP_LST);
            printf("close_kind=%u repeat=%u property_ids_before=%lld after=%lld\n", kind, repeat,
                   (long long)before, (long long)after);
            fflush(stdout);
            CHECK(after == before);
            CHECK((cp = H5Mget_create_plist(m)) >= 0 && H5Pclose(cp) >= 0);
        }
    CHECK(injections == 6);
    CHECK(H5Mclose(m) >= 0 && H5Fclose(f) >= 0 && H5Pclose(p) >= 0 && H5close() >= 0);
    CHECK(remove("getter-cleanup.h5") == 0);
    puts("All six getter close-failure controls passed without property-list leaks.");
    return 0;
}
