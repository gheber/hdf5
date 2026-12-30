#pragma once

#include <cstddef>
#include <span>
#include <string_view>

#include "objstore/error.hpp"

namespace objstore::format_detail {

// Validate the fixed header before classifying short bodies or hashing a typed read.
result_t<std::size_t> node_size(std::span<const std::byte> bytes) noexcept;
result_t<std::size_t> commit_size(std::span<const std::byte> bytes) noexcept;
bool                  valid_dense_root(std::span<const std::byte> bytes);
bool                  valid_version_text(std::string_view text) noexcept;

} // namespace objstore::format_detail
