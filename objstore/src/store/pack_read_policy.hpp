#pragma once

#ifdef OBJSTORE_WITH_S3
#include "objstore/s3_store.hpp"

namespace objstore::pack_read_policy {

// These fast paths require direct S3. Keep the cast and its null check at each call site
// so the surrounding short-circuit predicates retain their original order.
inline bool
checks_direct_s3_pack_size(const s3_store_t &s3) noexcept
{
    return s3.checks_pack_size_on_get();
}

} // namespace objstore::pack_read_policy
#endif
