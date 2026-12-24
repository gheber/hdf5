#pragma once

#include <map>
#include <set>
#include <utility>
#include <vector>

#include "publication.hpp"
#include "radix.hpp"

namespace objstore {

inline engine_error_t
argument_error(reason_t reason)
{
    return {errc_t::invalid_argument, reason, std::string(to_string(reason))};
}

inline engine_error_t
store_error(error_t error)
{
    return {error.code, reason_t::none, std::move(error.message)};
}

struct session_impl_t {
    using bytes_t = std::vector<std::byte>;
    using pages_t = std::map<std::uint64_t, bytes_t>;
    using slots_t = std::map<std::uint64_t, node_slot_t>;

    session_impl_t(object_store_t &store, const engine_config_t &config, const sha256_t &id, commit_t commit,
                   page_geometry_t geometry, std::optional<radix_binding_t> binding);

    object_store_t       &store;
    const engine_config_t config;
    const sha256_t        pin;
    const commit_t        snapshot;
    const page_geometry_t geometry;
    radix_t               radix;
    pack_header_cache_t   headers;
    base_verify_state_t   base_verification, sidecar_verification;

    // Only writers have a conditional token. The target branch need not be snapshot.branch.
    std::optional<loaded_ref_t>   prior;
    local_journal_t              *journal = nullptr; // Borrowed; set for writers only.
    id128_t                       pending_op{};
    std::optional<sha256_t>       intent_digest;
    bool                          recovering = false; // Serializes detach, reconcile and retry.
    std::string                   branch;
    std::size_t                   pack_capacity = 0;
    session_state_t               state         = session_state_t::open;
    std::optional<engine_error_t> sticky;
    std::uint64_t                 eoa            = 0, eof, base_limit, mask_from;
    std::size_t                   packs_uploaded = 0;

    // Disjoint ordered maps: flush visits only dirty pages, rebuild only staged slots.
    pages_t         dirty;
    slots_t         staged;
    staged_ledger_t ledger; // Independent of slot replacement and suffix trims.

    // Direct-mapped by logical page, tagged by physical slice after extent resolution.
    // Store, pin and page size are constant for this session. Allocate slots on demand.
    struct cached_page_t {
        sha256_t      pack;
        std::uint64_t byte_offset;
        bytes_t       bytes;
    };
    std::map<std::uint64_t, cached_page_t> clean;
    // normal: logical page modulo capacity. prefix: the logical page itself.
    std::uint64_t
    cache_key(std::uint64_t page) const
    {
        return config.page_locality == page_locality_t::prefix ? page : page % config.page_cache_max;
    }
    // Never exceeds page_cache_max entries. Prefix keeps the lowest keys: a key above every cached key is
    // dropped from a full cache, a lower one evicts the highest.
    void
    admit_page(std::uint64_t key, cached_page_t entry)
    {
        if (config.page_locality == page_locality_t::normal || clean.contains(key) ||
            clean.size() < config.page_cache_max) {
            clean.insert_or_assign(key, std::move(entry));
            return;
        }
        const auto highest = std::prev(clean.end());
        if (key >= highest->first)
            return;
        clean.erase(highest);
        clean.emplace(key, std::move(entry));
    }

    // A failed read can implicate aliases and siblings even after the logical page is gone.
    std::set<sha256_t> suspect_packs;

    radix_root_t
    root() const
    {
        return {snapshot.root_node_id, snapshot.height};
    }
    eresult_t<void>            inspectable() const;
    eresult_t<void>            writable() const;
    eresult_t<checked_range_t> range(std::uint64_t addr, std::size_t size) const;
    eresult_t<void>            fail(engine_error_t error);

    // A non-null located supplies the already looked-up radix result (empty means unmapped).
    using located_t = std::optional<node_slot_t>;
    eresult_t<bool> copy_mapped(std::uint64_t addr, std::span<std::byte> out,
                                const located_t *located = nullptr);
    eresult_t<void> resolve(std::uint64_t addr, std::span<std::byte> out, const located_t *located = nullptr);
    // Cached readers only. Fills out from addr, coalescing adjacent native pages inside this one read.
    eresult_t<void> read_cached(std::uint64_t addr, std::span<std::byte> out);
    eresult_t<void> prepare_boundary(std::uint64_t end, pages_t &pending);
    eresult_t<void> stage_packs();
    void            install(pages_t &pending);
};

} // namespace objstore
