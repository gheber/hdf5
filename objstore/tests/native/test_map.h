#pragma once

#include <stdlib.h>
#include <string.h>

#include "objstore_vfd.h"

static inline os_result_t
test_begin(os_store_t *store, int mode, const char *selector, const char *branch, const char *name,
           int verify, os_txn_t **out)
{
    const char *map = getenv("OBJSTORE_TEST_MAP");
    if (!map || !strcmp(map, "fixed"))
        return os_begin(store, mode, selector, branch, name, verify, out);
    if (strcmp(map, "hybrid"))
        abort();
    return os_begin_with_map(store, mode, selector, branch, name, verify, OS_MAP_HYBRID, out);
}
