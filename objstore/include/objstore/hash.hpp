#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "objstore/error.hpp"

namespace objstore {

using sha256_t = std::array<std::uint8_t, 32>;
using id128_t  = std::array<std::uint8_t, 16>;

bool is_all_zero(std::span<const std::uint8_t> bytes) noexcept;

// Both forms return io_error on OpenSSL EVP failure.
result_t<sha256_t>    sha256(std::span<const std::byte> data) noexcept;
result_t<std::string> sha256_hex(std::span<const std::byte> data);

// Only the canonical, fixed-width lowercase representation is accepted.
bool               is_lower_hex64(std::string_view text) noexcept;
result_t<sha256_t> parse_hex64(std::string_view hex) noexcept;
std::string        format_hex64(const sha256_t &digest);
result_t<id128_t>  parse_hex32(std::string_view hex) noexcept;
std::string        format_hex32(const id128_t &id);

// Retry the reserved all-zero value, but never retry a RAND_bytes failure.
result_t<id128_t> mint_id128() noexcept;

// Castagnoli, reflected polynomial 0x82F63B78, initial and final XOR 0xFFFFFFFF.
std::uint32_t crc32c(std::span<const std::byte> data) noexcept;

} // namespace objstore
