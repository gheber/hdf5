#pragma once

#include <algorithm>
#include <list>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "../store/head_trace.hpp"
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

// Window policy for hot read-ahead: how many extra pages follow a repeated cold pack access. A pack
// starts at k_start pages. The first page consumed from each round doubles the window up to k_cap. A round
// that is mostly wasted halves it, down to k_floor. A jump of more than two pages forgets the pattern.
// State is keyed by physical pack and bounded. Every input is an offset inside the pack, so the policy
// needs no clock and no random source. It only decides how much to ask for; every page it asks for is
// still proven and CRC checked by read_cached.
struct spec_tuner_t {
    static constexpr std::size_t k_start = 4, k_cap = 16, k_floor = 1, k_max_packs = 64;
    struct state_t {
        std::size_t   window = k_start;
        bool          seen = false, grown = false;
        std::uint64_t last_off = 0, frontier = 0, spec_lo = 0, spec_hi = 0, tick = 0;
        std::size_t   issued = 0, consumed = 0;
    };
    std::map<sha256_t, state_t> packs;
    std::uint64_t               clock = 0;

    std::size_t
    window(const sha256_t &pack) const
    {
        const auto it = packs.find(pack);
        return it == packs.end() ? k_start : it->second.window;
    }
    // A demand access of [off, off+len) in pack.
    void
    access(const sha256_t &pack, std::uint64_t off, std::uint64_t len, std::uint64_t psize)
    {
        auto &s = at(pack);
        if (s.seen && (off + 2 * psize < s.last_off || off > s.frontier + 2 * psize))
            s = state_t{.tick = s.tick};
        if (!s.seen) {
            s.seen     = true;
            s.frontier = off + len;
        }
        else
            s.frontier = std::max(s.frontier, off + len);
        s.last_off = off;
    }
    // n speculative pages were admitted at off. The previous round is judged now.
    void
    issued(const sha256_t &pack, std::uint64_t off, std::size_t n, std::uint64_t psize)
    {
        auto &s = at(pack);
        if (s.issued && s.consumed * 2 < s.issued)
            s.window = std::max(k_floor, s.window / 2);
        s.spec_lo  = off;
        s.spec_hi  = off + n * psize;
        s.issued   = n;
        s.consumed = 0;
        s.grown    = false;
        s.frontier = std::max(s.frontier, s.spec_hi);
    }
    void
    consumed(const sha256_t &pack, std::uint64_t off)
    {
        const auto it = packs.find(pack);
        if (it == packs.end())
            return;
        auto &s = it->second;
        if (off < s.spec_lo || off >= s.spec_hi)
            return;
        ++s.consumed;
        if (!s.grown) {
            s.grown  = true;
            s.window = std::min(k_cap, s.window * 2);
        }
    }
    // An unused speculative page left the cache. The round is judged wasted once.
    void
    wasted(const sha256_t &pack, std::uint64_t off)
    {
        const auto it = packs.find(pack);
        if (it == packs.end())
            return;
        auto &s = it->second;
        if (off < s.spec_lo || off >= s.spec_hi || !s.issued)
            return;
        if (s.consumed * 2 < s.issued)
            s.window = std::max(k_floor, s.window / 2);
        s.issued = 0;
    }

  private:
    state_t &
    at(const sha256_t &pack)
    {
        auto it = packs.find(pack);
        if (it == packs.end()) {
            if (packs.size() >= k_max_packs)
                packs.erase(std::ranges::min_element(packs, {}, [](const auto &e) { return e.second.tick; }));
            it = packs.emplace(pack, state_t{}).first;
        }
        it->second.tick = ++clock;
        return it->second;
    }
};

struct session_impl_t {
    using bytes_t = std::vector<std::byte>;
    using pages_t = std::map<std::uint64_t, bytes_t>;
    using slots_t = std::map<std::uint64_t, radix_slot_t>;

    session_impl_t(object_store_t &store, const engine_config_t &config, const sha256_t &id, commit_t commit,
                   page_geometry_t geometry, std::optional<radix_binding_t> binding);

    object_store_t       &store;
    const engine_config_t config;
    const sha256_t        pin;
    const commit_t        snapshot;
    const page_geometry_t geometry;
    const std::size_t     scoped_capacity;
    radix_t               radix;
    pack_header_cache_t   headers;
    head_trace::ids_t     trace; // Always present so the layout never depends on OBJSTORE_HEAD_TRACE.
    base_verify_state_t   base_verification, sidecar_verification;

