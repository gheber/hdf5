#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/format.hpp"
#include "objstore/hash.hpp"
#include "objstore/object_store.hpp"

namespace objstore {

struct write_object_result_t {
    sha256_t      id = {};
    std::string   id_hex;
    put_receipt_t receipt      = {}; // Verified key, size and SHA-256.
    std::uint64_t encoded_size = 0;  // From the encoder, not the backend.
};

struct node_object_t {
    node_t        node;
    std::uint64_t encoded_size; // Verified wire length. Re-encoding a legacy node can change it.
};

struct pack_object_t {
    pack_header_t          header = {};
    std::vector<std::byte> pages; // Contiguous payload without the CRC table.
};

// Per session, externally synchronized. A cold page read always checks a fresh size. A warm hit does too,
// unless the caller opts in to reuse_validation (see check_warm_pack_range).
struct pack_header_cache_t {
    // Only physical pack headers belong here. Leaf fingerprints detect contradictions
    // across node eviction but never authorize a conventional read.
    std::unordered_map<std::string, pack_header_t> by_pack_id;
    struct leaf_fingerprint_t {
        pack_header_t header;
        sha256_t      table_digest;
    };
    std::unordered_map<std::string, leaf_fingerprint_t> leaf_fingerprints;
    bool reuse_page_stat = false; // Only within one page access or one coalesced run, never across hits.
    // Per-reader LRU of raw checksum tables. A worker only needs a private copy of its own pack's table.
    // The cache holds at most max_crc_packs tables and max_crc_bytes bytes in total, and no single table
    // above max_crc_table bytes.
    static constexpr std::size_t                              max_crc_table = 4096;
    static constexpr std::size_t                              max_crc_packs = 128;
    static constexpr std::size_t                              max_crc_bytes = 64 * 1024;
    bool                                                      reuse_crc     = false;
    bool                                                      join_prefix   = false;
    std::list<std::pair<std::string, std::vector<std::byte>>> crc_tables;

    std::span<const std::byte> find_crc(std::string_view id);
    void                       save_crc(std::string_view id, std::vector<std::byte> table);
    void                       forget_pack(const std::string &id);
};

struct loaded_ref_t {
    ref_head_t  head = {};
    std::string version_token; // Opaque conditional token from get_ref.

