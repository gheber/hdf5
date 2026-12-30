#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "objstore/error.hpp"
#include "objstore/format.hpp"
#include "objstore/hash.hpp"
#include "objstore/object_store.hpp"
#include "objstore/publication_journal.hpp"
#include "objstore/publication_recovery.hpp"
#include "objstore/store_io.hpp"

// M2 storage engine interface (docs/storage-engine.md sections 2, 3, 5 and 6).
namespace objstore {

enum class reason_t : std::uint8_t {
    none,
    overflow,
    beyond_eoa,
    bad_state,
    read_only,
    bad_config,
    sticky_error,
    eoa_ne_eof,
    upload_failed,
    conflict,
    ref_pre_cas,
    cas_lost,
    cas_unknown,
    journal_failed,    // The intent was proven absent. Nothing was sent.
    journal_uncertain, // The intent may exist. Nothing was sent. Recover from the journal.
    exception          // An exception crossed the sender. Outcome unknown.
};

std::string_view to_string(reason_t reason) noexcept;

struct engine_error_t {
    errc_t      code   = errc_t::ok;
    reason_t    reason = reason_t::none;
    std::string message;
};

template <class T> using eresult_t = std::expected<T, engine_error_t>;

enum class map_policy_t : std::uint8_t { fixed, hybrid, scoped, scoped_adaptive };

constexpr bool
is_scoped(map_policy_t policy) noexcept
{
    return policy == map_policy_t::scoped || policy == map_policy_t::scoped_adaptive;
}

// Thread-safe second level for pinned readers of one immutable store. The store must
// outlive the cache, and the cache must outlive all sessions using it. Zero disables it.
// Hits check existence and size, not the digest again: same-size mutation is not supported.
class node_cache_t {
  public:
    node_cache_t(object_store_t &store, std::size_t max_nodes);
    ~node_cache_t();
    node_cache_t(const node_cache_t &)            = delete;
    node_cache_t &operator=(const node_cache_t &) = delete;

