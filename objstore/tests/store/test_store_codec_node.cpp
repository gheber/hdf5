#include <algorithm>
#include <cstring>

#include "objstore/format.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using bytes_t = std::vector<std::byte>;

void
put_le(bytes_t &bytes, std::size_t offset, std::uint64_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i)
        bytes[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

bytes_t
round_trip(const node_t &node, unsigned version = 1)
{
    const auto bytes = encode_node(node).value();
    const auto count =
        std::ranges::count_if(node.slots, [](const auto &slot) { return slot.kind != slot_kind_t::empty; });
    const bool sparse = count < 256;
    CHECK(bytes.size() == (sparse ? 64 + 48 * std::size_t(count) : 12320));
    CHECK(valid_node_size(bytes.size()));
    CHECK(std::memcmp(bytes.data(), "H5OSNOD1", 8) == 0);
    CHECK(bytes[8] == std::byte(version) && bytes[9] == std::byte{});
    CHECK(bytes[10] == std::byte{node.level} && bytes[11] == (sparse ? std::byte{2} : std::byte{1}));
    CHECK(bytes[14] == (sparse ? std::byte(count) : std::byte{}) && bytes[15] == std::byte{});
    for (unsigned i = 20; i < 28; ++i)
        CHECK(bytes[i] == std::byte{});
    const auto bitmap_crc = sparse ? crc32c(std::span(bytes).subspan(32, 32)) : 0;
    for (unsigned i = 0; i < 4; ++i)
        CHECK(bytes[16 + i] == static_cast<std::byte>(bitmap_crc >> (8 * i)));
    CHECK(bytes[12] == std::byte{} && bytes[13] == std::byte{1});
    const auto crc = crc32c(std::span(bytes).first(28));
    for (unsigned i = 0; i < 4; ++i)
        CHECK(bytes[28 + i] == static_cast<std::byte>(crc >> (8 * i)));
    const auto decoded =
        (node.level == 1 && version == 2 ? decode_node_with_extents(bytes, 12) : decode_node(bytes)).value();
    CHECK(decoded.level == node.level && decoded.fanout == 256);
    for (std::size_t i = 0; i < 256; ++i) {
        CHECK(decoded.slots[i].kind == node.slots[i].kind);
        CHECK(decoded.slots[i].object_id == node.slots[i].object_id);
        CHECK(decoded.slots[i].byte_offset == node.slots[i].byte_offset);
    }
    CHECK(encode_node(decoded).value() == bytes);
    return bytes;
}

bool
corrupt(std::span<const std::byte> bytes)
{
    const auto result = decode_node(bytes);
    return !result && result.error().code == errc_t::corrupt;
}

bool
reject_repaired(bytes_t bytes)
{
    put_le(bytes, 28, crc32c(std::span(bytes).first(28)), 4);
    return corrupt(bytes);
}

// Reconstruct the previous dense fixtures independently of the current writer.
bytes_t
legacy_leaf(bool mixed)
{
    bytes_t bytes(12320);
    std::memcpy(bytes.data(), "H5OSNOD1", 8);
    bytes[8]  = mixed ? std::byte{2} : std::byte{1};
    bytes[11] = std::byte{1};
    bytes[13] = std::byte{1};
    put_le(bytes, 28, crc32c(std::span(bytes).first(28)), 4);
    for (unsigned i = 0; i < (mixed ? 2u : 3u); ++i) {
        const auto off = 32 + 48 * i;
        bytes[off]     = mixed && i == 0 ? std::byte{4} : std::byte{2};
        bytes[off + 8] = mixed ? std::byte(i + 1) : std::byte{0xab};
        put_le(bytes, off + 40, mixed ? (i == 0 ? 61 : 64) : 64 + 4096 * i, 8);
    }
    return bytes;
}

void
test_counts()
{
    static_assert(valid_node_size(64) && valid_node_size(12304) && valid_node_size(12320));
    static_assert(!valid_node_size(63) && !valid_node_size(12352) && !valid_node_size(UINT64_MAX));
    node_t leaf;
    for (unsigned count = 0; count <= 256; ++count) {
        const auto bytes = round_trip(leaf);
        CHECK(!valid_node_size(bytes.size() - 1) && !valid_node_size(bytes.size() + 1));
        const auto short_read = decode_node(std::span(bytes).first(bytes.size() - 1));
        CHECK(!short_read && short_read.error().code == errc_t::short_object);
        if (count == 256) {
            CHECK(sha256_hex(bytes).value() ==
                  "891d3c51d28a4e86cf3d830e8eed68b0301fcb01ea4c96f1b8d8bbd6d1013dee");
            break;
        }
        // Insert in reverse order. Records must still be in ascending logical order.
        for (unsigned i = 0; i < 256; ++i) {
            const bool present = i >= 256 - count;
            CHECK(((std::to_integer<unsigned>(bytes[32 + i / 8]) >> (i % 8)) & 1) == present);
            if (present) {
                const auto off = 64 + 48 * (i + count - 256);
                CHECK(bytes[off + 41] == std::byte(i << 4) && bytes[off + 42] == std::byte(i >> 4));
            }
        }
        const auto i  = 255 - count;
        leaf.slots[i] = {slot_kind_t::page, sha256_t{0xab}, 64 + 4096 * i};
    }
}

void
test_leaf()
{
    node_t leaf;
    for (unsigned i = 0; i < 3; ++i)
        leaf.slots[i] = {slot_kind_t::page, sha256_t{0xab}, 64 + 4096 * i};
    const auto bytes = round_trip(leaf);
    CHECK(sha256_hex(bytes).value() == "37ee0b6b1c2346e93e743e09db4a309a26d0711daa65074efc2aaec010e9fee0");
    const auto dense = legacy_leaf(false);
    CHECK(sha256_hex(dense).value() == "d8b48e4cc545d690f2c6001aa51e9ae6e8dd23c954c34e72bc1f8de7d77d2dbc");
    CHECK(encode_node(decode_node(dense).value()).value() == bytes);
    for (auto offset : {14, 16, 19, 27, 184, 216, 12279, 12319}) {
        auto bad = dense;
        bad[offset] ^= std::byte{1};
        CHECK(reject_repaired(bad));
    }
    auto blank = dense;
    std::fill(blank.begin() + 32, blank.end(), std::byte{});
    CHECK(corrupt(blank));
    for (unsigned i = 0; i < 3; ++i) {
        const auto off = 64 + 48 * i;
        CHECK(bytes[off] == std::byte{2} && bytes[off + 8] == std::byte{0xab});
        CHECK(bytes[off + 40] == std::byte{64} && bytes[off + 41] == std::byte(i * 16));
    }
    for (const auto *record : {&bytes, &dense}) {
        for (std::size_t size = 0; size < record->size(); ++size) {
            const auto result = decode_node(std::span(*record).first(size));
            CHECK(!result && result.error().code == errc_t::short_object);
        }
    }
    auto extra = bytes;
    extra.push_back(std::byte{});
    CHECK(corrupt(extra));
    auto raw = bytes;
    raw[28] ^= std::byte{1};
    CHECK(corrupt(raw));
    CHECK(corrupt(std::span(raw).first(32))); // Header checks precede slot truncation.

    // A size valid for another count cannot override the protected header.
    extra.resize(bytes.size() + 48);
    CHECK(valid_node_size(extra.size()) && corrupt(extra));
    auto changed = bytes;
    changed[14]  = std::byte{4};
    CHECK(corrupt(changed));
    put_le(changed, 28, crc32c(std::span(changed).first(28)), 4);
    const auto short_read = decode_node(changed);
    CHECK(!short_read && short_read.error().code == errc_t::short_object);
    for (auto count : {256, 65535}) {
        auto bad = bytes;
        put_le(bad, 14, count, 2);
        CHECK(reject_repaired(bad));
    }
    changed = bytes;
    changed[32] ^= std::byte{9}; // Same population, stale bitmap CRC.
    CHECK(corrupt(changed));
    for (auto mask : {1, 8}) { // Too few or too many bits, both CRCs correct.
        auto bad = bytes;
        bad[32] ^= std::byte(mask);
        put_le(bad, 16, crc32c(std::span(bad).subspan(32, 32)), 4);
        CHECK(reject_repaired(bad));
    }
    // Magic, version, encoding, fanout, count, bitmap CRC, padding, zero page ID.
    for (auto offset : {0, 9, 11, 12, 14, 15, 16, 20, 27, 65, 71, 72}) {
        auto bad = bytes;
        bad[offset] ^= offset == 72 ? std::byte{0xab} : std::byte{1};
        CHECK(reject_repaired(bad));
    }
    for (auto kind : {1, 3, 4, 255}) {
        auto bad = bytes;
        bad[64]  = std::byte(kind);
        put_le(bad, 104, 0, 8); // Otherwise valid child on a leaf.
        CHECK(reject_repaired(bad));
    }
    for (auto offset : {32ULL, 65ULL, 64 + (1ULL << 28), 1ULL << 40}) {
        auto bad = bytes;
        put_le(bad, 104, offset, 8);
        CHECK(reject_repaired(bad));
    }
    auto empty = bytes;
    std::fill_n(empty.begin() + 64, 48, std::byte{}); // Set bit with an empty record.
    CHECK(reject_repaired(empty));
    auto interior = bytes;
    interior[10]  = std::byte{1}; // Page slots on an interior node.
    CHECK(reject_repaired(interior));
    leaf.slots.back() = {slot_kind_t::page, sha256_t{1}, 64 + (1ULL << 28) - 32};
    round_trip(leaf);
}

void
test_mixed_leaf()
{
    node_t leaf;
    leaf.slots[0]    = {slot_kind_t::external_page, sha256_t{1}, 61};
    leaf.slots[1]    = {slot_kind_t::page, sha256_t{2}, 64};
    const auto bytes = round_trip(leaf, 2);
    const auto dense = legacy_leaf(true);
    CHECK(sha256_hex(dense).value() == "e48f2d5130c3c6ec27de4d18d56f860a1db3e683d8c5cc0c946036653a5d63d0");
    CHECK(encode_node(decode_node(dense).value()).value() == bytes);
    CHECK(bytes[64] == std::byte{4} && bytes[104] == std::byte{61});
    for (auto version : {0, 1, 3}) {
        auto bad = bytes;
        bad[8]   = std::byte(version);
        CHECK(reject_repaired(bad));
    }
    for (auto i : {65, 72, 152}) { // Slot padding, zero binding, misaligned native page.
        auto bad = bytes;
        bad[i] ^= std::byte{1};
        CHECK(corrupt(bad));
    }
    node_t root;
    root.level    = 1;
    root.slots[0] = {slot_kind_t::child, sha256(bytes).value(), 0};
    auto interior = round_trip(root);
    interior[8]   = std::byte{2};
    CHECK(reject_repaired(interior));
    root.slots[0] = leaf.slots[0];
    CHECK(!encode_node(root));

    for (std::uint64_t p : std::array<std::uint64_t, 2>{39, UINT64_MAX - 31}) {
        auto bad = bytes;
        put_le(bad, 104, p, 8);
        CHECK(corrupt(bad));
        leaf.slots[0].byte_offset = p;
        CHECK(!encode_node(leaf));
    }
    leaf.slots[0].byte_offset = 40;
    leaf.slots[1]             = {slot_kind_t::external_page, sha256_t{1}, UINT64_MAX - 32};
    round_trip(leaf, 2);
    leaf.slots[0] = {};
    round_trip(leaf, 2);
    leaf.slots[1] = {slot_kind_t::page, sha256_t{3}, 64};
    auto native   = round_trip(leaf);
    native[8]     = std::byte{2};
    CHECK(reject_repaired(native)); // Replacing the last external page requires v1.
}

void
test_extents()
{
    constexpr std::uint64_t span          = 256 * 4096;
    constexpr auto          last_native   = 64 + (1ULL << 28) - span;
    constexpr auto          last_external = UINT64_MAX - span;
    node_t                  node;
    node.level    = 1;
    auto rejected = [](bytes_t bytes) {
        put_le(bytes, 28, crc32c(std::span(bytes).first(28)), 4);
        const auto result = decode_node_with_extents(bytes, 12);
        return !result && result.error().code == errc_t::corrupt;
    };
    for (auto kind : {slot_kind_t::native_extent, slot_kind_t::external_extent}) {
        const bool native = kind == slot_kind_t::native_extent;
        node.slots[0]     = {kind, sha256_t{1}, native ? 64ULL : 41ULL};
        const auto bytes  = round_trip(node, 2);
        CHECK(bytes[64] == (native ? std::byte{4} : std::byte{5}));
        CHECK(corrupt(bytes));
        CHECK(!decode_node_with_extents(bytes, 11));
        CHECK(!decode_node_with_extents(bytes, 13));
        for (auto tag : {2, 3, 6, 255}) {
            auto bad = bytes;
            bad[64]  = std::byte(tag);
            CHECK(rejected(bad));
        }
        auto bad = bytes;
        bad[8]   = std::byte{1};
        CHECK(rejected(bad));
        bad     = bytes;
        bad[10] = std::byte{2};
        CHECK(rejected(bad));
        bad     = bytes;
        bad[72] = std::byte{};
        CHECK(rejected(bad));
        for (auto level : {0, 2}) {
            auto invalid  = node;
            invalid.level = static_cast<std::uint8_t>(level);
            CHECK(!encode_node(invalid));
        }
        using offsets_t = std::array<std::uint64_t, 3>;
        for (auto offset :
             native ? offsets_t{32, 96, last_native + 4096} : offsets_t{39, last_external + 1, UINT64_MAX}) {
            bad = bytes;
            put_le(bad, 104, offset, 8);
            CHECK(rejected(bad));
            node.slots[0].byte_offset = offset;
            CHECK(!encode_node(node));
        }
    }
    node.slots[0] = {slot_kind_t::child, sha256_t{1}, 0};
    auto child    = round_trip(node);
    child[8]      = std::byte{2};
    CHECK(rejected(child));
    node.slots[1]     = {slot_kind_t::native_extent, sha256_t{2}, last_native};
    node.slots.back() = {slot_kind_t::external_extent, sha256_t{3}, last_external};
    round_trip(node, 2);
    std::fill(node.slots.begin() + 2, node.slots.end() - 1, node.slots[0]);
    const auto dense = round_trip(node, 2);
    CHECK(dense[80] == std::byte{4} && dense[12272] == std::byte{5});
    CHECK(corrupt(dense));
}

void
test_interior()
{
    node_t node;
    node.slots.back() = {slot_kind_t::child, sha256_t{1}, 0};
    for (node.level = 1; node.level <= 7; ++node.level) {
        const auto bytes = round_trip(node);
        CHECK(bytes[63] == std::byte{0x80} && bytes[64] == std::byte{1});
        for (auto offset : {10, 72, 104}) {
            auto bad    = bytes;
            bad[offset] = offset == 10 ? std::byte{8} : offset == 72 ? std::byte{} : std::byte{1};
            CHECK(reject_repaired(bad));
        }
    }
    auto invalid = [](const node_t &input) {
        const auto result = encode_node(input);
        return !result && result.error().code == errc_t::invalid_argument;
    };
    CHECK(invalid(node)); // Level 8.
    node_t empty;
    empty.slots[0].byte_offset = 1;
    CHECK(invalid(empty));
    empty.slots[0] = {slot_kind_t::empty, sha256_t{1}, 0};
    CHECK(invalid(empty));
    node.level = 0;
    CHECK(invalid(node));
    node.level  = 1;
    node.fanout = 255;
    CHECK(invalid(node));
    node.fanout            = 256;
    node.slots.back().kind = slot_kind_t::extent;
    CHECK(invalid(node));
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_counts();
        test_leaf();
        test_mixed_leaf();
        test_extents();
        test_interior();
    });
}
