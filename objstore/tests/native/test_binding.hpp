#pragma once

#include <filesystem>
#include <sys/stat.h>

#include "objstore/publication_journal.hpp"
#include "objstore_vfd.h"

namespace objstore_test {
inline auto
native_journal(const std::filesystem::path &root)
{
    auto path = root / "journal";
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
        throw std::system_error(errno, std::generic_category(), "create journal");
    return objstore::local_journal_t::open(path, {"native", {1}}).value();
}

inline os_result_t
bind_native(os_store_t *store, const std::filesystem::path &root)
{
    return os_store_bind_journal(store, (root / "journal").c_str(), "native",
                                 "01000000000000000000000000000000");
}
} // namespace objstore_test
