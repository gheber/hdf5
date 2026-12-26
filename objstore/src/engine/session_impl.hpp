#pragma once

#include <list>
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
        bool          unused_prefetch = false;
        bool          protected_hit   = false;
        // Adaptive only: position in lru or hot while the page is not an unused prefetch.
        std::list<std::uint64_t>::iterator recency{};
    };
    using clean_t = std::map<std::uint64_t, cached_page_t>;
    clean_t clean;
    // Adaptive only. Every cached key is in exactly one list or the unused prefetch set.
    // A protected segment for prefix hits leaves at least a quarter of the slots for scans.
    std::list<std::uint64_t> lru, hot;
    std::set<std::uint64_t>  unused;
    bool
    adaptive() const noexcept
    {
        return config.page_locality == page_locality_t::adaptive ||
               config.page_locality == page_locality_t::probe;
    }
    clean_t::iterator
    erase_clean(clean_t::iterator it)
    {
        if (adaptive()) {
            if (it->second.unused_prefetch)
                unused.erase(it->first);
            else
                (it->second.protected_hit ? hot : lru).erase(it->second.recency);
        }
        return clean.erase(it);
    }
    void
    clear_clean()
    {
        clean.clear();
        lru.clear();
        hot.clear();
        unused.clear();
    }

    session_t::read_stats_t counters;
    bool                    prefetching = false;
    void
    drop_pack(const sha256_t &pack)
    {
        for (auto it = clean.begin(); it != clean.end();) {
            if (it->second.pack == pack) {
                it = erase_clean(it);
                ++counters.invalidations;
            }
            else
                ++it;
        }
    }
    void
    count_pages(bool warm, std::uint64_t n)
    {
        if (!prefetching)
            (warm ? counters.page_hits : counters.page_misses) += n;
        else if (!warm)
            counters.prefetch_pages += n;
    }
    void
    count_warm_check(bool reused)
    {
        ++(reused ? counters.warm_check_reused : counters.warm_check_fresh);
    }
    void
    count_run(std::uint64_t pages)
    {
        if (pages > 1) {
            ++counters.coalesced_runs;
            counters.coalesced_pages += pages;
        }
    }
    // Called after a demand hit passed validation. A prefetched page counts as used, once. Adaptive also
    // makes the page most recently used.
    void
    touch_page(std::uint64_t page)
    {
        if (prefetching)
            return;
        const auto it = clean.find(cache_key(page));
        if (it == clean.end())
            return;
        if (it->second.unused_prefetch) {
            if (adaptive()) {
                lru.push_front(it->first);
                unused.erase(it->first);
                it->second.recency = lru.begin();
            }
            it->second.unused_prefetch = false;
            ++counters.prefetch_used;
        }
        else if (adaptive()) {
            auto &queue = it->second.protected_hit ? hot : lru;
            queue.splice(queue.begin(), queue, it->second.recency);
        }
        if (config.hot_readahead && !it->second.protected_hit && page < config.page_cache_max &&
            page < k_prefetch_payload_bytes / geometry.size()) {
            hot.splice(hot.begin(), lru, it->second.recency);
            it->second.protected_hit = true;
            if (hot.size() > config.page_cache_max / 4 * 3) {
                clean.find(hot.back())->second.protected_hit = false;
                lru.splice(lru.begin(), hot, std::prev(hot.end()));
            }
        }
    }
    // Whether the next warm check is answered from the cached header. Mirrors check_warm_pack_range.
    bool
    warm_check_is_local(const std::string &pack_id) const
    {
        return config.page_validation == page_validation_t::reuse && headers.by_pack_id.contains(pack_id);
    }
    // normal: logical page modulo capacity. prefix and adaptive: the logical page itself.
    std::uint64_t
    cache_key(std::uint64_t page) const
    {
        return config.page_locality == page_locality_t::normal ? page % config.page_cache_max : page;
    }
    // Always admits. A replaced entry, or the victim of a full cache, counts as one eviction. The victim is
    // the unused prefetched page with the highest key, else the least recently used unprotected page.
    void
    admit_adaptive(std::uint64_t key, cached_page_t entry, bool speculative)
    {
        entry.unused_prefetch = speculative;
        if (const auto existing = clean.find(key); existing != clean.end()) {
            erase_clean(existing);
            ++counters.evictions;
        }
        else if (clean.size() >= config.page_cache_max) {
            erase_clean(clean.find(!unused.empty() ? *std::prev(unused.end()) : lru.back()));
            ++counters.evictions;
        }
        const auto it = clean.emplace(key, std::move(entry)).first;
        try {
            if (speculative)
                unused.insert(key);
            else {
                lru.push_front(key);
                it->second.recency = lru.begin();
            }
        }
        catch (...) {
            clean.erase(it);
            throw;
        }
        ++counters.admissions;
        counters.prefetch_admitted += speculative;
    }
    // Never exceeds page_cache_max entries. Prefix keeps the lowest keys: a key above every cached key is
    // dropped from a full cache, a lower one evicts the highest.
    void
    admit_page(std::uint64_t key, cached_page_t entry)
    {
        if (adaptive())
            return admit_adaptive(key, std::move(entry), prefetching);
        entry.unused_prefetch = prefetching;
        const auto existing   = clean.find(key);
        if (config.page_locality == page_locality_t::normal || existing != clean.end() ||
            clean.size() < config.page_cache_max) {
            if (existing != clean.end())
                ++counters.evictions;
            ++counters.admissions;
            counters.prefetch_admitted += prefetching;
            clean.insert_or_assign(key, std::move(entry));
            return;
        }
        const auto highest = std::prev(clean.end());
        if (key >= highest->first) {
            ++counters.rejections;
            return;
        }
        ++counters.evictions;
        ++counters.admissions;
        counters.prefetch_admitted += prefetching;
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
