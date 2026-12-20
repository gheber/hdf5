#include "objstore/engine.hpp"

#include <limits>

namespace objstore {

std::expected<std::uint64_t, reason_t>
checked_length(std::size_t n) noexcept
{
    if constexpr (sizeof(std::size_t) > sizeof(std::uint64_t)) {
        if (n > std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(reason_t::overflow);
    }
    return static_cast<std::uint64_t>(n);
}

std::expected<checked_range_t, reason_t>
check_range(std::uint64_t addr, std::uint64_t len, std::uint64_t eoa) noexcept
{
    if (len > std::numeric_limits<std::uint64_t>::max() - addr)
        return std::unexpected(reason_t::overflow);
    const std::uint64_t end = addr + len;
    if (end > eoa)
        return std::unexpected(reason_t::beyond_eoa);
    return checked_range_t{addr, len, end};
}

std::expected<std::uint64_t, reason_t>
max_pages_per_pack(std::uint8_t page_log2, std::uint64_t target_bytes) noexcept
{
    const auto geometry = page_geometry_t::make(page_log2);
    if (!geometry)
        return std::unexpected(reason_t::bad_config);
    const std::uint64_t slot = geometry->size() + 4; // Page plus its CRC-32C.
    if (target_bytes < k_pack_header_bytes + slot)
        return std::unexpected(reason_t::bad_config);
    const std::uint64_t by_target = (target_bytes - k_pack_header_bytes) / slot;
    const std::uint64_t by_limit  = k_max_pack_payload_bytes / geometry->size();
    return std::min(by_target, by_limit);
}

std::expected<std::uint64_t, reason_t>
pack_page_offset(const page_geometry_t &geometry, std::uint64_t ordinal) noexcept
{
    const std::uint64_t S = geometry.size();
    if (ordinal > (std::numeric_limits<std::uint64_t>::max() - k_pack_header_bytes) / S)
        return std::unexpected(reason_t::overflow);
    return k_pack_header_bytes + ordinal * S;
}

} // namespace objstore