  private:
    friend class session_t;
    friend class radix_t;
    struct impl_t;
    object_store_t         &store_;
    std::unique_ptr<impl_t> impl_;
};

// Experimental. How a warm page-cache hit treats the pack it came from.
// strict: every hit stats the pack (existence and exact size) before returning cached bytes.
// reuse: a verified warm hit skips that stat and checks only the cached header and slice bounds locally.
//   Deleted, truncated or enlarged packs are then NOT noticed for pages already cached, and same-size
//   overwrites are never noticed in either mode. Cold fills are always checked in full.
enum class page_validation_t : std::uint8_t { strict, reuse };

// Which verified pages a full reader cache keeps. No mode reads anything speculatively.
// normal: direct-mapped by logical page modulo capacity, a later page replaces its slot.
// prefix: keyed by logical page, capacity holds the lowest pages read on demand. A page above all cached
//   pages is not admitted into a full cache, and a lower page evicts the highest. A hot prefix survives
//   scans.
// adaptive: keyed by logical page. Every demanded page is admitted. A full cache evicts the unused prefetched
//   page with the highest logical page first, and the least recently used page once none remains. A
//   validated demand hit makes a page most recently used and no longer an unused prefetch.
// probe: adaptive eviction, with larger runs for explicit prefetch only. The VFD decides when to grow.
enum class page_locality_t : std::uint8_t { normal, prefix, adaptive, probe };

struct engine_config_t {
    std::uint64_t pack_target_bytes = k_default_pack_target;
    base_verify_t base_verify       = base_verify_t::off;
    std::size_t   node_cache_max    = 1024;                // Private decoded nodes; zero disables this level.
    map_policy_t  map_policy        = map_policy_t::fixed; // Scoped policies require native 4 KiB pages.
    // Verified native pages per reader, direct-mapped by logical page modulo capacity.
    // Zero disables caching. Writers ignore this setting.
    std::size_t page_cache_max = 0;
    // Only meaningful with page_cache_max != 0. Writers ignore it.
    page_validation_t page_validation = page_validation_t::strict;
    page_locality_t   page_locality   = page_locality_t::normal;
    // When nonzero, a reader opens with page_cache_max = page_cache_bytes / page size (retained payload
    // never exceeds this budget, a page larger than the budget disables caching). Overrides page_cache_max.
    std::size_t page_cache_bytes = 0;
    // Concurrent cold runs in distinct packs for cached direct S3 readers only (clamped to 1..4).
    std::size_t pack_read_concurrency = 1;
    // Borrowed by readers only, independent of node_cache_max. Writers and exports ignore it.
    // The cache must belong to the same store and stay alive from open through reader destruction.
    // After cache destruction, clear this pointer in each config copy before reusing it for a reader.
    node_cache_t *shared_node_cache = nullptr;
    // Opt-in for direct S3 probe readers: protect hot prefix hits and extend nearby cold reads by a per-pack
    // window of 4 pages that doubles on use up to 16 and halves on waste.
    bool hot_readahead = false;
    // Experiment A: bounded radix observations, private to this session.
    bool index_stats = false;
};

struct index_stats_t {
    using levels_t = std::array<std::uint64_t, k_max_tree_height>;
    // Level zero is the leaf. A private miss may still hit the shared decoded cache.
    levels_t lookups{}, misses{}, shared_hits{}, shared_bytes{};
    levels_t store_reads{}, store_bytes{}, rebuild_reads{}, rebuild_bytes{};
    levels_t cache_nodes{}, cache_bytes{}, rewritten_nodes{}, serialized_bytes{};
    std::array<std::uint64_t, k_max_tree_height + 1> fetch_depth{};
    static constexpr std::size_t                     region_limit     = 65536;
    std::uint64_t                                    distinct_regions = 0, extent_regions = 0;
    bool                                             regions_truncated = false;
    std::array<std::uint64_t, k_node_fanout_m1 + 1>  mapped_pages{};
};

enum class session_state_t : std::uint8_t { open, refused, published, lost, unknown, aborted, detached };
// journal_uncertain: the local journal could not prove that the intent is present or absent and no
// conditional write was sent. The operation stays unresolved; it is never an abort.
enum class publish_status_t : std::uint8_t { published, lost, unknown, refused, journal_uncertain };

struct publish_result_t {
    publish_status_t        status    = publish_status_t::refused;
    sha256_t                commit_id = {};
    ref_head_t              head      = {};
    engine_error_t          error;
    id128_t                 op            = {}; // Journal operation id; zero when nothing was prepared.
    std::optional<sha256_t> intent_digest = {}; // Only after unknown delivery.
};

struct genesis_spec_t {
    std::string                          branch;
    std::uint8_t                         page_log2 = 12;
    std::optional<commit_base_binding_t> base;
    std::string                          provenance;
};

using sink_t = std::function<result_t<void>(std::span<const std::byte>)>;

// Every publishing call persists the exact prepared request in the caller's locked journal, then
// sends it once. There is no unjournaled path. The journal is borrowed and must outlive the call
// (and, for open_branch_write, the session). Serialize all calls that share one journal.
publish_result_t create_genesis(object_store_t &store, local_journal_t &journal, const genesis_spec_t &spec);
publish_result_t fork_branch(object_store_t &store, local_journal_t &journal, const sha256_t &commit,
                             std::string_view new_branch);
eresult_t<void>  export_commit(object_store_t &store, const sha256_t &commit, const engine_config_t &config,
                               const sink_t &sink);

using positional_sink_t = std::function<result_t<void>(std::uint64_t offset, std::span<const std::byte>)>;

// Same bytes as export_commit, delivered as (offset, bytes) pieces. With width > 1 the image is cut into
// fixed segments (segment_bytes rounded up to the page size; 0 selects 8 MiB), and `width` threads each
// open a private reader and call the sink concurrently, in any order, each byte range exactly once.
// The sink must be thread-safe. The store must tolerate concurrent immutable reads (s3_store_t does).
// On the first error no further segment starts, every thread is joined and that error is returned;
// the bytes already delivered are then incomplete. Width 1, a one-segment image, or an S3 store under a
// thread-local HTTP test sink run serially on the calling thread, in offset order.
eresult_t<void> export_commit_parallel(object_store_t &store, const sha256_t &commit,
                                       const engine_config_t &config, std::size_t width,
                                       const positional_sink_t &sink, std::uint64_t segment_bytes = 0);

// All mutable state lives in session_impl_t, defined privately in src/engine/.
struct session_impl_t;

class session_t {
    session_t();

