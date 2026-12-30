#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/hash.hpp"

namespace objstore {

inline constexpr std::uint16_t k_format_version_v1 = 1;
inline constexpr std::uint16_t k_format_version_v2 = 2;
inline constexpr std::uint8_t  k_min_page_log2     = 5;
inline constexpr std::uint8_t  k_max_page_log2     = 16;
inline constexpr std::uint8_t  k_max_tree_height   = 8;
// 52 page-index bits at 4 KiB: seven levels already cover them, the top one only partially.
inline constexpr std::uint8_t  k_max_scoped_height   = 7;
inline constexpr std::uint16_t k_node_fanout_m1      = 256;
inline constexpr std::uint8_t  k_extent_page_log2    = 12;
inline constexpr std::uint64_t k_extent_bytes        = std::uint64_t{k_node_fanout_m1} << k_extent_page_log2;
inline constexpr std::uint64_t k_default_pack_target = 16ULL << 20;
inline constexpr std::uint64_t k_max_pack_payload_bytes = 256ULL << 20;

inline constexpr std::size_t k_pack_header_bytes = 64;
inline constexpr std::size_t k_node_header_bytes = 32;
inline constexpr std::size_t k_node_slot_bytes   = 48;
inline constexpr std::size_t k_node_bitmap_bytes = k_node_fanout_m1 / 8;
inline constexpr std::size_t k_node_total_bytes_m1 =
    k_node_header_bytes + k_node_fanout_m1 * k_node_slot_bytes;
inline constexpr std::size_t k_commit_header_bytes = 176;
inline constexpr std::size_t k_commit_crc_bytes    = 4;
inline constexpr std::size_t k_ref_encoded_size    = 80;

inline constexpr std::uint32_t k_min_commit_var_bytes    = 9;    // Four lengths and a one-byte branch.
inline constexpr std::uint32_t k_max_commit_var_bytes    = 9479; // 8 + 255 + 4096 + 1024 + 4096
inline constexpr std::uint32_t k_min_commit_var_bytes_v2 = k_min_commit_var_bytes + 49;
inline constexpr std::uint32_t k_max_commit_var_bytes_v2 = k_max_commit_var_bytes + 48 + 4096 + 1024;

// Whole-object read ceilings, including checksums.
inline constexpr std::size_t k_max_pack_bytes = 301'989'952; // 64 + 8,388,608 * (32 + 4)
inline constexpr std::size_t k_max_node_bytes = k_node_total_bytes_m1;
inline constexpr std::size_t k_max_commit_bytes =
    k_commit_header_bytes + k_max_commit_var_bytes_v2 + k_commit_crc_bytes;
inline constexpr std::size_t k_max_ref_bytes = k_ref_encoded_size;

// Size filter only. Compact leaves have a dictionary and a nonempty mapping tail.
constexpr bool
valid_node_size(std::uint64_t size) noexcept
{
    constexpr auto prefix = k_node_header_bytes + k_node_bitmap_bytes;
    return size == k_node_header_bytes + k_node_slot_bytes || size == 84 || // Small scoped roots.
           (size >= k_node_header_bytes + 4 + 40 + 4 + 8 && size <= k_max_node_bytes && size % 4 == 0) ||
           (size >= prefix && size < k_node_total_bytes_m1 && (size - prefix) % k_node_slot_bytes == 0);
}

struct pack_header_t {
    std::uint8_t  page_log2  = 12;
    std::uint32_t page_count = 0;
};

enum class slot_kind_t : std::uint8_t {
    empty           = 0,
    child           = 1, // Interior nodes only.
    page            = 2, // Leaves only.
    extent          = 3, // Reserved.
    external_page   = 4, // Leaves only, bound to an Onion v1 sidecar.
    external_extent = 5, // Level 1 only, pinned by the Onion binding ID.
    native_extent   = 6  // In memory only: level 1 reuses wire tag 4.
};

struct node_slot_t {
    slot_kind_t   kind        = slot_kind_t::empty;
    sha256_t      object_id   = {}; // Child node, native pack or external binding ID.
    std::uint64_t byte_offset = 0;  // Absolute offset in the pack or sidecar.
};

struct leaf_pack_t {
    sha256_t               id;
    pack_header_t          header;
    std::vector<std::byte> crcs;
    sha256_t               table_digest;
};

struct node_t {
    std::uint8_t                              level  = 0;
    std::uint16_t                             fanout = k_node_fanout_m1;
    std::array<node_slot_t, k_node_fanout_m1> slots  = {};
    // Only live entries are serialized, in first-slot order.
    std::vector<leaf_pack_t> packs;
};

inline constexpr std::uint32_t k_commit_has_parent      = 1u << 0;
inline constexpr std::uint32_t k_commit_has_base        = 1u << 1;
inline constexpr std::uint32_t k_commit_has_base_digest = 1u << 2;

struct commit_base_binding_t {
    std::string             key;
    std::string             version; // Empty for an immutable unversioned key.
    std::uint64_t           size = 0;
    std::optional<sha256_t> sha256;
};

struct commit_t {
    std::optional<sha256_t>              parent_id;
    id128_t                              op_id = {};
    std::string                          branch;
    std::uint8_t                         page_log2  = 12;
    std::uint64_t                        eof        = 0;
    std::uint64_t                        base_limit = 0;
    std::optional<commit_base_binding_t> base;
    std::uint32_t                        external_pack_count = 0;  // Must equal onion_v1.has_value().
    sha256_t                             root_node_id        = {}; // All zero iff height == 0.
    std::uint8_t                         height              = 0;
    std::string                          provenance;
    std::optional<commit_base_binding_t> onion_v1;
    bool                                 scoped     = false; // Versions 3 and 4 use a separate encoder.
    bool                                 dense_root = false; // Version 4: one scoped root, no directories.
};

struct ref_head_t {
    sha256_t tip_commit_id = {};
    id128_t  generation    = {};
    id128_t  incarnation   = {};

