#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

#ifdef OBJSTORE_WITH_S3
#include <array>
#include <functional>
#include <future>

#include "objstore/s3_store.hpp"
#include "../store/s3_transport.hpp"
#endif
#ifdef OBJSTORE_LIVE_S3_SLOTS
#include "../store/s3_slot_store.hpp"
#endif
#include "../store/node_bundle.hpp"
#include "../store/pack_read_policy.hpp"
#include "../store/scoped_gap.hpp"
#include "session_impl.hpp"
#include "stage_observer.hpp"

namespace objstore {
namespace {

std::size_t
scoped_leaf_capacity(const commit_t &snapshot, std::size_t budget)
{
    if (!snapshot.scoped || snapshot.dense_root || !budget)
        return 0;
    // Keep one leaf even if the path does not fit. For deeper trees reserve room for other
    // directory paths too, so alternating between subtrees need not reload every ancestor.
    const std::size_t path      = snapshot.height - 1;
    const auto        interiors = path > 1 ? std::max(path, budget / 4) : path;
    return budget - std::min(interiors, budget - 1);
}

} // namespace

session_impl_t::session_impl_t(object_store_t &store, const engine_config_t &config, const sha256_t &id,
                               commit_t commit, page_geometry_t geometry,
                               std::optional<radix_binding_t> binding)
    : store(store), config(config), pin(id), snapshot(std::move(commit)), geometry(geometry),
      scoped_capacity(scoped_leaf_capacity(snapshot, config.node_cache_max)),
      radix(store, geometry, config.node_cache_max - scoped_capacity, binding, config.index_stats),
      eof(snapshot.eof), base_limit(snapshot.base_limit), mask_from(geometry.ceil_page(eof))
{
    OBJSTORE_HT_SESSION(*this, format_hex64(pin), snapshot.scoped);
}

session_t::session_t()  = default;
session_t::~session_t() = default;

session_t::opened_t
session_t::open_commit(object_store_t &store, const sha256_t &id, const engine_config_t &config)
{
    if (config.hot_readahead && config.page_locality != page_locality_t::probe)
        return std::unexpected(argument_error(reason_t::bad_config));
    if (config.hot_readahead) {
        // Ranges must be checked against the object size on every GET; only direct S3 does that.
#ifdef OBJSTORE_WITH_S3
        const auto *s3 = dynamic_cast<const s3_store_t *>(&store);
        if (!s3 || !pack_read_policy::checks_direct_s3_pack_size(*s3))
            return std::unexpected(argument_error(reason_t::bad_config));
#else
        return std::unexpected(argument_error(reason_t::bad_config));
#endif
    }
    if (config.shared_node_cache && &config.shared_node_cache->store_ != &store)
        return std::unexpected(argument_error(reason_t::bad_config));
    auto commit = read_commit(store, format_hex64(id));
    if (!commit)
        return std::unexpected(store_error(std::move(commit.error())));
    const auto geometry = page_geometry_t::make(commit->page_log2);
    if (!geometry)
        return std::unexpected(engine_error_t{errc_t::corrupt, reason_t::none, "invalid page geometry"});
    std::optional<radix_binding_t> binding;
    if (const auto &sidecar = commit->onion_v1) {
        // The v2 codec already requires paired digests when a base is present.
        if (config.base_verify != base_verify_t::off &&
            (config.base_verify != base_verify_t::on || !sidecar->sha256))
            return std::unexpected(argument_error(reason_t::bad_config));
        auto binding_id = onion_binding_id(*sidecar);
        if (!binding_id)
            return std::unexpected(store_error(std::move(binding_id.error())));
        binding = radix_binding_t{*binding_id, sidecar->size};
    }
    auto effective = config;
    if (config.page_cache_bytes)
        effective.page_cache_max = config.page_cache_bytes / geometry->size();
    auto session = std::unique_ptr<session_t>(new session_t);
    session->impl_ =
        std::make_unique<session_impl_t>(store, effective, id, std::move(*commit), *geometry, binding);
    return session;
}

session_t::opened_t
session_t::open_branch_read(object_store_t &store, std::string_view branch, const engine_config_t &config)
{
    if (config.shared_node_cache && &config.shared_node_cache->store_ != &store)
        return std::unexpected(argument_error(reason_t::bad_config));
    auto ref = read_ref(store, branch);
    if (!ref)
        return std::unexpected(store_error(std::move(ref.error())));
    return open_commit(store, ref->head.tip_commit_id, config);
}

session_t::opened_t
session_t::open_branch_write(object_store_t &store, local_journal_t &journal, std::string_view branch,
                             const engine_config_t &config)
{
    const auto caps = store.capabilities();
    if (!caps.writable_refs || !caps.non_reusable_tokens)
        return std::unexpected(
            engine_error_t{errc_t::unsupported, reason_t::ref_pre_cas, "unsafe conditional ref semantics"});
    if (journal.fenced())
        return std::unexpected(
            engine_error_t{errc_t::uncertain, reason_t::journal_failed, "journal requires recovery"});
    if (is_scoped(config.map_policy) && uses_node_bundle(store))
        return std::unexpected(argument_error(reason_t::bad_config));
    auto ref = read_ref(store, branch);
    if (!ref)
        return std::unexpected(store_error(std::move(ref.error())));
    auto writer_config              = config;
    writer_config.shared_node_cache = nullptr;
    auto session                    = open_commit(store, ref->head.tip_commit_id, writer_config);
    if (!session)
        return session;
    auto &s = *(*session)->impl_;
    if ((s.snapshot.scoped && !is_scoped(config.map_policy)) ||
        (s.snapshot.dense_root && config.map_policy != map_policy_t::scoped_adaptive))
        return std::unexpected(engine_error_t{errc_t::unsupported, reason_t::read_only,
                                              "scoped snapshot requires scoped writer"});
    // A height-zero native map has nothing to convert, including after a trim to holes.
    if (is_scoped(config.map_policy) &&
        (s.geometry.log2() != k_extent_page_log2 || (!s.snapshot.scoped && s.snapshot.height) ||
         s.snapshot.base || s.snapshot.onion_v1))
        return std::unexpected(argument_error(reason_t::bad_config));
    const auto capacity = max_pages_per_pack(s.geometry.log2(), config.pack_target_bytes);
    if (!capacity)
        return std::unexpected(argument_error(capacity.error()));
    // M1 caps the entire payload at 256 MiB, including on 32-bit hosts.
    static_assert(k_max_pack_payload_bytes <= std::numeric_limits<std::size_t>::max());
    s.pack_capacity = static_cast<std::size_t>(*capacity);
    s.branch        = branch;
    s.prior         = std::move(*ref);
    s.journal       = &journal;
    return session;
}

session_state_t
session_t::state() const noexcept
{
    return impl_->state;
}
std::optional<engine_error_t>
session_t::sticky_error() const
{
    return impl_->sticky;
}
std::uint64_t
session_t::eoa() const noexcept
{
    return impl_->eoa;
}
std::uint64_t
session_t::eof() const noexcept
{
    return impl_->eof;
}
std::uint64_t
session_t::base_limit() const noexcept
{
    return impl_->base_limit;
}
std::uint64_t
session_t::page_size() const noexcept
{
    return impl_->geometry.size();
}
const sha256_t &
session_t::pinned_commit() const noexcept
{
    return impl_->pin;
}

session_t::stats_t
session_t::stats() const
{
    return {impl_->dirty.size(), impl_->staged.size(), impl_->mask_from, impl_->packs_uploaded};
}

const index_stats_t *
session_t::index_stats() const noexcept
{
    return impl_->radix.index_stats(impl_->scoped_leaves.size(), impl_->scoped_bytes);
}

session_t::read_stats_t
session_t::read_stats() const noexcept
{
    auto out            = impl_->counters;
    out.prefetch_unused = out.prefetch_admitted - out.prefetch_used;
    return out;
}

void
session_t::set_prefetching(bool on) noexcept
{
    impl_->prefetching = on;
}

eresult_t<void>
session_impl_t::inspectable() const
{
    if (state != session_state_t::open && state != session_state_t::refused)
        return std::unexpected(argument_error(reason_t::bad_state));
    return {};
}

eresult_t<void>
session_impl_t::writable() const
{
    if (state != session_state_t::open)
        return std::unexpected(argument_error(reason_t::bad_state));
    if (!prior)
        return std::unexpected(argument_error(reason_t::read_only));
    return {};
}

eresult_t<checked_range_t>
session_impl_t::range(std::uint64_t addr, std::size_t size) const
{
    auto len = checked_length(size);
    if (!len)
        return std::unexpected(argument_error(len.error()));
    auto checked = check_range(addr, *len, eoa);
    if (!checked)
        return std::unexpected(argument_error(checked.error()));
    if (size > bytes_t{}.max_size())
        return std::unexpected(argument_error(reason_t::overflow));
    return *checked;
}

eresult_t<void>
session_impl_t::fail(engine_error_t error)
{
    if (!sticky)
        sticky = error;
    return std::unexpected(std::move(error));
}

namespace {
// Upper bound of pages coalesced by one cached read run.
constexpr std::size_t k_run_cap_bytes = std::size_t{1} << 20;

// Direct-mapped slots can alias different logical pages with identical physical slices.
// Tag the aligned offset there only; other policies key by exact page in the pinned tree.
std::uint64_t
cache_offset(std::uint64_t offset, bool compact, page_locality_t locality)
{
    return compact && locality == page_locality_t::normal ? offset | 1ULL : offset;
}

struct busy_t {
    bool &flag;
    explicit busy_t(bool &f) : flag(f)
    {
        flag = true;
    }
    ~busy_t()
    {
        flag = false;
    }
};
} // namespace

eresult_t<void>
session_t::detach()
{
    auto &s = *impl_;
    if (s.recovering || s.state != session_state_t::unknown || !s.intent_digest || !s.journal)
        return std::unexpected(argument_error(reason_t::bad_state));
    busy_t busy(s.recovering);
    if (!s.journal->matches(s.pending_op, *s.intent_digest))
        return std::unexpected(
            engine_error_t{errc_t::uncertain, reason_t::bad_state, "cannot verify durable intent"});
    s.dirty.clear();
    s.staged.clear();
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    s.originals.clear();
#endif
    s.ledger = {};
    s.suspect_packs.clear();
    s.headers.by_pack_id.clear();
    s.prior.reset();
    s.journal = nullptr;
    s.state   = session_state_t::detached;
    return {};
}

namespace {
// Marks the session busy for the one store call, so no callback from the store can detach or start a
// second recovery. The state changes only after that call returned.
template <class F>
eresult_t<recovery_result_t>
recover(session_impl_t &s, F call)
{
    if (s.recovering || s.state != session_state_t::unknown || !s.intent_digest || !s.journal)
        return std::unexpected(argument_error(reason_t::bad_state));
    busy_t busy(s.recovering);
    // The store functions are noexcept, so a failure inside them is already an unknown outcome.
    const auto result = call(*s.journal, s.pending_op, *s.intent_digest);
    if (!result.backend_violation) {
        if (result.outcome == recovery_outcome_t::ok)
            s.state = session_state_t::published;
        else if (result.outcome == recovery_outcome_t::lost)
            s.state = session_state_t::lost;
    }
    return result;
}
} // namespace

eresult_t<recovery_result_t>
session_t::reconcile(std::size_t walk_limit)
{
    auto &s = *impl_;
    if (!walk_limit)
        return std::unexpected(argument_error(reason_t::bad_config));
    return recover(s, [&](const local_journal_t &journal, const id128_t &op, const sha256_t &installed) {
        return objstore::reconcile(s.store, journal.binding(), journal, op, walk_limit, installed);
    });
}

eresult_t<recovery_result_t>
session_t::retry_exact()
{
    auto &s = *impl_;
    return recover(s, [&](const local_journal_t &journal, const id128_t &op, const sha256_t &installed) {
        return objstore::retry_exact(s.store, journal.binding(), journal, op, installed);
    });
}

eresult_t<void>
session_t::abort()
{
    auto &s = *impl_;
    if (auto allowed = s.inspectable(); !allowed)
        return allowed;
    s.dirty.clear();
    s.staged.clear();
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    s.originals.clear();
#endif
    s.ledger = {};
    s.suspect_packs.clear();
    s.clear_clean();
    s.eof        = s.snapshot.eof;
    s.base_limit = s.snapshot.base_limit;
    s.mask_from  = s.geometry.ceil_page(s.eof);
    s.state      = session_state_t::aborted;
    return {};
}

eresult_t<void>
session_t::set_eoa(std::uint64_t eoa)
{
    if (auto allowed = impl_->inspectable(); !allowed)
        return allowed;
    impl_->eoa = eoa;
    return {};
}

eresult_t<session_impl_t::located_t>
session_impl_t::locate_page(std::uint64_t page)
{
    if (snapshot.scoped) {
        auto mapping = locate_scoped(page);
        if (!mapping)
            return std::unexpected(std::move(mapping.error()));
        if (!*mapping)
            return located_t{};
        const auto &m   = **mapping;
        const auto  off = k_pack_header_bytes + m.ordinal * geometry.size();
        return located_t{radix_slot_t{{slot_kind_t::page, m.id, off}, {}}};
    }
    auto slot = radix.lookup(root(), page, config.shared_node_cache);
    if (!slot || !*slot || !(**slot).pack)
        return slot;
    // Only radix returns a digest-verified leaf, including on private and shared cache hits.
    const auto &pack          = *(**slot).pack;
    const auto  id            = format_hex64(pack.id);
    const auto [it, inserted] = headers.leaf_fingerprints.try_emplace(id, pack.header, pack.table_digest);
    const auto &known         = it->second;
    if (!inserted &&
        (known.header.page_log2 != pack.header.page_log2 ||
         known.header.page_count != pack.header.page_count || known.table_digest != pack.table_digest))
        return std::unexpected(
            engine_error_t{errc_t::corrupt, reason_t::none, "conflicting leaf pack metadata"});
    return slot;
}

// Return the selected mapping by value so lookahead can evict the leaf.
eresult_t<std::optional<scoped_mapping_t>>
session_impl_t::locate_scoped(std::uint64_t page)
{
    if (snapshot.dense_root) {
        auto mapping =
            radix.lookup_dense(snapshot.root_node_id, page, geometry.ceil_page(snapshot.eof), scoped_claims);
        if (!mapping)
            return std::unexpected(std::move(mapping.error()));
        return *mapping;
    }
    const auto group = page / k_node_fanout_m1;
    const auto slot  = page % k_node_fanout_m1;
    if (auto it = scoped_leaves.find(group); it != scoped_leaves.end()) {
        const auto &entry = it->second;
        scoped_lru.splice(scoped_lru.begin(), scoped_lru, entry.recency);
        radix.finish_scoped(page, 0, entry.leaf);
        return entry.leaf[slot];
    }

    unsigned   depth = 0;
    const auto pages = geometry.ceil_page(snapshot.eof);
    auto       found = radix.scoped_leaf(root(), page, pages, depth);
    if (!found)
        return std::unexpected(std::move(found.error()));
    if (!*found)
        return std::nullopt;
    std::size_t size = 0;
    auto        leaf = radix.fetch_scoped(**found, page - slot, pages, scoped_claims, size, false);
    if (!leaf)
        return std::unexpected(std::move(leaf.error()));
    ++depth;
    if (!scoped_capacity) {
        radix.finish_scoped(page, depth, *leaf);
        return (*leaf)[slot];
    }
    const auto it = scoped_leaves.try_emplace(group, std::move(*leaf), size).first;
    try {
        scoped_lru.push_front(group);
    }
    catch (...) {
        scoped_leaves.erase(it);
        throw;
    }
    it->second.recency = scoped_lru.begin();
    scoped_bytes += size;
    if (scoped_leaves.size() > scoped_capacity) {
        const auto victim = scoped_leaves.find(scoped_lru.back());
        scoped_bytes -= victim->second.encoded_size;
        scoped_leaves.erase(victim);
        scoped_lru.pop_back();
    }
    radix.finish_scoped(page, depth, it->second.leaf);
    return it->second.leaf[slot];
}

// Each logical slot was resolved independently. Its verified claim survives leaf replacement;
// it supplies only the checksum of that ordinal, never a mapping or a complete pack table.
result_t<void>
session_impl_t::read_scoped_run(const sha256_t &pack, const std::string &id, std::uint64_t offset,
                                std::span<std::byte> payload, std::optional<std::size_t> gap)
{
    const auto &claim        = scoped_claims.at(pack);
    const auto  size         = k_pack_header_bytes + claim.pages * (geometry.size() + 4);
    const bool  warm         = payload.empty();
    const bool  check_on_get = store.checks_pack_size_on_get();
    if (warm || !check_on_get) {
        OBJSTORE_HT_STAT(trace, warm ? "warm_strict" : "cold_stat", id, size);
        auto actual = store.stat_immutable(immutable_kind_t::pack, id);
        if (!actual)
            return std::unexpected(std::move(actual.error()));
        OBJSTORE_HT_EXPECT("stat", id, size, actual->size);
        if (actual->size != size)
            return std::unexpected(error_t{actual->size < size ? errc_t::short_object : errc_t::corrupt,
                                           "wrong scoped pack length"});
        if (warm)
            return {};
    }
    if (auto read = store.get_checked_pack_range(id, size, offset, payload); !read)
        return read;
    auto ordinal = static_cast<std::uint32_t>((offset - k_pack_header_bytes) / geometry.size());
    for (std::size_t index = 0; !payload.empty(); ++index, ++ordinal) {
        auto page = payload.first(geometry.size());
        if (index == gap)
            std::ranges::fill(page, std::byte{});
        else if (crc32c(page) != claim.checksums.at(ordinal))
            return std::unexpected(error_t{errc_t::corrupt, "scoped page checksum mismatch"});
        payload = payload.subspan(geometry.size());
    }
    return {};
}

// One visible piece of a page. Only a successful false allows falling back to the base.
eresult_t<bool>
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
session_impl_t::copy_mapped(std::uint64_t addr, std::span<std::byte> out, const located_t *located,
                            bool *native)
#else
session_impl_t::copy_mapped(std::uint64_t addr, std::span<std::byte> out, const located_t *located)
#endif
{
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    if (native)
        *native = false;
    bool inherited_slot = false;
#endif
    const auto page   = geometry.page_of(addr);
    const auto offset = geometry.offset_of(addr);
    if (auto it = dirty.find(page); it != dirty.end()) {
        std::ranges::copy(std::span(it->second).subspan(offset, out.size()), out.begin());
        return true;
    }
    radix_slot_t slot;
    bool         scoped = false;
    if (auto current = staged.find(page); current != staged.end()) {
        // Scoped packs retain the exact encoded trailer, even when too large for a compact leaf.
        slot = current->second;
        if (!is_scoped(config.map_policy))
            slot.pack.reset();
    }
    else if (located) {
        if (!*located)
            return false;
        slot = **located;
    }
    else {
        if (page >= mask_from)
            return false;
        auto inherited = locate_page(page);
        if (!inherited)
            return std::unexpected(std::move(inherited.error()));
        if (!*inherited)
            return false;
        slot   = **inherited;
        scoped = snapshot.scoped;
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
        inherited_slot = slot.kind == slot_kind_t::page || slot.kind == slot_kind_t::native_extent;
#endif
    }
    std::size_t required_pages = 1;
    if (slot.kind == slot_kind_t::native_extent || slot.kind == slot_kind_t::external_extent) {
        // The codec bounds the entire span before this addition. The pack reader
        // must check through the last page even when we only need the first byte.
        const auto within = page % k_node_fanout_m1;
        slot.byte_offset += within * geometry.size();
        required_pages = k_node_fanout_m1 - within;
    }
    if (slot.kind == slot_kind_t::external_page || slot.kind == slot_kind_t::external_extent) {
        // The radix checked the binding and the entire slice, even for a partial EOF.
        auto read = read_base_range(store, *snapshot.onion_v1, slot.byte_offset + offset, out,
                                    config.base_verify, &sidecar_verification);
        if (!read)
            return std::unexpected(store_error(std::move(read.error())));
        return true;
    }
    const auto id = format_hex64(slot.object_id);
    // Writers must see backend failures even for staged or previously verified slices.
    const bool cacheable    = !prior && config.page_cache_max != 0;
    headers.reuse_page_stat = cacheable || slot.pack;
    const auto tag          = cache_offset(slot.byte_offset, bool(slot.pack), config.page_locality);
    const auto index        = cacheable ? cache_key(page) : 0;
    auto       pack_error   = [&](error_t error) -> eresult_t<bool> {
        if (prior)
            suspect_packs.insert(slot.object_id);
        else if (cacheable) {
            drop_pack(slot.object_id);
            headers.forget_pack(id);
        }
        return std::unexpected(store_error(std::move(error)));
    };
    if (cacheable) {
        auto hit = clean.find(index);
        if (hit != clean.end() && hit->second.pack == slot.object_id && hit->second.byte_offset == tag) {
            // Still check existence, size and the whole remaining extent, not just this page.
            const bool reuse = config.page_validation == page_validation_t::reuse;
            count_warm_check(slot.pack ? reuse : warm_check_is_local(id));
            auto checked = check_warm_pack_range(store, id, slot.byte_offset, geometry.size(), required_pages,
                                                 headers, reuse, slot.pack.get());
            if (!checked)
                return pack_error(std::move(checked.error()));
            std::ranges::copy(std::span(hit->second.bytes).subspan(offset, out.size()), out.begin());
            count_pages(true, 1);
            touch_page(page);
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
            if (native)
                *native = inherited_slot;
#endif
            return true;
        }
    }
    bytes_t partial;
    if (cacheable || out.size() != geometry.size())
        partial.resize(geometry.size());
    auto target = partial.empty() ? out : std::span(partial);
    auto read   = scoped ? read_scoped_run(slot.object_id, id, slot.byte_offset, target)
                         : read_pack_page(store, id, slot.byte_offset, geometry.size(), target, &headers,
                                          required_pages, slot.pack.get());
    if (!read)
        return pack_error(std::move(read.error()));
    if (!partial.empty())
        std::ranges::copy(target.subspan(offset, out.size()), out.begin());
    if (cacheable) {
        count_pages(false, 1);
        admit_page(index, cached_page_t{slot.object_id, tag, std::move(partial)});
    }
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    if (native)
        *native = inherited_slot;
#endif
    return true;
}

// The destination starts zeroed. Clip by logical EOF, never by the caller's current EOA:
// a partial overwrite must preserve any temporarily inaccessible suffix of its page.
eresult_t<void>
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
session_impl_t::resolve(std::uint64_t addr, std::span<std::byte> out, const located_t *located, bool *native)
#else
session_impl_t::resolve(std::uint64_t addr, std::span<std::byte> out, const located_t *located)
#endif
{
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    if (native)
        *native = false;
    if (addr >= eof)
        return {};
    out         = out.first(std::min<std::uint64_t>(out.size(), eof - addr));
    auto mapped = copy_mapped(addr, out, located, native);
#else
    if (addr >= eof)
        return {};
    out         = out.first(std::min<std::uint64_t>(out.size(), eof - addr));
    auto mapped = copy_mapped(addr, out, located);
#endif
    if (!mapped)
        return std::unexpected(std::move(mapped.error()));
    if (!*mapped && addr < base_limit) {
        auto prefix = out.first(std::min<std::uint64_t>(out.size(), base_limit - addr));
        auto read =
            read_base_range(store, *snapshot.base, addr, prefix, config.base_verify, &base_verification);
        if (!read)
            return std::unexpected(store_error(std::move(read.error())));
    }
    return {};
}

// Demand runs normally stop at the request. Hot read-ahead (direct S3 probe) may enlarge a cold demand run
// and add one verified page. The mapping always comes from the radix tree; a header already verified by
// this reader only bounds the page count.
// A run is
// consecutive logical pages that are also consecutive in one pack, share one mapping (one extent, or
// plain page slots) and are either all warm or all cold. A warm run costs one fresh size and extent
// check. A cold run checks the size by stat or on each exact range GET.
// Every CRC is validated before any page is admitted. Isolated pages take the established path.
// Cached readers never have dirty or staged pages, so the radix result is the whole mapping.
eresult_t<void>
session_impl_t::read_cached(std::uint64_t addr, std::span<std::byte> out)
{
    const std::size_t psize       = geometry.size();
    const std::size_t cache_slots = config.page_cache_max;
    const bool        probe       = config.page_locality == page_locality_t::probe;
    const auto        cap         = probe && prefetching ? k_prefetch_payload_bytes : k_run_cap_bytes;
    const std::size_t max_run     = std::max<std::size_t>(1, cap / psize);
    const std::size_t hot_limit   = std::min<std::size_t>(cache_slots, k_prefetch_payload_bytes / psize);
    constexpr auto    u64_max     = std::numeric_limits<std::uint64_t>::max();
    headers.reuse_page_stat       = true;
    headers.reuse_crc             = config.page_validation == page_validation_t::reuse;
    headers.join_prefix           = probe;

    // Holds the lookup that ended a run, so no page is looked up twice (the node cache may be off).
    std::optional<std::pair<std::uint64_t, eresult_t<located_t>>> stash;
    auto locate = [&](std::uint64_t pg) -> eresult_t<located_t> {
        if (stash && stash->first == pg) {
            auto held = std::move(stash->second);
            stash.reset();
            return held;
        }
        if (pg >= mask_from)
            return located_t{};
        return locate_page(pg);
    };
    auto native = [](const located_t &l) {
        return l && (l->kind == slot_kind_t::page || l->kind == slot_kind_t::native_extent);
    };
    // Offset of the page itself. Empty on overflow, which leaves the page to the established path.
    auto physical = [&](std::uint64_t pg, const node_slot_t &slot) -> std::optional<std::uint64_t> {
        if (slot.kind == slot_kind_t::page)
            return slot.byte_offset;
        const auto skip = (pg % k_node_fanout_m1) * std::uint64_t{psize};
        if (skip > u64_max - slot.byte_offset)
            return std::nullopt;
        return slot.byte_offset + skip;
    };
    // The cached bytes when this exact physical page is cached, else null. Map nodes stay put until erased.
    auto warm_at = [&](std::uint64_t pg, std::uint64_t offset, const sha256_t &pack,
                       bool compact = false) -> const bytes_t * {
        if (!cache_slots)
            return nullptr;
        offset        = cache_offset(offset, compact, config.page_locality);
        const auto it = clean.find(cache_key(pg));
        if (it == clean.end() || it->second.pack != pack || it->second.byte_offset != offset)
            return nullptr;
        return &it->second.bytes;
    };
    auto evict_pack = [&](const sha256_t &pack, const std::string &id) {
        drop_pack(pack);
        headers.forget_pack(id);
    };
    auto admit = [&](std::uint64_t first, const sha256_t &pack, std::uint64_t offset,
                     std::span<const std::byte> all, bool compact = false) {
        if (!cache_slots)
            return;
        offset           = cache_offset(offset, compact, config.page_locality);
        const auto count = all.size() / psize;
        // Earlier entries would be overwritten by later pages of this run anyway.
        const bool        direct  = config.page_locality == page_locality_t::normal;
        const std::size_t clipped = count > cache_slots && direct ? count - cache_slots : 0;
        counters.rejections += clipped;
        for (std::size_t k = clipped; k < count; ++k) {
            const auto page = all.subspan(k * psize, psize);
            admit_page(cache_key(first + k), cached_page_t{pack, offset + k * std::uint64_t{psize},
                                                           bytes_t(page.begin(), page.end())});
        }
    };

    // Only explicit prefetch can cross mapping boundaries. Prove each physical slot and
    // require the full suffix of every extent to fit before bypassing the slice reader.
    // Two shapes: a full 8 MiB chunk, or the whole snapshot (addr 0, length == EOF) of at most 8 MiB whose
    // last page may be partial. The pack then holds ceil(EOF / psize) pages and must fit the page cache.
    const bool whole_snapshot = out.size() < k_prefetch_payload_bytes && addr == 0 && out.size() == eof &&
                                !out.empty() && (out.size() + psize - 1) / psize <= cache_slots;
    if (!snapshot.scoped && prefetching && geometry.offset_of(addr) == 0 && addr < eof &&
        eof - addr >= out.size() &&
        ((out.size() == k_prefetch_payload_bytes && out.size() % psize == 0) || whole_snapshot)) {
        const auto  first = geometry.page_of(addr);
        const auto  count = (out.size() + psize - 1) / psize;
        sha256_t    pack{};
        std::size_t i = 0;
        while (i < count) {
            const auto pg   = first + i;
            auto       slot = locate(pg);
            if (!slot)
                return std::unexpected(std::move(slot.error()));
            if (!native(*slot) || (**slot).pack) // Compact mappings need only a payload range.
                break;
            const auto &mapping = **slot;
            if (!i)
                pack = mapping.object_id;
            if (mapping.object_id != pack || physical(pg, mapping) != k_pack_header_bytes + i * psize)
                break;
            const auto span =
                mapping.kind == slot_kind_t::native_extent ? k_node_fanout_m1 - pg % k_node_fanout_m1 : 1;
            if (span > count - i)
                break;
            const auto end = i + span;
            while (i < end && !warm_at(first + i, k_pack_header_bytes + i * psize, pack))
                ++i;
            if (i != end)
                break;
        }
        if (i == count) {
            // The pack payload is always whole pages. A partial final page is cached padded, like any page
            // read.
            bytes_t padded;
            auto    target = out;
            if (out.size() % psize) {
                padded.resize(count * psize);
                target = padded;
            }
            auto fetched = prefetch_complete_pack(store, pack, psize, target, headers);
            if (!fetched) {
                evict_pack(pack, format_hex64(pack));
                return std::unexpected(store_error(std::move(fetched.error())));
            }
            if (*fetched) {
                count_pages(false, count);
                count_run(count);
                admit(first, pack, k_pack_header_bytes, target);
                if (!padded.empty())
                    std::ranges::copy(std::span(padded).first(out.size()), out.begin());
                return {};
            }
        }
    }

#ifdef OBJSTORE_WITH_S3
    constexpr std::size_t max_width = 4;
    std::size_t           width     = 1;
    m7_s3::http_sink_t    wave_sink{};
    if (!snapshot.scoped && config.pack_read_concurrency > 1) {
        const auto *s3   = dynamic_cast<const s3_store_t *>(&store);
        const auto  sink = m7_s3::current_http_sink();
        if (s3 && sink.parallel_ranges && (sink.vfd_slots == 3 || sink.vfd_slots == 4)) {
            width     = 2;
            wave_sink = sink;
        }
        else if (s3 && s3->allows_parallel_pack_reads())
            width = std::min(max_width, config.pack_read_concurrency);
    }
    struct run_t {
        std::uint64_t                      first, offset;
        sha256_t                           pack;
        std::string                        id;
        bytes_t                            pages;
        pack_header_cache_t                cache;
        std::shared_ptr<const leaf_pack_t> leaf_pack;
        std::optional<result_t<void>>      outcome = std::nullopt;
        head_trace::ids_t                  trace{};
    };
    std::vector<run_t> wave;
    auto               fetch_wave = [&]() -> eresult_t<void> {
        // Planning is complete. No vector relocation until all futures have joined, even on unwind.
        std::array<std::future<result_t<void>>, max_width> jobs;
        auto fetch = [&backend = store, psize, wave_sink](run_t &run, std::size_t index) {
            // With three slots only the first pack can overlap its CRC and payload GETs.
            const bool parallel = wave_sink.vfd_slots == 4 || (wave_sink.vfd_slots == 3 && index == 0);
            struct restore_t {
                m7_s3::http_sink_t previous;
                ~restore_t()
                {
                    m7_s3::set_http_sink(previous);
                }
            } restore{m7_s3::set_http_sink({wave_sink.admit, wave_sink.record, wave_sink.user, parallel})};
            OBJSTORE_HT_RUNSCOPE(run.trace, "wave_fetch", run.id);
            return read_pack_pages(backend, run.id, run.offset, psize, run.pages.size() / psize, run.pages,
                                                 &run.cache, 1, run.leaf_pack.get());
        };
        for (std::size_t i = 0; i + 1 < wave.size(); ++i) {
            try {
                jobs[i] = std::async(std::launch::async, fetch, std::ref(wave[i]), i);
            }
            catch (...) {
                // Avoid further future allocations. The caller handles all unlaunched runs.
                break;
            }
        }
        // Run the caller's work before waiting. Defer even diagnostic string allocation
        // until all workers have joined and all failed packs have been evicted.
        for (auto i = wave.size(); i-- > 0;) {
            auto &run = wave[i];
            try {
                run.outcome = jobs[i].valid() ? jobs[i].get() : fetch(run, i);
            }
            catch (...) {
                run.outcome.reset();
            }
        }
        run_t *failed = nullptr;
        for (auto &run : wave) {
            if (!run.outcome || !*run.outcome) {
                evict_pack(run.pack, run.id);
                if (!failed)
                    failed = &run;
            }
        }
        if (failed) {
            if (!failed->outcome)
                return std::unexpected(store_error(error_t{errc_t::io_error, "pack read worker failed"}));
            return std::unexpected(store_error(std::move(failed->outcome->error())));
        }
        // Every run is validated. Record them in demand order on the caller, so a jump is seen by the tuner.
        // A batch run is demand only: nothing speculative is issued or tracked for it.
        if (config.hot_readahead)
            for (const auto &run : wave)
                tuner.access(run.pack, run.offset, run.pages.size(), psize);
        for (auto &run : wave) {
            headers.by_pack_id.merge(run.cache.by_pack_id);
            if (!run.cache.crc_tables.empty())
                headers.save_crc(run.id, std::move(run.cache.crc_tables.front().second));
            count_pages(false, run.pages.size() / psize);
            count_run(run.pages.size() / psize);
            admit(run.first, run.pack, run.offset, run.pages, bool(run.leaf_pack));
            const auto bytes = std::span(run.pages).subspan(geometry.offset_of(addr));
            const auto n     = std::min<std::uint64_t>({bytes.size(), out.size(), eof - addr});
            std::ranges::copy(bytes.first(n), out.begin());
            addr += n;
            out = out.subspan(n);
        }
        wave.clear();
        return {};
    };
#endif

    while (!out.empty() && addr < eof) {
        const auto total = std::min<std::uint64_t>(out.size(), eof - addr);
#ifdef OBJSTORE_WITH_S3
        // Only queue another run when the stashed lookup already proves it is a cold page.
        const auto first = wave.empty() ? geometry.page_of(addr) : stash->first;
#else
        const auto first = geometry.page_of(addr);
#endif
        const auto last = geometry.page_of(addr + total - 1);
        const auto off0 = geometry.offset_of(addr);

        auto head = locate(first);
        if (!head)
            return std::unexpected(std::move(head.error()));
        std::size_t                  count = 1;
        bool                         warm  = false;
        std::optional<std::uint64_t> head_off;
        bool                         hot_run    = false;
        std::uint64_t                pack_pages = 0; // Known payload pages of the head pack, else zero.
        std::vector<const bytes_t *> hits; // Cached bytes of each page of a warm run. Unused for a cold run.
        if (native(*head))
            head_off = physical(first, **head);
        if (head_off) {
            const auto &hs     = **head;
            const bool  extent = hs.kind == slot_kind_t::native_extent;
            const auto *hit    = warm_at(first, *head_off, hs.object_id, bool(hs.pack));
            warm               = hit != nullptr;
            if (hit)
                hits.push_back(hit);
            if (config.hot_readahead && !prefetching && !warm && !extent) {
                hot_run         = true;
                const auto name = format_hex64(hs.object_id);
                if (snapshot.scoped)
                    pack_pages = scoped_claims.at(hs.object_id).pages;
                else if (hs.pack)
                    pack_pages = hs.pack->header.page_count;
                else if (const auto known = headers.by_pack_id.find(name); known != headers.by_pack_id.end())
                    pack_pages = known->second.page_count;
            }
            const auto run_limit = hot_run ? std::max(max_run, hot_limit) : max_run;
            // All pages of one extent slot map through that slot, so scan only to its end and
            // reuse the resolved slot instead of looking each page up again.
            auto scan_last = last;
            if (extent)
                scan_last =
                    std::min<std::uint64_t>(last, (first / k_node_fanout_m1 + 1) * k_node_fanout_m1 - 1);
            auto previous = *head_off;
            while (first + count <= scan_last && count < run_limit) {
                const auto                   pg   = first + count;
                auto                         next = extent ? eresult_t<located_t>(located_t(hs)) : locate(pg);
                std::optional<std::uint64_t> next_off;
                if (extent)
                    next_off = physical(pg, hs);
                else if (next && native(*next) && (**next).kind == slot_kind_t::page &&
                         bool((**next).pack) == bool(hs.pack) && (**next).object_id == hs.object_id &&
                         previous <= u64_max - psize && (**next).byte_offset == previous + psize)
                    next_off = (**next).byte_offset;
                hit = next_off ? warm_at(pg, *next_off, hs.object_id, bool(hs.pack)) : nullptr;
                if (!next_off || (hit != nullptr) != warm) {
                    stash.emplace(pg, std::move(next));
                    break;
                }
                if (hit)
                    hits.push_back(hit);
                previous = *next_off;
                ++count;
            }
        }

        OBJSTORE_HT_RUN(*this, head_off ? format_hex64((**head).object_id) : std::string(),
                        warm ? "warm" : "cold", count);
        OBJSTORE_HT_RUNSCOPE(trace, "run", head_off ? format_hex64((**head).object_id) : std::string());
#ifdef OBJSTORE_WITH_S3
        if (width > 1 && head_off && !warm && (**head).kind == slot_kind_t::page) {
            const auto &pack = (**head).object_id;
            // A pack boundary can coincide with the coalescing cap, leaving no lookahead.
            if (!stash && first + count <= last && wave.size() + 1 < width)
                stash.emplace(first + count, locate(first + count));
            auto can_extend = [&] {
                if (wave.size() + 1 >= width || !stash || !stash->second || !*stash->second)
                    return false;
                const auto &next = **stash->second;
                if (next.kind != slot_kind_t::page || next.object_id == pack ||
                    warm_at(stash->first, next.byte_offset, next.object_id, bool(next.pack)))
                    return false;
                // Pending admissions could evict a warm page and lengthen the next cold run.
                // Check its possible contiguous suffix without extra radix lookups.
                auto       offset = next.byte_offset;
                const auto limit  = config.hot_readahead ? std::max(max_run, hot_limit) : max_run;
                for (std::size_t i = 1; i < limit && i <= last - stash->first; ++i) {
                    if (offset > u64_max - psize)
                        break;
                    offset += psize;
                    if (warm_at(stash->first + i, offset, next.object_id, bool(next.pack)))
                        return false;
                }
                return std::ranges::none_of(wave, [&](const run_t &r) { return r.pack == next.object_id; });
            };
            const bool more = can_extend();
            if (more || !wave.empty()) {
                auto &run                 = wave.emplace_back(first, *head_off, pack, format_hex64(pack),
                                                              bytes_t(count * psize), pack_header_cache_t{}, (**head).pack);
                run.trace                 = trace;
                run.cache.reuse_page_stat = true;
                run.cache.reuse_crc       = headers.reuse_crc;
                run.cache.join_prefix     = headers.join_prefix;
                if (!run.leaf_pack) {
                    if (auto table = headers.find_crc(run.id); !table.empty())
                        run.cache.save_crc(run.id, bytes_t(table.begin(), table.end()));
                    if (auto it = headers.by_pack_id.find(run.id); it != headers.by_pack_id.end())
                        run.cache.by_pack_id.insert(*it);
                }
                if (!more) {
                    if (auto read = fetch_wave(); !read)
                        return read;
                }
                continue;
            }
        }
#endif

        // Only extend the final cold run, never a queued wave. Require recent demand in the
        // same neighborhood, not just a pack hit or an unused prefetch. Stay in this leaf and
        // prove the next mapping independently; a pack's physical layout is not a logical map.
        const auto can_read_ahead = [&]() -> std::size_t {
            const auto pg = first + count;
            // The tuner sees every demand run, extended or not, so that it notices jumps.
            if (!head_off || !config.hot_readahead)
                return 0;
            tuner.access((**head).object_id, *head_off, std::uint64_t{count} * psize, psize);
            if (!pack_pages || pg != last + 1 || count >= hot_limit || count >= cache_slots - hot.size() ||
                pg >= geometry.page_of(std::min(eoa, eof)) || pg % k_node_fanout_m1 == 0 ||
                clean.contains(pg))
                return 0;
            const auto &slot = **head;
            const auto  end  = k_pack_header_bytes + pack_pages * psize;
            if (*head_off >= end || (end - *head_off) / psize <= count)
                return 0;
            bool repeated = false;
            for (std::size_t gap = 1; gap <= 2 && gap <= first && !repeated; ++gap) {
                const auto prev = clean.find(first - gap);
                repeated        = prev != clean.end() && !prev->second.unused_prefetch &&
                           prev->second.pack == slot.object_id && *head_off >= gap * psize &&
                           prev->second.byte_offset == *head_off - gap * psize;
            }
            if (!repeated)
                return 0;
            // Prove every extra page independently: same leaf, same pack, contiguous offset, not cached.
            const std::size_t want = tuner.window(slot.object_id);
            std::size_t       n    = 0;
            while (n < want) {
                const auto q = pg + n;
                if (count + n >= hot_limit || count + n >= cache_slots - hot.size() ||
                    q >= geometry.page_of(std::min(eoa, eof)) || (n && q % k_node_fanout_m1 == 0) ||
                    (n && clean.contains(q)) || (end - *head_off) / psize <= count + n)
                    break;
                const auto next = locate(q);
                if (!(next && *next && (**next).kind == slot_kind_t::page &&
                      bool((**next).pack) == bool(slot.pack) && (**next).object_id == slot.object_id &&
                      (**next).byte_offset == *head_off + (count + n) * psize))
                    break;
                ++n;
            }
            return n;
        };
        const std::size_t ahead = can_read_ahead();
        // Even isolated scoped pages must use the leaf checksum, not the pack trailer.
        if (count == 1 && !ahead && !(snapshot.scoped && head_off)) {
            const auto n = geometry.piece_len(off0, out.size());
            if (auto read = resolve(addr, out.first(n), &*head); !read)
                return read;
            addr += n;
            out = out.subspan(n);
            continue;
        }

        const auto &hs = **head;
        const auto  id = format_hex64(hs.object_id);
        // An extent must be checked through its last page even when the read stops short of it.
        const std::size_t required =
            hs.kind == slot_kind_t::native_extent ? k_node_fanout_m1 - first % k_node_fanout_m1 : 1;
        const auto delivered = std::min<std::uint64_t>(total, std::uint64_t{count} * psize - off0);
        auto       emit      = [&](std::size_t k, std::span<const std::byte> page) {
            const std::uint64_t src = k ? 0 : off0;
            const std::uint64_t dst = k ? k * std::uint64_t{psize} - off0 : 0;
            if (dst < delivered)
                std::ranges::copy(page.subspan(src, std::min<std::uint64_t>(psize - src, delivered - dst)),
                                             out.begin() + dst);
        };

        if (warm) {
            const bool reuse = config.page_validation == page_validation_t::reuse;
            count_warm_check((snapshot.scoped || hs.pack) ? reuse : warm_check_is_local(id));
            result_t<void> checked;
            if (!snapshot.scoped) {
                auto header = check_warm_pack_range(store, id, *head_off, psize, std::max(required, count),
                                                    headers, reuse, hs.pack.get());
                if (!header)
                    checked = std::unexpected(std::move(header.error()));
            }
            else if (!reuse)
                checked = read_scoped_run(hs.object_id, id, *head_off, {});
            if (!checked) {
                evict_pack(hs.object_id, id);
                return std::unexpected(store_error(std::move(checked.error())));
            }
            for (std::size_t k = 0; k < count; ++k) {
                emit(k, *hits[k]);
                touch_page(first + k);
            }
            count_pages(true, count);
            count_run(count);
        }
        else {
            const auto fetched = count + ahead;
            bytes_t    buffer(fetched * psize);
            auto       read = snapshot.scoped ? read_scoped_run(hs.object_id, id, *head_off, buffer)
                                              : read_pack_pages(store, id, *head_off, psize, fetched, buffer,
                                                                &headers, required, hs.pack.get());
            if (!read) {
                evict_pack(hs.object_id, id);
                return std::unexpected(store_error(std::move(read.error())));
            }
            const std::span<const std::byte> all(buffer);
            for (std::size_t k = 0; k < count; ++k)
                emit(k, all.subspan(k * psize, psize));
            count_pages(false, count);
            count_run(fetched);
            admit(first, hs.object_id, *head_off, all.first(count * psize), bool(hs.pack));
            if (ahead) {
                const std::uint64_t lo = first + count;
                tuner.issued(hs.object_id, *head_off + count * std::uint64_t{psize}, ahead, psize);
                for (std::size_t k = 0; k < ahead; ++k) {
                    const auto page = all.subspan((count + k) * psize, psize);
                    ++counters.prefetch_pages;
                    admit_adaptive(lo + k,
                                   cached_page_t{hs.object_id, *head_off + (count + k) * std::uint64_t{psize},
                                                 bytes_t(page.begin(), page.end())},
                                   true, lo, lo + ahead);
                }
            }
        }
        addr += delivered;
        out = out.subspan(delivered);
    }
    return {};
}

namespace {
// Scoped writers have no base or sidecar. A staged slot carries its own checksum table;
// an inherited slot must use the verified claims of the pin, even for the same pack ID.
eresult_t<void>
read_scoped_writer(session_impl_t &s, std::uint64_t addr, std::span<std::byte> out,
                   std::optional<std::uint64_t> overwritten = std::nullopt, std::span<bool> inherited = {})
{
    constexpr std::size_t cap    = 64 * 1024;
    const std::size_t     psize  = s.geometry.size();
    const auto            last   = s.geometry.page_of(addr + out.size() - 1);
    const auto            origin = s.geometry.page_of(addr);
    using located_t              = session_impl_t::located_t;
    auto locate                  = [&](std::uint64_t page) -> eresult_t<located_t> {
        if (page == overwritten || s.dirty.contains(page))
            return located_t{};
        if (auto it = s.staged.find(page); it != s.staged.end())
            return it->second;
        if (page >= s.mask_from)
            return located_t{};
        return s.locate_page(page);
    };

    // Keep the lookup that stopped a run, including errors. Check the earlier payload
    // first and never repeat a tree walk when the node cache is disabled.
    std::optional<std::pair<std::uint64_t, eresult_t<located_t>>> pending;
    session_impl_t::bytes_t                                       partial;
    while (!out.empty()) {
        const auto first  = s.geometry.page_of(addr);
        const auto offset = s.geometry.offset_of(addr);
        if (first == overwritten || s.dirty.contains(first)) {
            const auto n = s.geometry.piece_len(offset, out.size());
            if (first != overwritten)
                std::ranges::copy(std::span(s.dirty.at(first)).subspan(offset, n), out.begin());
            addr += n;
            out = out.subspan(n);
            continue;
        }
        auto head = pending && pending->first == first ? std::move(pending->second) : locate(first);
        pending.reset();
        if (!head)
            return std::unexpected(std::move(head.error()));
        if (!*head) {
            // Holes and masked pages stay zero.
            const auto n = s.geometry.piece_len(offset, out.size());
            addr += n;
            out = out.subspan(n);
            continue;
        }

        const auto                &slot  = **head;
        std::size_t                count = 1;
        std::optional<std::size_t> gap;
        while (count < cap / psize && first + count <= last) {
            const auto page = first + count;
            const bool skip = page == overwritten || s.dirty.contains(page);
            // Bound the following run by the remaining request without extra tree lookups.
            // Splitting it at the cap could fetch the dirty page without saving a request.
            if (skip && (gap || psize != 4096 || page == last || last - first >= cap / psize ||
                         !s.store.allows_scoped_writer_gap()))
                break;
            const auto index = count + skip;
            auto       next  = locate(first + index);
            if (!next || !*next || (**next).object_id != slot.object_id || (**next).pack != slot.pack ||
                (**next).byte_offset != slot.byte_offset + index * psize) {
                pending.emplace(first + index, std::move(next));
                break;
            }
            if (skip)
                gap = count;
            count = index + 1;
        }
        const auto size = count * psize;
        const auto n    = std::min<std::size_t>(out.size(), size - offset);
        // Full runs can go straight into the caller-independent scratch buffer.
        if (n != size)
            partial.resize(size);
        auto       payload = n == size ? out.first(size) : std::span(partial);
        const auto id      = format_hex64(slot.object_id);
        OBJSTORE_HT_RUN(s, id, "cold", count);
        OBJSTORE_HT_RUNSCOPE(s.trace, "run", id);
        result_t<void> read;
        if (!slot.pack)
            read = s.read_scoped_run(slot.object_id, id, slot.byte_offset, payload, gap);
        else if (gap)
            read = read_staged_gap(s.store, id, slot.byte_offset, psize, payload, *slot.pack, *gap);
        else
            read = read_pack_pages(s.store, id, slot.byte_offset, psize, count, payload, nullptr, count,
                                   slot.pack.get());
        OBJSTORE_HT_RUN_END(s);
        if (!read) {
            s.suspect_packs.insert(slot.object_id);
            return std::unexpected(store_error(std::move(read.error())));
        }
        if (!inherited.empty() && !slot.pack) {
            for (std::size_t i = 0; i < count; ++i)
                inherited[first - origin + i] = i != gap;
        }
        if (gap && first + *gap != overwritten)
            std::ranges::copy(s.dirty.at(first + *gap), payload.subspan(*gap * psize, psize).begin());
        if (n != size)
            std::ranges::copy(payload.subspan(offset, n), out.begin());
        addr += n;
        out = out.subspan(n);
    }
    return {};
}
} // namespace

eresult_t<void>
session_t::read(std::uint64_t addr, std::span<std::byte> out)
{
    auto &s = *impl_;
    OBJSTORE_HT_CALL(s, "read", addr, out.size());
    if (auto allowed = s.inspectable(); !allowed)
        return allowed;
    auto range = s.range(addr, out.size());
    if (!range)
        return std::unexpected(std::move(range.error()));
    if (out.empty())
        return {};
    session_impl_t::bytes_t scratch(out.size());
    auto                    remaining = std::span(scratch);
    if (!s.prior && (s.snapshot.scoped || s.config.page_cache_max != 0)) {
        if (auto read = s.read_cached(addr, remaining); !read)
            return read;
    }
    else if (s.prior && is_scoped(s.config.map_policy) && addr < s.eof) {
        const auto visible = std::min<std::uint64_t>(remaining.size(), s.eof - addr);
        if (auto read = read_scoped_writer(s, addr, remaining.first(visible)); !read)
            return read;
    }
    else {
        while (!remaining.empty() && addr < s.eof) {
            const auto n = s.geometry.piece_len(s.geometry.offset_of(addr), remaining.size());
            if (auto read = s.resolve(addr, remaining.first(n)); !read)
                return read;
            addr += n;
            remaining = remaining.subspan(n);
        }
    }
    std::ranges::copy(scratch, out.begin());
    return {};
}

eresult_t<void>
session_impl_t::prepare_boundary(std::uint64_t end, pages_t &pending)
{
    const auto prefix = geometry.offset_of(end);
    if (!prefix)
        return {};
    bytes_t bytes(geometry.size());
    auto    mapped = copy_mapped(end - prefix, std::span(bytes).first(prefix));
    if (!mapped)
        return std::unexpected(std::move(mapped.error()));
    if (*mapped)
        pending.emplace(geometry.page_of(end), std::move(bytes));
    return {};
}

// All I/O and allocations precede replacement. Transfer prepared map nodes, not the rest
// of the overlay, so a small edit stays small even after many sparse writes.
void
session_impl_t::install(pages_t &pending)
{
    for (const auto &[page, bytes] : pending) {
        dirty.erase(page);
        staged.erase(page);
    }
    dirty.merge(pending);
}

eresult_t<void>
session_t::write(std::uint64_t addr, std::span<const std::byte> in)
{
    auto &s = *impl_;
    OBJSTORE_HT_CALL(s, "write", addr, in.size());
    if (auto allowed = s.writable(); !allowed)
        return allowed;
    auto range = s.range(addr, in.size());
    if (!range)
        return std::unexpected(std::move(range.error()));
    if (in.empty())
        return {};

    session_impl_t::pages_t pending;
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    session_impl_t::pages_t saved;
#endif
    const auto &g = s.geometry;
    // A touched EOF page is handled by resolve (or completely overwritten). A gap can
    // leave that page untouched, in which case its hidden slack must not become visible.
    if (g.page_of(addr) > g.page_of(s.eof)) {
        if (auto prepared = s.prepare_boundary(s.eof, pending); !prepared)
            return s.fail(std::move(prepared.error()));
    }
    // Resolve both partial edges together, never looking up a fully replaced middle page.
    // Clip the old image at EOF, not EOA, just as resolve does for a single edge.
    session_impl_t::bytes_t edges;
    bool                    inherited[3]{};
    const auto              first = g.page_of(addr);
    const auto              last  = g.page_of(range->end - 1);
    if (is_scoped(s.config.map_policy) && g.offset_of(addr) && g.offset_of(range->end) && last > first &&
        last - first <= 2 && last * g.size() < s.eof && s.store.allows_scoped_writer_gap()) {
        const auto start = addr - g.offset_of(addr);
        edges.resize((last - first + 1) * g.size());
        const auto                   visible = std::min<std::uint64_t>(edges.size(), s.eof - start);
        std::optional<std::uint64_t> overwritten;
        if (last - first == 2)
            overwritten = first + 1;
        if (auto read = read_scoped_writer(s, start, std::span(edges).first(visible), overwritten, inherited);
            !read)
            return s.fail(std::move(read.error()));
    }
    while (!in.empty()) {
        const auto              page   = g.page_of(addr);
        const auto              offset = g.offset_of(addr);
        const auto              n      = g.piece_len(offset, in.size());
        session_impl_t::bytes_t bytes(g.size());
        bool                    reuse = false;
        if (n != g.size()) {
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
            bool native = false;
#endif
            if (!edges.empty()) {
                std::ranges::copy(std::span(edges).subspan((page - first) * g.size(), g.size()),
                                  bytes.begin());
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
                native = inherited[page - first];
#endif
            }
            else {
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
                if (auto read = s.resolve(addr - offset, bytes, nullptr, &native); !read)
#else
                if (auto read = s.resolve(addr - offset, bytes); !read)
#endif
                    return s.fail(std::move(read.error()));
            }
            // Only the patch can change this staged page. Zeros synthesized past EOF
            // are not evidence of a match, and full replacements never read the old page.
            reuse = addr + n <= s.eof && s.staged.contains(page) &&
                    std::ranges::equal(in.first(n), std::span(bytes).subspan(offset, n));
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
            // Parent reuse is decided at flush. Keep the verified parent page from this resolution,
            // only for a clean, unmasked page entirely below EOF (no hidden slack).
            if (!reuse && native && !s.dirty.contains(page) && !pending.contains(page) &&
                !s.staged.contains(page) && page < s.mask_from && (page + 1) * g.size() <= s.eof)
                saved.emplace_hint(saved.end(), page, bytes);
#endif
        }
        if (!reuse) {
            std::ranges::copy(in.first(n), bytes.begin() + offset);
            pending.emplace_hint(pending.end(), page, std::move(bytes));
        }
        addr += n;
        in = in.subspan(n);
    }
    s.install(pending);
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    s.originals.merge(saved);
#endif
    s.eof = std::max(s.eof, range->end);
    return {};
}

eresult_t<void>
session_t::truncate()
{
    auto &s = *impl_;
    OBJSTORE_HT_CALL(s, "truncate", s.eoa, OBJSTORE_HT_NONE);
    if (auto allowed = s.writable(); !allowed)
        return allowed;
    if (s.eoa == s.eof)
        return {};
    session_impl_t::pages_t pending;
    if (auto prepared = s.prepare_boundary(std::min(s.eoa, s.eof), pending); !prepared)
        return s.fail(std::move(prepared.error()));
    if (s.eoa < s.eof) {
        const auto cutoff = s.geometry.ceil_page(s.eoa);
        s.dirty.erase(s.dirty.lower_bound(cutoff), s.dirty.end());
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
        s.originals.erase(s.originals.lower_bound(cutoff), s.originals.end());
#endif
        s.staged.erase(s.staged.lower_bound(cutoff), s.staged.end());
        s.mask_from  = std::min(s.mask_from, cutoff);
        s.base_limit = std::min(s.base_limit, s.eoa);
    }
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    // A boundary page is rewritten with a zeroed suffix and no longer matches its parent.
    for (const auto &entry : pending)
        s.originals.erase(entry.first);
#endif
    s.install(pending);
    s.eof = s.eoa;
    return {};
}

eresult_t<void>
session_t::flush()
{
    auto &s = *impl_;
    OBJSTORE_HT_CALL(s, "flush", OBJSTORE_HT_NONE, OBJSTORE_HT_NONE);
    if (auto allowed = s.writable(); !allowed)
        return allowed;
    return s.stage_packs();
}

namespace {
// Keep the exact trailer of the bytes sent to the store. Never fetch a staged pack
// or compute a second set of page checksums to construct a leaf.
result_t<write_object_result_t>
upload_pack(object_store_t &store, std::uint8_t log2, std::span<const std::byte> payload,
            std::shared_ptr<const leaf_pack_t> &pack, bool scoped)
{
    auto encoded = encode_pack(log2, payload);
    if (!encoded)
        return std::unexpected(std::move(encoded.error()));
    auto digest = sha256(*encoded);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    auto metadata = leaf_pack_from_encoded(*digest, *encoded, scoped);
    if (!metadata)
        return std::unexpected(std::move(metadata.error()));
    if (*metadata)
        pack = std::make_shared<const leaf_pack_t>(std::move(**metadata));
    auto id      = format_hex64(*digest);
    auto receipt = store.put_immutable(immutable_kind_t::pack, id, *encoded);
    if (!receipt)
        return std::unexpected(std::move(receipt.error()));
    if (receipt->key != "packs/" + id || receipt->size != encoded->size() || receipt->sha256 != *digest)
        return std::unexpected(error_t{errc_t::corrupt, "immutable upload receipt mismatch"});
    return write_object_result_t{*digest, std::move(id), std::move(*receipt), encoded->size()};
}
} // namespace

eresult_t<sha256_t>
staged_writer_t::pack(object_store_t &store, staged_ledger_t &ledger, std::uint8_t log2,
                      std::span<const std::byte> payload, std::shared_ptr<const leaf_pack_t> &metadata,
                      bool scoped)
{
    return finish(store, &ledger, immutable_kind_t::pack,
                  upload_pack(store, log2, payload, metadata, scoped));
}

eresult_t<void>
session_impl_t::stage_packs()
{
    auto                   &s = *this;
    session_impl_t::bytes_t payload;
#ifdef OBJSTORE_EXPERIMENTAL_PARENT_REUSE
    // A dirty page that is byte-identical to its verified parent page, still unmasked and wholly
    // below EOF, keeps the parent mapping. No read, no pack: the original is already in memory.
    for (const auto &[page, original] : s.originals) {
        const auto dirty = s.dirty.find(page);
        if (dirty != s.dirty.end() && page < s.mask_from && (page + 1) * s.geometry.size() <= s.eof &&
            dirty->second == original)
            s.dirty.erase(dirty);
    }
    s.originals.clear();
#endif
    while (!s.dirty.empty()) {
        const auto count = std::min(s.pack_capacity, s.dirty.size());
        if (count > payload.max_size() / s.geometry.size())
            return s.fail(argument_error(reason_t::overflow));
        payload.clear();
        payload.reserve(count * s.geometry.size());
        session_impl_t::slots_t group;
        auto                    it = s.dirty.begin();
        for (std::size_t i = 0; i < count; ++i, ++it) {
            auto offset = pack_page_offset(s.geometry, i);
            if (!offset)
                return s.fail(argument_error(offset.error()));
            group.emplace_hint(group.end(), it->first, radix_slot_t{{slot_kind_t::page, {}, *offset}, {}});
            payload.insert(payload.end(), it->second.begin(), it->second.end());
        }
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        if (auto observer = dynamic_cast<stage_observer_t *>(&s.store)) {
            observer->begin_pack();
            for (const auto &[page, slot] : group)
                observer->slice(page, slot.byte_offset, s.geometry.size());
        }
#endif
        // M2 allows further flushes for inspection after a sticky failure. Validate
        // them independently; never clear or reuse a vetoed publication ledger.
        std::shared_ptr<const leaf_pack_t> pack;
        staged_ledger_t                    discarded;
        auto written = staged_writer_t::pack(s.store, s.sticky ? discarded : s.ledger, s.geometry.log2(),
                                             payload, pack, is_scoped(s.config.map_policy));
        if (!written)
            return s.fail(std::move(written.error()));
        for (auto &[page, slot] : group) {
            slot.object_id = *written;
            slot.pack      = pack;
        }
        s.dirty.erase(s.dirty.begin(), it);
        s.staged.merge(group);
        ++s.packs_uploaded;
    }
    return {};
}

} // namespace objstore
