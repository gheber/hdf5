#include "objstore/hash.hpp"

#include <algorithm>
#include <utility>

#include <openssl/evp.h>
#include <openssl/rand.h>

namespace objstore {
namespace {

constexpr auto crc32c_table = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < table.size(); ++i) {
        auto crc = i;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0x82F63B78u : 0u);
        table[i] = crc;
    }
    return table;
}();

// A diagnostic allocation must not turn a noexcept failure into termination.
std::unexpected<error_t>
hash_error(errc_t code, const char *message) noexcept
{
    try {
        return std::unexpected(error_t{code, message});
    }
    catch (...) {
        return std::unexpected(error_t{code, {}});
    }
}

int
hex_digit(char c) noexcept
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

template <class Bytes>
result_t<Bytes>
parse_hex(std::string_view hex) noexcept
{
    Bytes bytes{};
    if (hex.size() != 2 * bytes.size())
        return hash_error(errc_t::invalid_argument, "wrong hex length");
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const int hi = hex_digit(hex[2 * i]);
        const int lo = hex_digit(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return hash_error(errc_t::invalid_argument, "expected lowercase hex");
        bytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return bytes;
}

std::string
format_hex(std::span<const std::uint8_t> bytes)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string    hex(2 * bytes.size(), '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        hex[2 * i]     = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 0xf];
    }
    return hex;
}

} // namespace

bool
is_all_zero(std::span<const std::uint8_t> bytes) noexcept
{
    return std::ranges::all_of(bytes, [](auto byte) { return byte == 0; });
}

result_t<sha256_t>
sha256(std::span<const std::byte> data) noexcept
{
    sha256_t      digest{};
    unsigned int  size = 0;
    const EVP_MD *md   = EVP_sha256();
    if (!md || EVP_Digest(data.data(), data.size(), digest.data(), &size, md, nullptr) != 1 ||
        size != digest.size())
        return hash_error(errc_t::io_error, "OpenSSL SHA-256 failed");
    return digest;
}

result_t<std::string>
sha256_hex(std::span<const std::byte> data)
{
    auto digest = sha256(data);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    return format_hex64(*digest);
}

bool
is_lower_hex64(std::string_view text) noexcept
{
    return text.size() == 64 && std::ranges::all_of(text, [](char c) { return hex_digit(c) >= 0; });
}

result_t<sha256_t>
parse_hex64(std::string_view hex) noexcept
{
    return parse_hex<sha256_t>(hex);
}

std::string
format_hex64(const sha256_t &digest)
{
    return format_hex(digest);
}

result_t<id128_t>
parse_hex32(std::string_view hex) noexcept
{
    return parse_hex<id128_t>(hex);
}

std::string
format_hex32(const id128_t &id)
{
    return format_hex(id);
}

result_t<id128_t>
mint_id128() noexcept
{
    id128_t id{};
    do {
        if (RAND_bytes(id.data(), static_cast<int>(id.size())) != 1)
            return hash_error(errc_t::io_error, "OpenSSL RAND_bytes failed");
    } while (is_all_zero(id));
    return id;
}

std::uint32_t
crc32c(std::span<const std::byte> data) noexcept
{
    std::uint32_t crc = 0xFFFFFFFFu;
    for (auto byte : data)
        crc = crc32c_table[(crc ^ std::to_integer<unsigned>(byte)) & 0xff] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

} // namespace objstore