    bool operator==(const ref_head_t &) const noexcept = default;
};

// Separate from node_t: legacy walkers cannot discard the verification source.
struct scoped_mapping_t {
    sha256_t      id;
    std::uint32_t pages, ordinal, crc;

    bool operator==(const scoped_mapping_t &) const noexcept = default;
};
// A dense root needs at least one dictionary entry and one run.
inline constexpr std::size_t k_max_dense_pages = (k_max_node_bytes - k_node_header_bytes - 36 - 8) / 4;
using dense_root_t = std::vector<scoped_mapping_t>;
// nullopt means the mapping needs a tree (size limit or identical physical aliases).
result_t<std::optional<std::vector<std::byte>>> encode_dense_root(std::span<const scoped_mapping_t> pages);
result_t<dense_root_t> decode_dense_root(std::span<const std::byte> bytes, const sha256_t &expected_id,
                                         std::uint64_t expected_pages);
using scoped_leaf_t = std::array<std::optional<scoped_mapping_t>, k_node_fanout_m1>;
result_t<std::vector<std::byte>> encode_scoped_leaf(const scoped_leaf_t &leaf);
result_t<std::vector<std::byte>> encode_scoped_commit(const commit_t &commit);
// When supplied, verify the object ID after checking the header and length, before decoding mappings.
result_t<scoped_leaf_t> decode_scoped_leaf(std::span<const std::byte> bytes,
                                           const sha256_t            *expected_id = nullptr) noexcept;

// Pure byte codecs. Invalid encoder inputs return invalid_argument. Decoders
// distinguish truncated records (short_object) from malformed ones (corrupt).
result_t<std::vector<std::byte>> encode_pack(std::uint8_t               page_log2,
                                             std::span<const std::byte> contiguous_pages);
// Only the first 64 bytes are inspected, not the payload or checksum table.
result_t<pack_header_t> decode_pack_header(std::span<const std::byte> hdr64) noexcept;

// Scoped staging also needs tables too large for a conventional compact leaf.
result_t<std::optional<leaf_pack_t>> leaf_pack_from_encoded(const sha256_t            &id,
                                                            std::span<const std::byte> encoded,
                                                            bool scoped = false);
result_t<std::vector<std::byte>>     encode_node(const node_t &node);
// Legacy walkers must not mistake extents for child nodes.
result_t<node_t> decode_node(std::span<const std::byte> bytes) noexcept;
// Pass the commit geometry. The reader must still verify object bounds and bindings.
result_t<node_t> decode_node_with_extents(std::span<const std::byte> bytes, std::uint8_t page_log2) noexcept;

// SHA-256 of the canonical descriptor, not the sidecar payload.
result_t<sha256_t> onion_binding_id(const commit_base_binding_t &binding);

result_t<std::vector<std::byte>> encode_commit(const commit_t &commit);
result_t<commit_t>               decode_commit(std::span<const std::byte> bytes) noexcept;

result_t<std::array<std::byte, k_ref_encoded_size>> encode_ref(const ref_head_t &head) noexcept;
result_t<ref_head_t>                                decode_ref(std::span<const std::byte> bytes) noexcept;

} // namespace objstore
