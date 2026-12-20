#include <algorithm>
#include <cstring>
#include <memory>

#include "objstore/format.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using bytes_t = std::vector<std::byte>;

void
put32(bytes_t &bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

void
check32(const bytes_t &bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        CHECK(bytes[offset + i] == static_cast<std::byte>(value >> (8 * i)));
}

bytes_t
round_trip(std::uint8_t log2)
{
    const auto stride = std::size_t{1} << log2;
    bytes_t    pages(3 * stride);
    for (unsigned i = 0; i < 3; ++i)
        std::fill_n(pages.begin() + i * stride, stride, std::byte(i + 1));
    const auto bytes = encode_pack(log2, pages).value();
    CHECK(bytes.size() == 64 + pages.size() + 12);
    CHECK(std::memcmp(bytes.data(), "H5OSPAK1\x01\x00", 10) == 0);
    CHECK(bytes[10] == std::byte{log2} && bytes[11] == std::byte{});
    check32(bytes, 12, 3);
    check32(bytes, 60, crc32c(std::span(bytes).first(60)));
    const auto header = decode_pack_header(std::span(bytes).first(64)).value();
    CHECK(header.page_log2 == log2 && header.page_count == 3);
    CHECK(std::ranges::equal(pages, std::span(bytes).subspan(64, pages.size())));
    for (unsigned i = 0; i < 3; ++i)
        check32(bytes, 64 + pages.size() + 4 * i, crc32c(std::span(pages).subspan(i * stride, stride)));
    return bytes;
}

void
test_headers()
{
    round_trip(5);
    round_trip(16);
    auto header = round_trip(12);
    CHECK(header.size() == 12364);
    CHECK(header[64] == std::byte{1} && header[4160] == std::byte{2} && header[8256] == std::byte{3});
    header.resize(64);
    for (std::size_t size = 0; size < 64; ++size) {
        const auto result = decode_pack_header(std::span(header).first(size));
        CHECK(!result && result.error().code == errc_t::short_object);
    }
    auto corrupt = [](const bytes_t &bytes) {
        const auto result = decode_pack_header(bytes);
        return !result && result.error().code == errc_t::corrupt;
    };
    auto raw = header;
    raw[12] ^= std::byte{1}; // Count 2 is legal; only the stale CRC can catch this.
    CHECK(corrupt(raw));
    auto repair = [](bytes_t &bytes) { put32(bytes, 60, crc32c(std::span(bytes).first(60))); };
    for (auto offset : {0, 9, 11, 16, 59}) {
        auto bad = header;
        bad[offset] ^= std::byte{1};
        repair(bad);
        CHECK(corrupt(bad));
    }
    for (auto log2 : {4, 17, 255}) {
        auto bad = header;
        bad[10]  = std::byte(log2);
        repair(bad);
        CHECK(corrupt(bad));
    }
    for (auto log2 : {5, 12, 16}) {
        auto copy        = header;
        copy[10]         = std::byte(log2);
        const auto limit = 1u << (28 - log2);
        put32(copy, 12, limit);
        repair(copy);
        CHECK(decode_pack_header(copy).value().page_count == limit);
        for (auto count : {0u, limit + 1}) {
            put32(copy, 12, count);
            repair(copy);
            CHECK(corrupt(copy));
        }
    }
}

void
test_inputs()
{
    auto invalid = [](std::uint8_t log2, std::span<const std::byte> pages) {
        const auto result = encode_pack(log2, pages);
        return !result && result.error().code == errc_t::invalid_argument;
    };
    CHECK(invalid(5, {}));
    CHECK(invalid(5, bytes_t(33)));
    CHECK(invalid(4, bytes_t(32)));
    CHECK(invalid(17, bytes_t(1 << 17)));
    // A real, aligned span without initializing 256 MiB that must never be read.
    constexpr std::size_t size      = (256u << 20) + 32;
    const auto            oversized = std::make_unique_for_overwrite<std::byte[]>(size);
    CHECK(invalid(5, {oversized.get(), size}));
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_headers();
        test_inputs();
    });
}
