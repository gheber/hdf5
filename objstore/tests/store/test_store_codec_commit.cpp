#include <algorithm>
#include <cstring>
#include <string_view>

#include "objstore/format.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using namespace std::string_view_literals;
using bytes_t = std::vector<std::byte>;

void
put32(bytes_t &bytes, std::size_t offset, std::uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

void
repair(bytes_t &bytes)
{
    put32(bytes, 172, crc32c(std::span(bytes).first(172)));
    const auto end = bytes.size() - 4;
    put32(bytes, end, crc32c(std::span(bytes).first(end)));
}

bool
fails(std::span<const std::byte> bytes, errc_t code = errc_t::corrupt)
{
    const auto result = decode_commit(bytes);
    return !result && result.error().code == code;
}

bool
reject_repaired(bytes_t bytes)
{
    repair(bytes);
    return fails(bytes);
}

bool
reject_field(bytes_t bytes, std::size_t offset, unsigned value)
{
    bytes[offset] = std::byte(value);
    return reject_repaired(bytes);
}

bool
invalid(const commit_t &commit)
{
    const auto result = encode_commit(commit);
    return !result && result.error().code == errc_t::invalid_argument;
}

commit_t
example()
{
    commit_t c;
    c.op_id      = {1};
    c.branch     = "main";
    c.eof        = 40960;
    c.base_limit = 40960;
    c.base       = commit_base_binding_t{"data/big.h5", "", 40960, std::nullopt};
    return c;
}

bytes_t
round_trip(const commit_t &c)
{
    const auto bytes = encode_commit(c).value();
    const auto d     = decode_commit(bytes).value();
    CHECK(d.op_id == c.op_id && d.parent_id == c.parent_id && d.branch == c.branch);
    CHECK(d.eof == c.eof && d.page_log2 == c.page_log2 && d.base_limit == c.base_limit);
    CHECK(d.height == c.height && d.root_node_id == c.root_node_id);
    CHECK(d.external_pack_count == 0 && d.provenance == c.provenance);
    CHECK(d.base.has_value() == c.base.has_value());
    if (c.base) {
        CHECK(d.base->key == c.base->key && d.base->version == c.base->version);
        CHECK(d.base->size == c.base->size && d.base->sha256 == c.base->sha256);
    }
    auto checked = bytes;
    repair(checked);
    CHECK(checked == bytes);
    return bytes;
}

void
test_example()
{
    const auto bytes = round_trip(example());
    CHECK(bytes.size() == 203);
    CHECK(std::memcmp(bytes.data(), "H5OSCOM1\x01\x00\x0c\x00\x02\x00\x00\x00", 16) == 0);
    for (auto offset : {64, 72, 112})
        CHECK(std::memcmp(bytes.data() + offset, "\x00\xa0\x00\x00\x00\x00\x00\x00", 8) == 0);
    CHECK(std::memcmp(bytes.data() + 156, "\x17\x00\x00\x00", 4) == 0);
    CHECK(std::memcmp(bytes.data() + 176,
                      "\x04\x00main\x0b\x00"
                      "data/big.h5\0\0\0\0",
                      23) == 0);
    for (std::size_t size = 0; size < bytes.size(); ++size)
        CHECK(fails(std::span(bytes).first(size), errc_t::short_object));
    auto extra = bytes;
    extra.push_back(std::byte{});
    CHECK(reject_repaired(extra));
    auto raw = bytes;
    raw[48] ^= std::byte{2}; // Legal op_id. Repair only the outer CRC to isolate the header CRC.
    put32(raw, 199, crc32c(std::span(raw).first(199)));
    CHECK(fails(raw));
    raw = bytes;
    raw[156] ^= std::byte{8}; // Stale header CRC must not produce short_object.
    CHECK(fails(raw));
    CHECK(fails(std::span(raw).first(176)));
    raw = bytes;
    raw[178] ^= std::byte{1}; // Still a legal branch name, but the tail CRC is stale.
    CHECK(fails(raw));

    CHECK(reject_field(bytes, 0, 0)); // Magic.
    CHECK(reject_field(bytes, 9, 1)); // Version high byte.
    CHECK(reject_field(bytes, 10, 4));
    CHECK(reject_field(bytes, 10, 17));
    CHECK(reject_field(bytes, 12, 10)); // Reserved flag.
    CHECK(reject_field(bytes, 15, 128));
    CHECK(reject_field(bytes, 171, 1));
    CHECK(reject_field(bytes, 152, 1));   // External packs are not allowed in M1.
    CHECK(reject_field(bytes, 48, 0));    // Zero op_id.
    CHECK(reject_field(bytes, 12, 3));    // Parent flag without ID.
    CHECK(reject_field(bytes, 16, 1));    // ID without flag.
    CHECK(reject_field(bytes, 11, 1));    // Nonempty map without root.
    CHECK(reject_field(bytes, 80, 1));    // Empty map with root.
    CHECK(reject_field(bytes, 65, 159));  // eof < base_limit.
    CHECK(reject_field(bytes, 113, 159)); // base_size < base_limit.
    CHECK(reject_field(bytes, 12, 6));    // Digest flag without digest.
    CHECK(reject_field(bytes, 120, 1));   // Digest without flag.
    CHECK(reject_field(bytes, 178, '.'));
    CHECK(reject_field(bytes, 184, '/'));
    CHECK(reject_field(bytes, 197, 1)); // Final payload would enter the CRC.
    auto prefix = bytes;
    prefix.erase(prefix.begin() + 198); // Leave only one byte of the last prefix.
    put32(prefix, 156, 22);
    CHECK(reject_repaired(prefix));
    CHECK(reject_field(bytes, 183, 255)); // Overlong key prefix.

    // Check fixed bounds before total size and semantic invariants after it.
    for (auto length : {8u, 9480u, 0xffffffffu}) {
        auto bad = bytes;
        put32(bad, 156, length);
        repair(bad);
        CHECK(fails(bad));
        CHECK(fails(std::span(bad).first(176)));
    }
    auto bad = bytes;
    bad[48]  = std::byte{};
    repair(bad);
    CHECK(fails(std::span(bad).first(176), errc_t::short_object));
    bad = bytes;
    bad.insert(bad.end() - 4, std::byte{});
    put32(bad, 156, 24);
    CHECK(reject_repaired(bad)); // Unconsumed byte inside an exact-size object.
}

void
test_bindings()
{
    auto c = example();
    c.base.reset();
    c.base_limit       = 0;
    c.branch           = "a";
    c.page_log2        = 5;
    const auto minimal = round_trip(c);
    CHECK(minimal.size() == 189);
    CHECK(reject_field(minimal, 72, 1));
    CHECK(reject_field(minimal, 112, 1));
    CHECK(reject_field(minimal, 12, 2)); // Bound base with empty key.
    auto bad = minimal;
    bad[12]  = std::byte{4};
    bad[120] = std::byte{1};
    CHECK(reject_repaired(bad)); // Nonzero digest but no base.
    for (auto prefix : {179, 181}) {
        bad         = minimal;
        bad[prefix] = std::byte{1};
        bad.insert(bad.begin() + prefix + 2, std::byte{'v'});
        put32(bad, 156, 10);
        CHECK(reject_repaired(bad)); // Well-framed key or version without a base.
    }
    c.parent_id    = sha256_t{2};
    c.root_node_id = {3};
    c.height       = 8;
    c.eof          = UINT64_MAX;
    c.provenance   = "試験 / Δ 🌐";
    c.branch.assign(255, 'b');
    const auto child = round_trip(c);
    CHECK(reject_field(child, 11, 9));
    c.page_log2      = 16;
    c.base           = commit_base_binding_t{"a/b", "v.1/é", UINT64_MAX, sha256_t{4}};
    c.base_limit     = UINT64_MAX;
    const auto bound = round_trip(c);
    CHECK(bound[12] == std::byte{7});
    c.base->key.assign(4096, 'k');
    c.base->version.assign(1024, 'v');
    c.provenance.assign(4096, 'p');
    const auto largest = round_trip(c);
    CHECK(largest.size() == 9659);
    auto extra = largest;
    extra.push_back(std::byte{});
    CHECK(reject_repaired(extra));
}

void
test_strings()
{
    auto c           = example();
    c.base->version  = "v";
    c.provenance     = "p";
    const auto bytes = round_trip(c);
    for (auto offset : {197, 200}) {
        CHECK(reject_field(bytes, offset, 0));
        CHECK(reject_field(bytes, offset, 0x80));
        CHECK(reject_field(bytes, offset, 0xc2));
    }
    for (auto bad : {"\0"sv, "\xc0\xaf"sv, "\xed\xa0\x80"sv, "\xf4\x90\x80\x80"sv, "\xe0\xa0x"sv}) {
        auto copy          = c;
        copy.base->version = bad;
        CHECK(invalid(copy));
        copy            = c;
        copy.provenance = bad;
        CHECK(invalid(copy));
    }
    // Keep total length in range while exceeding one string limit at a time.
    auto check_limit = [&](std::string &field, std::size_t prefix, std::size_t limit) {
        const auto original = field;
        auto       bad      = bytes;
        bad.insert(bad.begin() + prefix + 2, limit + 1 - field.size(), std::byte{'x'});
        bad[prefix]     = std::byte((limit + 1) & 255);
        bad[prefix + 1] = std::byte((limit + 1) >> 8);
        put32(bad, 156, static_cast<std::uint32_t>(bad.size() - 180));
        field.assign(limit + 1, 'x');
        const bool rejected = invalid(c) && reject_repaired(bad);
        field               = original;
        return rejected;
    };
    CHECK(check_limit(c.branch, 176, 255));
    CHECK(check_limit(c.base->key, 182, 4096));
    CHECK(check_limit(c.base->version, 195, 1024));
    CHECK(check_limit(c.provenance, 198, 4096));
}

void
test_encoder()
{
    auto c      = example();
    c.parent_id = sha256_t{};
    CHECK(invalid(c));
    c       = example();
    c.op_id = {};
    CHECK(invalid(c));
    c                     = example();
    c.external_pack_count = 1;
    CHECK(invalid(c));
    c        = example();
    c.height = 1;
    CHECK(invalid(c));
    c              = example();
    c.base->sha256 = sha256_t{};
    CHECK(invalid(c));
    c.base.reset();
    CHECK(invalid(c)); // Nonzero base_limit without a binding.
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_example();
        test_bindings();
        test_strings();
        test_encoder();
    });
}
