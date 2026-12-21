#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "objstore/onion.hpp"

namespace objstore {

struct onion_entry_t {
    std::uint64_t logical_address;
    std::uint64_t physical_offset;
};

struct onion_record_t {
    std::uint64_t              revision_num;
    std::uint64_t              parent_revision_num;
    std::uint64_t              logical_eof;
    std::vector<onion_entry_t> entries;
};

struct onion_snapshot_t {
    std::uint32_t                 flags;
    std::uint32_t                 page_size;
    std::uint64_t                 origin_eof;
    std::uint64_t                 history_addr;
    std::uint64_t                 history_size;
    std::uint64_t                 revision_count;
    std::optional<onion_record_t> selected; // Absent for the canonical file (public revision zero).
};

// Borrow the reader synchronously. Its success value is the actual number of bytes transferred.
using onion_reader_t = std::function<result_t<std::size_t>(std::uint64_t, std::span<std::byte>)>;

std::expected<onion_snapshot_t, onion_import_error_t>
parse_onion(std::uint64_t size, const onion_reader_t &read_exact, std::uint64_t public_revision);

} // namespace objstore