  public:
    session_t(const session_t &)            = delete;
    session_t &operator=(const session_t &) = delete;
    ~session_t();

    using opened_t = eresult_t<std::unique_ptr<session_t>>;
    static opened_t open_commit(object_store_t &store, const sha256_t &commit, const engine_config_t &config);
    static opened_t open_branch_read(object_store_t &store, std::string_view branch,
                                     const engine_config_t &config);
    static opened_t open_branch_write(object_store_t &store, local_journal_t &journal,
                                      std::string_view branch, const engine_config_t &config);

    eresult_t<void>  set_eoa(std::uint64_t eoa);
    eresult_t<void>  read(std::uint64_t addr, std::span<std::byte> out);
    eresult_t<void>  write(std::uint64_t addr, std::span<const std::byte> in);
    eresult_t<void>  truncate();
    eresult_t<void>  flush();
    publish_result_t publish();
    eresult_t<void>  abort();
    eresult_t<void>  detach();
    // Live recovery of an unknown delivery. Only after publish() returned `unknown` with an intent
    // digest, never after detach, in flight or after an uncertain installation: bad_state, no I/O.
    // Both calls load the journal record once, require the installed checksum, and use that same
    // load. Neither retires the record or sends anything but the one frozen request.
    // reconcile never writes. A proven `ok` or `lost` resolves the session to published or lost;
    // `unknown` leaves it unresolved with its original diagnostics. walk_limit must be nonzero.
    eresult_t<recovery_result_t> reconcile(std::size_t walk_limit);
    // Calling this is the caller's explicit authorization for at most one identical submission,
    // and only if a fresh read shows the original condition still holds. A 412 is `unknown`.
    eresult_t<recovery_result_t> retry_exact();

    session_state_t               state() const noexcept;
    std::optional<engine_error_t> sticky_error() const;
    std::uint64_t                 eoa() const noexcept;
    std::uint64_t                 eof() const noexcept;
    std::uint64_t                 base_limit() const noexcept;
    std::uint64_t                 page_size() const noexcept;
    const sha256_t               &pinned_commit() const noexcept;

    struct stats_t {
        std::size_t   dirty;
        std::size_t   staged;
        std::uint64_t mask_from;
        std::size_t   packs_uploaded;
    };
    stats_t stats() const;

    // Native pages in successfully processed cache runs, even if a later run fails.
    // Prefetch fills are separate from demand hits and misses.
    struct read_stats_t {
        std::uint64_t page_hits = 0, page_misses = 0;
        std::uint64_t admissions    = 0; // Verified pages stored in the cache.
        std::uint64_t evictions     = 0; // Cached pages replaced or displaced by an admission.
        std::uint64_t rejections    = 0; // Verified pages not retained (cache full, or cut by the run clip).
        std::uint64_t invalidations = 0; // Cached pages dropped because a read or check of their pack failed.
        std::uint64_t prefetch_pages = 0, prefetch_admitted = 0;
        std::uint64_t prefetch_used   = 0; // Prefetched pages later served to a demand read at least once.
        std::uint64_t prefetch_unused = 0; // Gauge: prefetch_admitted minus prefetch_used, not monotone.
        // Warm pack check attempts, including failures. Cold fills check size inside the read.
        std::uint64_t warm_check_reused = 0; // Answered locally from the cached header, no store call.
        std::uint64_t warm_check_fresh  = 0; // Asked the store for the pack size.
        // Warm and cold runs of two or more pages and their total pages, including prefetch.
        std::uint64_t coalesced_runs = 0, coalesced_pages = 0;
    };
    read_stats_t read_stats() const noexcept;
    // Borrowed until the next session operation. Null unless enabled at open.
    const index_stats_t *index_stats() const noexcept;
    // Marks pages admitted while set as prefetched. Not thread safe, like every session call.
    void set_prefetching(bool on) noexcept;

