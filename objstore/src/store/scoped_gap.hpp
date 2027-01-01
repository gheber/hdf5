#pragma once

#include "objstore/store_io.hpp"

namespace objstore {
// Writer scratch only. Verify against the staged trailer and clear the interior gap.
result_t<void> read_staged_gap(object_store_t &store, std::string_view id, std::uint64_t offset,
                               std::size_t page_size, std::span<std::byte> out, const leaf_pack_t &pack,
                               std::size_t gap);
} // namespace objstore
