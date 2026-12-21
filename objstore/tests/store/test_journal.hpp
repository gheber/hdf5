#pragma once

#include <sys/stat.h>

#include "objstore/publication_journal.hpp"
#include "store_test_common.hpp"

namespace objstore_test {

// Each independent test writer owns a private directory outside its object store.
struct test_journal_t {
    scratch_dir_t                              scratch{"journal", false};
    std::unique_ptr<objstore::local_journal_t> journal =
        objstore::local_journal_t::open(scratch.lineage_root().parent_path(), {"test", {1}}).value();
};

} // namespace objstore_test
