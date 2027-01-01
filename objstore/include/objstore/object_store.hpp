#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "objstore/error.hpp"
#include "objstore/hash.hpp"

namespace objstore {

enum class immutable_kind_t : std::uint8_t { pack = 0, node = 1, commit = 2 };

std::string_view kind_prefix(immutable_kind_t kind) noexcept;

struct external_ref_t {
    std::string key;     // Required store-relative key outside the lineage.
    std::string version; // Optional exact store version; empty on unversioned disk.
    // Freshly checked total for backends that validate it on the range response.
    std::optional<std::uint64_t> checked_size = {};
};

struct object_meta_t {
    std::uint64_t size = 0;
    std::string   version;
};

struct put_receipt_t {
    std::string   key;     // e.g. packs/<hex64>
    std::string   version; // Empty for unversioned immutable keys.
    std::uint64_t size    = 0;
    sha256_t      sha256  = {}; // Computed by the backend for receipt verification.
    bool          created = false;
};

struct ref_object_t {
    std::vector<std::byte> body;
    std::string            version_token; // Opaque; compare by equality only.
};

struct if_none_match_star_t {};

struct if_match_t {
    std::string expected_token; // Non-empty token from a prior get_ref or put_ref.
};

using ref_condition_t = std::variant<if_none_match_star_t, if_match_t>;

struct put_ref_result_t {
    cas_outcome_t outcome = cas_outcome_t::failed_pre_cas;
    errc_t        err     = errc_t::io_error;
    std::string   version_token; // Populated only on success.
    std::string   message;
};

struct store_capabilities_t {
    bool writable_refs              = false;
    bool non_reusable_tokens        = false;
    bool supports_external_versions = false;
};

// Exactly 64 lowercase ASCII hexadecimal digits.
result_t<void> validate_object_id(std::string_view id) noexcept;
// One to 255 ASCII characters from [A-Za-z0-9._-], excluding a leading dot.
result_t<void> validate_branch_name(std::string_view branch) noexcept;
// One to 4096 UTF-8 bytes, slash-separated nonempty segments other than . and ..,
// with neither NUL nor backslash.
result_t<void> validate_external_key(std::string_view key) noexcept;

struct journal_binding_t;
struct journal_intent_t;

class object_store_t {
  public:
    // Independently provisioned stores can veto recovery against their retained evidence.
    virtual bool
    accepts_recovery(const journal_binding_t &, const journal_intent_t &)
    {
        return true;
    }

    virtual ~object_store_t() = default;

    // True only when stat_immutable, get_immutable and put_immutable are safe to call from two
    // threads at once on this object and a sibling pair of node uploads may be verified together.
    virtual bool
    concurrent_sibling_heads() const noexcept
    {
        return false;
    }

    // True only when get_checked_pack_range rejects any reply whose reported object total differs
    // from checked_size, so a caller may skip the pack stat before a nonempty checked GET.
    virtual bool
    checks_pack_size_on_get() const noexcept
    {
        return false;
    }

    // Permit scoped writers to fetch one unused interior page to save a range request.
    virtual bool
    allows_scoped_writer_gap() const noexcept
    {
        return false;
    }

    virtual store_capabilities_t capabilities() const noexcept = 0;

    // Create if absent. Identical bytes succeed with created == false; different
    // bytes return conflict without modifying the object.
    virtual result_t<put_receipt_t> put_immutable(immutable_kind_t kind, std::string_view id,
                                                  std::span<const std::byte> data) = 0;

    // A successful create includes a full byte and digest readback of the unversioned object.
    // Only the caller performing the PUT can use this guarantee, never a saved receipt.
    virtual bool
    full_creation_readback() const noexcept
    {
        return false;
    }

    // Report the raw size without applying the class limit, or not_found.
    virtual result_t<object_meta_t> stat_immutable(immutable_kind_t kind, std::string_view id) = 0;

    // Reject sizes above min(max_size, class_max(kind)) as corrupt before allocation
    // or payload I/O. Absence is not_found; truncation during the read is short_object.
    virtual result_t<std::vector<std::byte>> get_immutable(immutable_kind_t kind, std::string_view id,
                                                           std::uint64_t max_size) = 0;

    // Exact range. Malformed IDs and offset + out.size() overflow are invalid_argument;
    // missing objects are not_found and ranges beyond the object are short_object.
    virtual result_t<void> get_immutable_range(immutable_kind_t kind, std::string_view id,
                                               std::uint64_t offset, std::span<std::byte> out) = 0;

    // Only reuse the fresh pack stat if the response confirms the total.
    virtual result_t<void>
    get_checked_pack_range(std::string_view id, std::uint64_t /*checked_size*/, std::uint64_t offset,
                           std::span<std::byte> out)
    {
        return get_immutable_range(immutable_kind_t::pack, id, offset, out);
    }

    // External objects support metadata and exact range reads only.
    virtual result_t<object_meta_t> stat_external(const external_ref_t &ext)     = 0;
    virtual result_t<void>          get_external_range(const external_ref_t &ext, std::uint64_t offset,
                                                       std::span<std::byte> out) = 0;

    // Read body and token atomically. Missing refs are not_found; stored bodies
    // above 80 bytes are corrupt for both get_ref and put_ref.
    virtual result_t<ref_object_t> get_ref(std::string_view branch) = 0;

    // Conditional create or replace, never retried automatically. Reject malformed
    // branches, bodies outside 1..80 bytes and empty expected tokens before staging
    // with failed_pre_cas/invalid_argument; stored oversize is failed_pre_cas/corrupt.
    virtual put_ref_result_t put_ref(std::string_view branch, std::span<const std::byte> body,
                                     const ref_condition_t &cond) = 0;
};

} // namespace objstore
