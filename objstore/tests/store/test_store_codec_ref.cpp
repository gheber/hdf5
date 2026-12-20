#include <algorithm>
#include <cstring>

#include "objstore/format.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using record_t = std::array<std::byte, 80>;

bool
corrupt(std::span<const std::byte> bytes)
{
    const auto result = decode_ref(bytes);
    return !result && result.error().code == errc_t::corrupt;
}

bool
reject_repaired(record_t bytes)
{
    const auto crc = crc32c(std::span(bytes).first(76));
    for (unsigned i = 0; i < 4; ++i)
        bytes[76 + i] = static_cast<std::byte>(crc >> (8 * i));
    return corrupt(bytes);
}

void
test_ref()
{
    const ref_head_t head{
        parse_hex64("9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08").value(),
        parse_hex32("0123456789abcdef0123456789abcdef").value(),
        parse_hex32("fedcba9876543210fedcba9876543210").value()};
    const auto bytes = encode_ref(head).value();
    CHECK(bytes.size() == 80);
    CHECK(std::memcmp(bytes.data(), "H5OSREF1\x01\x00\x00\x00", 12) == 0);
    CHECK(std::memcmp(bytes.data() + 12, head.tip_commit_id.data(), 32) == 0);
    CHECK(std::memcmp(bytes.data() + 44, head.generation.data(), 16) == 0);
    CHECK(std::memcmp(bytes.data() + 60, head.incarnation.data(), 16) == 0);
    CHECK(crc32c(std::span(bytes).first(76)) == 0xe4a3f4eeu);
    CHECK(std::memcmp(bytes.data() + 76, "\xee\xf4\xa3\xe4", 4) == 0);
    CHECK(decode_ref(bytes) == head);

    for (std::size_t size = 0; size < 80; ++size) {
        const auto result = decode_ref(std::span(bytes).first(size));
        CHECK(!result && result.error().code == errc_t::short_object);
    }
    std::vector<std::byte> extra(bytes.begin(), bytes.end());
    extra.push_back(std::byte{});
    CHECK(corrupt(extra));
    auto raw = bytes;
    raw[12] ^= std::byte{1};
    CHECK(corrupt(raw));
    for (auto offset : {0, 9, 10, 11}) {
        auto bad = bytes;
        bad[offset] ^= std::byte{1};
        CHECK(reject_repaired(bad));
    }
    for (auto offset : {44, 60}) {
        auto bad = bytes;
        std::fill_n(bad.begin() + offset, 16, std::byte{});
        CHECK(reject_repaired(bad));
        auto invalid                                              = head;
        (offset == 44 ? invalid.generation : invalid.incarnation) = {};
        const auto result                                         = encode_ref(invalid);
        CHECK(!result && result.error().code == errc_t::invalid_argument);
    }
}

} // namespace

int
main()
{
    return objstore_test::run_test_main(test_ref);
}
