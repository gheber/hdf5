#include "node_bundle.hpp"

#include <algorithm>
#include <string_view>

#include <zlib.h>

namespace objstore {
namespace {
using bytes_t = std::span<const std::byte>;

// Magic/version, little-endian compressed length, one zlib stream, zero fill to 4 bytes.
// The stream holds u16-length-prefixed M1 nodes: root, then one exact compact leaf per
// occupied slot in slot order. Repeated pack tables compress together. No external IDs
// are followed: child IDs authenticate records, not separately staged objects.
constexpr std::string_view magic        = "OSBNDL01";
constexpr auto             header_bytes = magic.size() + 2;
constexpr auto             max_raw      = (1 + k_bundle_leaves) * (2 + k_max_node_bytes);
static_assert(k_max_node_bytes <= UINT16_MAX);

std::size_t
aligned_size(std::size_t compressed)
{
    return (header_bytes + compressed + 3) / 4 * 4;
}

std::size_t
length(bytes_t bytes)
{
    return std::to_integer<unsigned>(bytes[0]) | (std::to_integer<unsigned>(bytes[1]) << 8);
}

bytes_t
take_record(bytes_t &bytes)
{
    if (bytes.size() < 2)
        return {};
    const auto n = length(bytes);
    if (!valid_node_size(n) || n > bytes.size() - 2)
        return {};
    const auto record = bytes.subspan(2, n);
    bytes             = bytes.subspan(2 + n);
    return record;
}

std::unexpected<error_t>
corrupt(const char *message)
{
    return std::unexpected(error_t{errc_t::corrupt, message});
}
} // namespace

result_t<node_bundle_t>
decode_bundle(bytes_t bytes)
{
    if (!valid_node_size(bytes.size()) || bytes.size() < header_bytes ||
        !std::ranges::equal(bytes.first(magic.size()), std::as_bytes(std::span(magic))))
        return corrupt("invalid node bundle header");
    const auto compressed = length(bytes.subspan(magic.size()));
    if (!compressed || aligned_size(compressed) != bytes.size() ||
        std::ranges::any_of(bytes.subspan(header_bytes + compressed),
                            [](auto b) { return b != std::byte{}; }))
        return corrupt("invalid node bundle length or padding");

    std::vector<std::byte> raw(max_raw);
    uLongf                 size     = raw.size();
    uLong                  consumed = compressed;
    if (uncompress2(reinterpret_cast<Bytef *>(raw.data()), &size,
                    reinterpret_cast<const Bytef *>(bytes.data() + header_bytes), &consumed) != Z_OK ||
        consumed != compressed)
        return corrupt("invalid or oversized node bundle stream");
    auto records = bytes_t(raw).first(size);
    auto root    = decode_node(take_record(records));
    if (!root || root->level != 1)
        return corrupt("invalid bundle root");

    node_bundle_t bundle;
    bundle.encoded_size = bytes.size();
    std::map<sha256_t, sha256_t> tables;
    for (unsigned i = 0; i < root->slots.size(); ++i) {
        const auto &slot = root->slots[i];
        if (slot.kind == slot_kind_t::empty)
            continue;
        if (slot.kind != slot_kind_t::child || i >= k_bundle_leaves)
            return corrupt("unsupported bundle root slot");
        const auto wire   = take_record(records);
        auto       digest = sha256(wire);
        if (wire.empty() || !digest || *digest != slot.object_id)
            return corrupt("missing or mismatched bundle leaf");
        auto leaf = decode_node_with_extents(wire, k_extent_page_log2);
        if (!leaf || leaf->level != 0 || leaf->packs.empty())
            return corrupt("expected compact native bundle leaf");
        for (const auto &pack : leaf->packs) {
            auto [it, inserted] = tables.emplace(pack.id, pack.table_digest);
            if (!inserted && it->second != pack.table_digest)
                return corrupt("conflicting bundle pack tables");
        }
        bundle.leaves.emplace(i, bundled_leaf_t{std::move(*leaf), {wire.begin(), wire.end()}});
    }
    if (bundle.leaves.empty() || !records.empty())
        return corrupt("empty bundle or trailing records");
    return bundle;
}

result_t<std::vector<std::byte>>
encode_bundle(const node_bundle_t &bundle)
{
    node_t root;
    root.level = 1;
    for (const auto &[index, leaf] : bundle.leaves) {
        if (index >= k_bundle_leaves || !valid_node_size(leaf.wire.size()))
            return std::unexpected(error_t{errc_t::invalid_argument, "invalid bundle leaf"});
        auto digest = sha256(leaf.wire);
        if (!digest)
            return std::unexpected(std::move(digest.error()));
        root.slots[index] = {slot_kind_t::child, *digest, 0};
    }
    auto encoded = encode_node(root);
    if (!encoded)
        return std::unexpected(std::move(encoded.error()));
    std::vector<std::byte> raw;
    auto                   append = [&](bytes_t wire) {
        raw.push_back(static_cast<std::byte>(wire.size() & 255));
        raw.push_back(static_cast<std::byte>(wire.size() >> 8));
        raw.insert(raw.end(), wire.begin(), wire.end());
    };
    append(*encoded);
    for (const auto &[index, leaf] : bundle.leaves)
        append(leaf.wire);

    std::vector<std::byte> bytes(k_max_node_bytes);
    std::ranges::copy(std::as_bytes(std::span(magic)), bytes.begin());
    uLongf n = bytes.size() - header_bytes;
    if (compress2(reinterpret_cast<Bytef *>(bytes.data() + header_bytes), &n,
                  reinterpret_cast<const Bytef *>(raw.data()), raw.size(), Z_DEFAULT_COMPRESSION) != Z_OK)
        return std::unexpected(error_t{errc_t::unsupported, "cannot fit bundle in one node"});
    bytes[magic.size()]     = static_cast<std::byte>(n & 255);
    bytes[magic.size() + 1] = static_cast<std::byte>(n >> 8);
    bytes.resize(aligned_size(n));
    // Check the complete candidate, including cross-leaf table agreement, before PUT.
    if (auto checked = decode_bundle(bytes); !checked)
        return std::unexpected(std::move(checked.error()));
    return bytes;
}

} // namespace objstore
