#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <variant>

#include "objstore/engine.hpp"

namespace objstore {

enum class onion_rejection_t { malformed, unsupported, locked, inconsistent };
enum class onion_structure_t { header, history, pointer, record, entry, import };

struct onion_location_t {
    onion_structure_t            structure;
    std::uint64_t                offset; // Absolute sidecar byte offset; zero for non-wire failures.
    std::optional<std::uint64_t> slot  = {};
    std::optional<std::uint64_t> entry = {};
};

struct onion_import_error_t {
    onion_location_t                                         where;
    std::variant<onion_rejection_t, error_t, engine_error_t> cause;
};

// An empty version asserts an immutable, retained key. Supplying a base also
// attests that it is the matching closed canonical file, not an Onion marker.
struct onion_import_spec_t {
    commit_base_binding_t                sidecar;
    std::optional<commit_base_binding_t> base;
    std::uint64_t public_revision = 0; // Zero selects the canonical file, never latest.
    std::string   branch;              // Commit label only. No ref is read or written.
    base_verify_t verify     = base_verify_t::off;
    map_policy_t  map_policy = map_policy_t::fixed; // Only hybrid may promote adjacent sidecar pages.
};

// Borrows both arguments. Use fork_branch separately to publish a ref to the result.
std::expected<sha256_t, onion_import_error_t> import_onion(object_store_t            &store,
                                                           const onion_import_spec_t &spec);

} // namespace objstore