    bool operator==(const loaded_ref_t &) const noexcept = default;
};

struct write_ref_result_t {
    cas_outcome_t outcome        = cas_outcome_t::failed_pre_cas;
    errc_t        err            = errc_t::io_error;
    ref_head_t    attempted_head = {}; // Exact head sent, including for an uncertain outcome.
    std::string   version_token;       // Populated only on success.
    std::string   message;
};

enum class base_verify_t : std::uint8_t {
    off = 0, // Check bound size and version.
    on  = 1  // Also verify the full object if a digest is recorded.
};

// Per open and source. Must not outlive the store. Only exact immutable versions are cached.
struct base_verify_state_t {
    bool                  digest_verified = false;
    std::string           key;
    std::string           version;
    std::uint64_t         size   = 0;
    sha256_t              sha256 = {};
    const object_store_t *store  = nullptr;
};

result_t<write_object_result_t> write_pack(object_store_t &store, std::uint8_t page_log2,
                                           std::span<const std::byte> contiguous_pages);
result_t<pack_object_t>         read_pack(object_store_t &store, std::string_view pack_id_hex);

inline constexpr std::size_t k_prefetch_payload_bytes = 8 * 1024 * 1024;

// A size mismatch returns false for ordinary slice validation. Errors are not fallback signals.
result_t<bool> prefetch_complete_pack(object_store_t &store, const sha256_t &pack, std::size_t page_size,
                                      std::span<std::byte> out, pack_header_cache_t &headers);

// Validate the entire slice against the pack header and object size without reading page data or CRCs.
result_t<pack_header_t> check_pack_range(object_store_t &store, std::string_view pack_id_hex,
                                         std::uint64_t byte_offset, std::size_t page_size,
                                         std::size_t          required_pages,
                                         pack_header_cache_t *hdr_cache = nullptr);

// On warm and cold reads leaf_pack must come from the verified mapping, if supplied.
// It provides geometry and CRCs independently of the physical pack cache.
// Warm reuse with that mapping or a cached physical header checks bounds locally;
// it cannot see deletion or truncation. Otherwise check a fresh size.
result_t<pack_header_t> check_warm_pack_range(object_store_t &store, std::string_view pack_id_hex,
                                              std::uint64_t byte_offset, std::size_t page_size,
                                              std::size_t required_pages, pack_header_cache_t &hdr_cache,
                                              bool reuse_validation, const leaf_pack_t *leaf_pack = nullptr);

// Verify just this page's CRC, not the whole pack's SHA-256. On failure out is unchanged.
// For an extent, require the selected page and its entire remaining suffix to fit the payload.
result_t<void> read_pack_page(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
                              std::size_t page_size, std::span<std::byte> out,
                              pack_header_cache_t *hdr_cache = nullptr, std::size_t required_pages = 1,
                              const leaf_pack_t *leaf_pack = nullptr);

// Read count consecutive pages with one fresh checked size, one range GET for the pages and at most one for
// their CRCs. Every CRC is validated before success. out must hold exactly count pages and is unspecified on
// failure, so pass a private buffer. The checked range covers max(required_pages, count) pages.
// count and required_pages must be nonzero.
result_t<void> read_pack_pages(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
                               std::size_t page_size, std::size_t count, std::span<std::byte> out,
                               pack_header_cache_t *hdr_cache = nullptr, std::size_t required_pages = 1,
                               const leaf_pack_t *leaf_pack = nullptr);

result_t<write_object_result_t> write_dense_root(object_store_t &store, std::vector<std::byte> encoded);
result_t<write_object_result_t> write_scoped_leaf(object_store_t &store, const scoped_leaf_t &leaf);
result_t<write_object_result_t> write_node(object_store_t &store, const node_t &node);
result_t<node_t>                read_node(object_store_t &store, std::string_view node_id_hex);
// Only readers with the commit geometry may interpret extent slots.
result_t<node_object_t> read_node_object(object_store_t &store, std::string_view node_id_hex,
                                         std::uint8_t page_log2);
result_t<node_t>        read_node_with_extents(object_store_t &store, std::string_view node_id_hex,
                                               std::uint8_t page_log2);

result_t<write_object_result_t> write_commit(object_store_t &store, const commit_t &commit);
result_t<commit_t>              read_commit(object_store_t &store, std::string_view commit_id_hex);

// Validated exact wire request. Restoring does not mint identities.
class frozen_ref_request_t {
  public:
    frozen_ref_request_t(const frozen_ref_request_t &)            = default;
    frozen_ref_request_t &operator=(const frozen_ref_request_t &) = default;

    static result_t<frozen_ref_request_t> restore(std::string_view branch, std::span<const std::byte> body,
                                                  const ref_condition_t             &condition,
                                                  const std::optional<loaded_ref_t> &prior);
    const std::string &
    branch() const noexcept
    {
        return branch_;
    }
    std::span<const std::byte>
    body() const noexcept
    {
        return body_;
    }
    const ref_head_t &
    head() const noexcept
    {
        return head_;
    }
    const ref_condition_t &
    condition() const noexcept
    {
        return condition_;
    }
    const std::optional<loaded_ref_t> &
    prior() const noexcept
    {
        return prior_;
    }

  private:
    frozen_ref_request_t() = default;
    std::string                               branch_;
    std::array<std::byte, k_ref_encoded_size> body_{};
    ref_head_t                                head_;
    ref_condition_t                           condition_;
    std::optional<loaded_ref_t>               prior_;
};

result_t<frozen_ref_request_t> prepare_create_ref(std::string_view branch, const sha256_t &tip);
result_t<frozen_ref_request_t> prepare_advance_ref(std::string_view branch, const loaded_ref_t &prior,
                                                   const sha256_t &tip);
// Sends once without minting identities, reading the ref or retrying. Journal gating is caller policy.
write_ref_result_t submit_ref(object_store_t &store, const frozen_ref_request_t &request);

result_t<loaded_ref_t> read_ref(object_store_t &store, std::string_view branch);
write_ref_result_t create_ref(object_store_t &store, std::string_view branch, const sha256_t &tip_commit_id);
write_ref_result_t advance_ref(object_store_t &store, std::string_view branch, const loaded_ref_t &prior,
                               const sha256_t &new_tip_commit_id);

// For a canonical base or an Onion sidecar. A verified read returns bytes from
// the stream it hashed. On failure out is unchanged.
result_t<void> read_base_range(object_store_t &store, const commit_base_binding_t &binding,
                               std::uint64_t offset, std::span<std::byte> out,
                               base_verify_t        verify       = base_verify_t::off,
                               base_verify_state_t *verify_state = nullptr);

} // namespace objstore