    // Claims survive leaf replacement. Never use them to fill a physical pack cache.
    scoped_claims_t scoped_claims;
    // The pin and EOF are fixed. A digest alone would not identify the logical prefix checked on load.
    struct cached_leaf_t {
        scoped_leaf_t                      leaf;
        std::size_t                        encoded_size;
        std::list<std::uint64_t>::iterator recency{};
    };
    std::map<std::uint64_t, cached_leaf_t>     scoped_leaves;
    std::list<std::uint64_t>                   scoped_lru;
    std::uint64_t                              scoped_bytes = 0;
    eresult_t<std::optional<scoped_mapping_t>> locate_scoped(std::uint64_t page);
    // Clear a bridged writer page instead of consulting a checksum claim for it.
    result_t<void> read_scoped_run(const sha256_t &pack, const std::string &id, std::uint64_t offset,
                                   std::span<std::byte>       payload,
                                   std::optional<std::size_t> gap = std::nullopt);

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
    pages_t dirty;
    slots_t staged;
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    // Experimental: the verified parent bytes of a dirty page whose first edit resolved a full
    // visible native page of the pinned tree. Keys are a subset of dirty's keys. Flush drops a dirty
    // page that equals its original, so the page keeps its parent mapping. Costs one page per entry.
    pages_t originals;
#endif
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
    spec_tuner_t tuner;
    clean_t::iterator
    erase_clean(clean_t::iterator it)
    {
        if (adaptive()) {
            if (it->second.unused_prefetch) {
                if (config.hot_readahead)
                    tuner.wasted(it->second.pack, it->second.byte_offset);
                unused.erase(it->first);
            }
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
            if (config.hot_readahead)
                tuner.consumed(it->second.pack, it->second.byte_offset);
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
    // A replaced entry, or the victim of a full cache, counts as one eviction. The victim is the unused
    // prefetched page with the highest key outside [keep_lo, keep_hi) (the speculative run being admitted, so
    // a run cannot evict its own earlier pages), else the least recently used unprotected page. Returns false
    // and counts a rejection, admitting nothing, when no victim exists.
    bool
    admit_adaptive(std::uint64_t key, cached_page_t entry, bool speculative, std::uint64_t keep_lo = 0,
                   std::uint64_t keep_hi = 0)
    {
        entry.unused_prefetch = speculative;
        if (const auto existing = clean.find(key); existing != clean.end()) {
            erase_clean(existing);
            ++counters.evictions;
        }
        else if (clean.size() >= config.page_cache_max) {
            auto victim = unused.rbegin();
            while (victim != unused.rend() && *victim >= keep_lo && *victim < keep_hi)
                ++victim;
            if (victim != unused.rend())
                erase_clean(clean.find(*victim));
            else if (!lru.empty())
                erase_clean(clean.find(lru.back()));
            else {
                ++counters.rejections;
                return false;
            }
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
        return true;
    }
    // Never exceeds page_cache_max entries. Prefix keeps the lowest keys: a key above every cached key is
    // dropped from a full cache, a lower one evicts the highest.
    void
    admit_page(std::uint64_t key, cached_page_t entry)
    {
        if (adaptive()) {
            admit_adaptive(key, std::move(entry), prefetching);
            return;
        }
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
        return {snapshot.root_node_id, snapshot.height, snapshot.dense_root};
    }
    eresult_t<void>            inspectable() const;
    eresult_t<void>            writable() const;
    eresult_t<checked_range_t> range(std::uint64_t addr, std::size_t size) const;
    eresult_t<void>            fail(engine_error_t error);

    // A non-null located supplies the already looked-up radix result (empty means unmapped).
    using located_t = std::optional<radix_slot_t>;
    eresult_t<located_t> locate_page(std::uint64_t page);
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    // Experimental: a non-null `native` is set true only when the bytes came from an inherited,
    // verified native page or native extent slot of the pinned tree (never dirty, staged, masked,
    // external or base bytes).
    eresult_t<bool> copy_mapped(std::uint64_t addr, std::span<std::byte> out,
                                const located_t *located = nullptr, bool *native = nullptr);
    eresult_t<void> resolve(std::uint64_t addr, std::span<std::byte> out, const located_t *located = nullptr,
                            bool *native = nullptr);
#else
    eresult_t<bool> copy_mapped(std::uint64_t addr, std::span<std::byte> out,
                                const located_t *located = nullptr);
    eresult_t<void> resolve(std::uint64_t addr, std::span<std::byte> out, const located_t *located = nullptr);
#endif
    // Pinned readers, including scoped snapshots even when page caching is disabled.
    eresult_t<void> read_cached(std::uint64_t addr, std::span<std::byte> out);
    eresult_t<void> prepare_boundary(std::uint64_t end, pages_t &pending);
    eresult_t<void> stage_packs();
    void            install(pages_t &pending);
};

} // namespace objstore