  private:
    std::unique_ptr<session_impl_t> impl_;
};

// ---------------------------------------------------------------------------
// Checked address helpers (section 3). Pure functions: no I/O, no state.
// ---------------------------------------------------------------------------

// A page size with 5 <= log2 <= 16 (M1 limits). Cannot be constructed invalid, so the shifts below
// never reach 64.
class page_geometry_t {
  public:
    static constexpr std::optional<page_geometry_t>
    make(std::uint8_t page_log2) noexcept
    {
        if (page_log2 < k_min_page_log2 || page_log2 > k_max_page_log2)
            return std::nullopt;
        return page_geometry_t(page_log2);
    }

    constexpr std::uint8_t
    log2() const noexcept
    {
        return log2_;
    }
    constexpr std::uint64_t
    size() const noexcept
    {
        return 1ULL << log2_;
    }
    constexpr std::uint64_t
    page_of(std::uint64_t x) const noexcept
    {
        return x >> log2_;
    }
    constexpr std::uint64_t
    offset_of(std::uint64_t x) const noexcept
    {
        return x & (size() - 1);
    }
    // ceil(E / S) without forming E + S - 1.
    constexpr std::uint64_t
    ceil_page(std::uint64_t e) const noexcept
    {
        return (e >> log2_) + ((e & (size() - 1)) != 0);
    }
    // Exclusive bound of the page index domain, 2^(64-L).
    constexpr std::uint64_t
    page_limit() const noexcept
    {
        return 1ULL << (64 - log2_);
    }
    // Bytes of one split piece starting at `offset_in_page` with `remaining` bytes left.
    constexpr std::uint64_t
    piece_len(std::uint64_t offset_in_page, std::uint64_t remaining) const noexcept
    {
        return offset_in_page < size() ? std::min(size() - offset_in_page, remaining) : 0;
    }
    // First byte of page p, or nullopt when p is outside the index domain.
    constexpr std::optional<std::uint64_t>
    page_start(std::uint64_t p) const noexcept
    {
        if (p >= page_limit())
            return std::nullopt;
        return p << log2_;
    }

  private:
    explicit constexpr page_geometry_t(std::uint8_t l) noexcept : log2_(l)
    {
    }
    std::uint8_t log2_;
};

struct checked_range_t {
    std::uint64_t addr = 0;
    std::uint64_t len  = 0;
    std::uint64_t end  = 0; // addr + len, never wrapped.
};

// Length conversion: `overflow` when a size cannot be represented in 64 bits.
std::expected<std::uint64_t, reason_t> checked_length(std::size_t n) noexcept;

// Order matters: `overflow` is decided before `a + n` is formed, then `beyond_eoa`. A zero-length
// range at addr <= eoa is valid; at addr > eoa it is beyond_eoa.
std::expected<checked_range_t, reason_t> check_range(std::uint64_t addr, std::uint64_t len,
                                                     std::uint64_t eoa) noexcept;

// Pages per pack object for a target size: min(floor((T-64)/(S+4)), 2^(28-L)).
// `bad_config` when L is outside 5..16 or T < 64 + S + 4.
std::expected<std::uint64_t, reason_t> max_pages_per_pack(std::uint8_t  page_log2,
                                                          std::uint64_t target_bytes) noexcept;

// Byte offset of zero-based page ordinal k inside a pack: 64 + k * S. `overflow` on wrap.
std::expected<std::uint64_t, reason_t> pack_page_offset(const page_geometry_t &geometry,
                                                        std::uint64_t          ordinal) noexcept;

} // namespace objstore
