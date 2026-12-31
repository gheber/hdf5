#include "radix.hpp"

#include <algorithm>
#include <bit>
#include <mutex>
#include <type_traits>
#include <utility>

#include "publication.hpp"
#include "../store/head_trace.hpp"
#ifdef OBJSTORE_LIVE_S3_SLOTS
#include "../store/node_bundle.hpp"
#endif

namespace objstore {
namespace {

bool
is_extent(slot_kind_t kind)
{
    return kind == slot_kind_t::native_extent || kind == slot_kind_t::external_extent;
}

// A full level-one group of sorted unique edits covers every logical page.
// Only final replacements participate, never inherited neighbours.
bool
contiguous(std::span<const radix_edit_t> group)
{
    if (group.size() != k_node_fanout_m1)
        return false;
    const auto &first = group.front().slot;
    for (std::size_t i = 1; i < group.size(); ++i) {
        const auto &slot = group[i].slot;
        if (slot.kind != first.kind || slot.object_id != first.object_id ||
            slot.byte_offset < first.byte_offset ||
            slot.byte_offset - first.byte_offset != (i << k_extent_page_log2))
            return false;
    }
    return true;
}

bool
valid_root(const radix_root_t &root)
{
    return root.height <= k_max_tree_height && (root.height == 0) == is_all_zero(root.root_node_id);
}

std::unexpected<engine_error_t>
corrupt(const char *message)
{
    return std::unexpected(engine_error_t{errc_t::corrupt, reason_t::none, message});
}

// An immutable directory can occur at different prefixes. Check each path, even on cache hits.
eresult_t<void>
validate_directory(const node_t &node, std::uint64_t prefix, std::uint64_t pages)
{
    for (std::uint64_t i = 0; i < node.slots.size(); ++i) {
        if (node.slots[i].kind == slot_kind_t::empty)
            continue;
        if (node.slots[i].kind != slot_kind_t::child)
            return corrupt("invalid scoped child");
        if ((prefix | (i << (8 * node.level))) >= pages)
            return corrupt("scoped child beyond EOF");
    }
    return {};
}

// Stage only new claims. A late conflict or out-of-range slot must not poison another lookup.
eresult_t<void>
validate_scoped(scoped_claims_t &claims, std::uint64_t base, std::uint64_t pages, const auto &leaf)
{
    scoped_claims_t pending;
    for (std::size_t i = 0; i < leaf.size(); ++i) {
        const auto *m = [&]() -> const scoped_mapping_t * {
            if constexpr (std::is_same_v<std::remove_cvref_t<decltype(leaf[i])>, scoped_mapping_t>)
                return &leaf[i];
            else
                return leaf[i] ? &*leaf[i] : nullptr;
        }();
        if (!m)
            continue;
        if (base + i >= pages)
            return corrupt("scoped mapping beyond EOF");
        if (auto it = claims.find(m->id); it != claims.end()) {
            const auto &known = it->second;
            if (known.pages != m->pages)
                return corrupt("conflicting scoped pack claims");
            if (auto crc = known.checksums.find(m->ordinal); crc != known.checksums.end()) {
                if (crc->second != m->crc)
                    return corrupt("conflicting scoped pack claims");
                continue;
            }
        }
        auto &claim = pending.try_emplace(m->id, m->pages).first->second;
        if (claim.pages != m->pages ||
            claim.checksums.try_emplace(m->ordinal, m->crc).first->second != m->crc)
            return corrupt("conflicting scoped pack claims");
    }
    claims.merge(pending);
    for (auto &[id, claim] : pending) // Additional ordinals in previously encountered packs.
        claims.at(id).checksums.merge(claim.checksums);
    return {};
}

// read_pack verifies the content ID and physical CRCs. Compare every ordinal,
// including unmapped pages, before switching authority to physical metadata.
eresult_t<void>
verify_downgrade(object_store_t &store, const leaf_pack_t &pack)
{
    auto physical = read_pack(store, format_hex64(pack.id));
    if (!physical)
        return std::unexpected(
            engine_error_t{physical.error().code, reason_t::none, physical.error().message});
    if (physical->header.page_log2 != pack.header.page_log2 ||
        physical->header.page_count != pack.header.page_count)
        return corrupt("inherited pack geometry mismatch");
    const auto stride = std::size_t{1} << pack.header.page_log2;
    for (std::size_t i = 0; i < pack.header.page_count; ++i) {
        const auto crc = crc32c(std::span(physical->pages).subspan(i * stride, stride));
        for (unsigned j = 0; j < 4; ++j)
            if (pack.crcs[4 * i + j] != static_cast<std::byte>(crc >> (8 * j)))
                return corrupt("inherited pack checksum mismatch");
    }
    return {};
}

std::unexpected<engine_error_t>
invalid(const char *message)
{
    return std::unexpected(engine_error_t{errc_t::invalid_argument, reason_t::none, message});
}

template <class Key>
void
admit(std::map<Key, std::shared_ptr<const node_object_t>> &cache, std::deque<Key> &fifo, std::size_t capacity,
      const Key &key, const std::shared_ptr<const node_object_t> &node)
{
    if (!capacity)
        return;
    auto [entry, inserted] = cache.emplace(key, node);
    if (!inserted) // Concurrent cold reads may finish in either order.
        return;
    try {
        fifo.push_back(key);
    }
    catch (...) {
        cache.erase(entry);
        throw;
    }
    if (cache.size() > capacity) {
        cache.erase(fifo.front());
        fifo.pop_front();
    }
}

} // namespace

struct node_cache_t::impl_t {
    // Extent decoding depends on page size. Binding checks run again on every shared hit.
    using key_t = std::pair<sha256_t, std::uint8_t>;
    explicit impl_t(std::size_t max_nodes) : capacity(max_nodes)
    {
    }

    const std::size_t                                     capacity;
    std::mutex                                            mutex;
    std::map<key_t, std::shared_ptr<const node_object_t>> nodes;
    std::deque<key_t>                                     fifo;
};

node_cache_t::node_cache_t(object_store_t &store, std::size_t max_nodes)
    : store_(store), impl_(std::make_unique<impl_t>(max_nodes))
{
}

node_cache_t::~node_cache_t() = default;

bool
radix_t::valid_page(const node_slot_t &slot) const
{
    if (is_all_zero(slot.object_id))
        return false;
    const auto offset = slot.byte_offset;
    if (slot.kind == slot_kind_t::external_page)
        return binding_ && slot.object_id == binding_->id && offset >= 40 && offset <= binding_->size &&
               geometry_.size() <= binding_->size - offset;
    return slot.kind == slot_kind_t::page && offset >= k_pack_header_bytes &&
           offset <= k_pack_header_bytes + k_max_pack_payload_bytes - geometry_.size() &&
           (offset - k_pack_header_bytes) % geometry_.size() == 0;
}

eresult_t<void>
radix_t::validate(const node_t &node, std::uint8_t level) const
{
    if (node.level != level)
        return corrupt("unexpected radix node level");

    // The domain is a power of two. Ancestors have checked all higher digits, so this check is
    // independent of the path and remains valid in the cache for this geometry.
    bool occupied = false;
    for (std::uint64_t i = 0; i < node.slots.size(); ++i) {
        const auto &slot = node.slots[i];
        if (slot.kind == slot_kind_t::empty)
            continue;
        occupied = true;
        if ((i << (8 * level)) >= geometry_.page_limit())
            return corrupt("radix prefix outside page domain");
        if (level == 0 && !valid_page(slot))
            return corrupt("invalid radix page binding or offset");
        if (slot.kind == slot_kind_t::external_extent &&
            (!binding_ || slot.object_id != binding_->id || slot.byte_offset > binding_->size ||
             k_extent_bytes > binding_->size - slot.byte_offset))
            return corrupt("invalid radix extent binding or offset");
    }

    // An empty subtree has no node object in a committed tree.
    if (!occupied)
        return corrupt("empty committed radix node");
    return {};
}

const index_stats_t *
radix_t::index_stats(std::size_t scoped_nodes, std::uint64_t scoped_bytes) const noexcept
{
    if (!observations_)
        return nullptr;
    // Snapshot the private FIFO and the session's resident scoped leaves.
    auto &stats = observations_->stats;
    stats.cache_nodes.fill(0);
    stats.cache_bytes.fill(0);
    stats.cache_nodes[0] = scoped_nodes + !dense_.empty();
    stats.cache_bytes[0] = scoped_bytes + dense_bytes_;
    for (const auto &[id, entry] : cache_) {
        ++stats.cache_nodes[entry->node.level];
        stats.cache_bytes[entry->node.level] += entry->encoded_size;
    }
#ifdef OBJSTORE_LIVE_S3_SLOTS
    if (bundle_) {
        ++stats.cache_nodes[1];
        stats.cache_bytes[1] += bundle_->encoded_size;
    }
#endif
    return &stats;
}

void
radix_t::observations_t::finish(std::uint64_t page, unsigned depth, const node_t *terminal,
                                const scoped_leaf_t *scoped, std::size_t dense_pages) noexcept
{
    ++stats.fetch_depth[depth];
    const auto region = page / k_node_fanout_m1;
    if (stats.regions_truncated)
        return;
    if (regions.size() == index_stats_t::region_limit) {
        stats.regions_truncated = !regions.contains(region);
        return;
    }
    try {
        if (!regions.insert(region).second)
            return;
    }
    catch (const std::bad_alloc &) {
        stats.regions_truncated = true;
        return;
    }
    ++stats.distinct_regions;
    // A hole in a leaf still tells us the occupancy of the entire leaf. An absent
    // ancestor proves zero occupancy without descending or probing any sibling.
    std::size_t mapped = 0;
    if (dense_pages)
        mapped = std::min<std::size_t>(k_node_fanout_m1, dense_pages - region * k_node_fanout_m1);
    else if (scoped)
        mapped = std::ranges::count_if(*scoped, [](const auto &slot) { return slot.has_value(); });
    else if (terminal && !terminal->level)
        mapped = std::ranges::count_if(terminal->slots,
                                       [](const auto &slot) { return slot.kind != slot_kind_t::empty; });
    else if (terminal && terminal->level == 1 && is_extent(terminal->slots[region % k_node_fanout_m1].kind)) {
        mapped = k_node_fanout_m1;
        ++stats.extent_regions;
    }
    ++stats.mapped_pages[mapped];
}

// Only this path reads a standalone node. Rebuild also probes replacement ids outside load().
result_t<node_object_t>
radix_t::fetch(const sha256_t &id, std::uint8_t level, unsigned *depth)
{
    auto object = read_node_object(store_, format_hex64(id), geometry_.log2());
    if (observations_) {
        auto      &stats = observations_->stats;
        const auto bytes = object ? object->encoded_size : 0;
        ++stats.store_reads[level];
        stats.store_bytes[level] += bytes;
        if (depth)
            ++*depth;
        else {
            ++stats.rebuild_reads[level];
            stats.rebuild_bytes[level] += bytes;
        }
    }
    return object;
}

eresult_t<radix_t::node_ptr_t>
radix_t::load(const sha256_t &id, std::uint8_t level, node_cache_t *shared, unsigned *depth)
{
    if (observations_)
        ++observations_->stats.lookups[level];
    if (auto found = cache_.find(id); found != cache_.end()) {
        if (found->second->node.level != level)
            return corrupt("unexpected radix node level");
        return found->second;
    }

    if (observations_)
        ++observations_->stats.misses[level];
    const auto key  = std::pair{id, geometry_.log2()};
    auto      *pool = shared ? shared->impl_.get() : nullptr;
    node_ptr_t ptr;
    if (pool) {
        std::lock_guard lock(pool->mutex);
        if (auto it = pool->nodes.find(key); it != pool->nodes.end())
            ptr = it->second;
    }
    if (ptr) {
        // Pin the immutable value, not the lock, across store calls. A late failure must
        // not discard a replacement installed after this entry was evicted.
        auto evict = [&] {
            std::lock_guard lock(pool->mutex);
            auto            it = pool->nodes.find(key);
            if (it != pool->nodes.end() && it->second == ptr) {
                pool->nodes.erase(it);
                std::erase(pool->fifo, key);
            }
        };
        OBJSTORE_HT_STAT(OBJSTORE_HT_NO_IDS, "node_revalidate", std::string_view{}, ptr->encoded_size);
        auto meta = store_.stat_immutable(immutable_kind_t::node, format_hex64(id));
        if (!meta || meta->size != ptr->encoded_size) {
            evict();
            if (!meta)
                return std::unexpected(
                    engine_error_t{meta.error().code, reason_t::none, meta.error().message});
            if (meta->size < ptr->encoded_size)
                return std::unexpected(engine_error_t{
                    errc_t::short_object, reason_t::none,
                    meta->size < k_node_header_bytes ? "short node header" : "object shorter than expected"});
            return corrupt("object longer than expected");
        }
        if (auto checked = validate(ptr->node, level); !checked) {
            evict();
            return std::unexpected(checked.error());
        }
        if (observations_) {
            ++observations_->stats.shared_hits[level];
            observations_->stats.shared_bytes[level] += ptr->encoded_size;
        }
    }
    else {
        auto object = fetch(id, level, depth);
        if (!object)
            return std::unexpected(
                engine_error_t{object.error().code, reason_t::none, object.error().message});
        if (auto checked = validate(object->node, level); !checked)
            return std::unexpected(checked.error());
        ptr = std::make_shared<const node_object_t>(std::move(*object));
        if (pool) {
            std::lock_guard lock(pool->mutex);
            admit(pool->nodes, pool->fifo, pool->capacity, key, ptr);
        }
    }
    admit(cache_, fifo_, capacity_, id, ptr);
    return ptr;
}

eresult_t<std::optional<radix_slot_t>>
radix_t::lookup(radix_root_t root, std::uint64_t page, node_cache_t *shared)
{
    if (shared && &shared->store_ != &store_)
        return invalid("node cache belongs to another store");
    if (!valid_root(root))
        return corrupt("invalid radix root");
    if (page >= geometry_.page_limit())
        return invalid("page outside radix domain");
    unsigned depth = 0;
#ifdef OBJSTORE_LIVE_S3_SLOTS
    if (root.height && uses_node_bundle(store_)) {
        if (shared)
            return invalid("shared bundle cache unsupported");
        depth       = !bundle_ || bundle_id_ != root.root_node_id;
        auto loaded = load_bundle(root, false);
        if (!loaded)
            return std::unexpected(std::move(loaded.error()));
        const auto &leaves = (*loaded)->leaves;
        const auto  region = page / k_node_fanout_m1;
        auto        it     = region < k_bundle_leaves ? leaves.find(region) : leaves.end();
        const auto *leaf   = it == leaves.end() ? nullptr : &it->second.node;
        if (observations_)
            observations_->finish(page, depth, leaf);
        if (!leaf || leaf->slots[page % k_node_fanout_m1].kind == slot_kind_t::empty)
            return std::nullopt;
        const auto &slot = leaf->slots[page % k_node_fanout_m1];
        auto        pack = std::ranges::find(leaf->packs, slot.object_id, &leaf_pack_t::id);
        if (pack == leaf->packs.end())
            return corrupt("missing bundle pack");
        return radix_slot_t{slot, std::shared_ptr<const leaf_pack_t>(*loaded, &*pack)};
    }
#endif
    if (!root.height || (root.height < k_max_tree_height && (page >> (8 * root.height)))) {
        if (observations_)
            observations_->finish(page, depth, nullptr);
        return std::nullopt;
    }

    auto id    = root.root_node_id;
    auto level = root.height;
    for (;;) {
        --level;
        auto object = load(id, level, shared, &depth);
        if (!object)
            return std::unexpected(object.error());
        const auto &slot = (*object)->node.slots[(page >> (8 * level)) & 255];
        if (observations_ && slot.kind != slot_kind_t::child)
            observations_->finish(page, depth, &(*object)->node);
        if (slot.kind == slot_kind_t::empty)
            return std::nullopt;
        if (slot.kind != slot_kind_t::child) {
            radix_slot_t result{slot, {}};
            const auto  &packs = (*object)->node.packs;
            if (!packs.empty()) {
                auto it = std::ranges::find(packs, slot.object_id, &leaf_pack_t::id);
                if (it == packs.end())
                    return corrupt("missing leaf pack");
                result.pack = std::shared_ptr<const leaf_pack_t>(*object, &*it);
            }
            return result;
        }
        id = slot.object_id;
    }
}

eresult_t<std::optional<sha256_t>>
radix_t::scoped_leaf(radix_root_t root, std::uint64_t page, std::uint64_t pinned_pages, unsigned &depth)
{
    if (!valid_root(root) || !root.height || root.height > k_max_scoped_height ||
        geometry_.log2() != k_extent_page_log2 || binding_)
        return corrupt("invalid scoped root");
    if (pinned_pages > geometry_.page_limit() || page >= pinned_pages || (page >> (8 * root.height)))
        return invalid("page outside scoped domain");
    auto id    = root.root_node_id;
    auto level = root.height;
    while (level > 1) {
        --level;
        auto object = load(id, level, nullptr, &depth);
        if (!object)
            return std::unexpected(object.error());
        const auto &node   = (*object)->node;
        const auto  prefix = (page >> (8 * (level + 1))) << (8 * (level + 1));
        if (auto checked = validate_directory(node, prefix, pinned_pages); !checked)
            return std::unexpected(std::move(checked.error()));
        const auto &slot = node.slots[(page >> (8 * level)) & 255];
        if (slot.kind == slot_kind_t::empty) {
            if (observations_)
                observations_->finish(page, depth, nullptr);
            return std::nullopt;
        }
        id = slot.object_id;
    }
    return id;
}

eresult_t<scoped_leaf_t>
radix_t::fetch_scoped(const sha256_t &id, std::uint64_t base, std::uint64_t pages, scoped_claims_t &claims,
                      std::size_t &size, bool rebuilding)
{
    auto wire = store_.get_immutable(immutable_kind_t::node, format_hex64(id), k_max_node_bytes);
    auto leaf =
        wire ? decode_scoped_leaf(*wire, &id) : result_t<scoped_leaf_t>{std::unexpected(wire.error())};
    size = leaf ? wire->size() : 0;
    if (observations_) {
        auto &stats = observations_->stats;
        ++stats.lookups[0];
        ++stats.misses[0];
        ++stats.store_reads[0];
        stats.store_bytes[0] += size;
        if (rebuilding) {
            ++stats.rebuild_reads[0];
            stats.rebuild_bytes[0] += size;
        }
    }
    if (!leaf)
        return std::unexpected(engine_error_t{leaf.error().code, reason_t::none, leaf.error().message});
    if (auto checked = validate_scoped(claims, base, pages, *leaf); !checked)
        return std::unexpected(std::move(checked.error()));
    return std::move(*leaf);
}

void
radix_t::finish_scoped(std::uint64_t page, unsigned depth, const scoped_leaf_t &leaf) noexcept
{
    if (!observations_)
        return;
    if (!depth) // A cached leaf bypasses the directory and the store.
        ++observations_->stats.lookups[0];
    observations_->finish(page, depth, nullptr, &leaf);
}

eresult_t<dense_root_t>
radix_t::fetch_dense(const sha256_t &id, std::uint64_t pages, scoped_claims_t &claims, std::size_t &size,
                     bool rebuilding)
{
    auto wire = store_.get_immutable(immutable_kind_t::node, format_hex64(id), k_max_node_bytes);
    auto root =
        wire ? decode_dense_root(*wire, id, pages) : result_t<dense_root_t>{std::unexpected(wire.error())};
    size = root ? wire->size() : 0;
    if (observations_) {
        auto &stats = observations_->stats;
        ++stats.lookups[0];
        ++stats.misses[0];
        ++stats.store_reads[0];
        stats.store_bytes[0] += size;
        if (rebuilding) {
            ++stats.rebuild_reads[0];
            stats.rebuild_bytes[0] += size;
        }
    }
    if (!root)
        return std::unexpected(engine_error_t{root.error().code, reason_t::none, root.error().message});
    if (auto checked = validate_scoped(claims, 0, pages, *root); !checked)
        return std::unexpected(std::move(checked.error()));
    return std::move(*root);
}

eresult_t<scoped_mapping_t>
radix_t::lookup_dense(const sha256_t &id, std::uint64_t page, std::uint64_t pages, scoped_claims_t &claims)
{
    if (page >= pages)
        return invalid("page outside dense root");
    if (dense_id_ == id && dense_.size() == pages) {
        if (observations_) {
            ++observations_->stats.lookups[0];
            observations_->finish(page, 0, nullptr, nullptr, pages);
        }
        return dense_[page];
    }
    std::size_t size;
    auto        loaded = fetch_dense(id, pages, claims, size, false);
    if (!loaded)
        return std::unexpected(std::move(loaded.error()));
    if (observations_)
        observations_->finish(page, 1, nullptr, nullptr, pages);
    auto mapping = (*loaded)[page];
    if (capacity_) {
        dense_       = std::move(*loaded);
        dense_id_    = id;
        dense_bytes_ = size;
    }
    return mapping;
}

// Rebuild has already checked alignment and the native page geometry.
static eresult_t<scoped_mapping_t>
staged_mapping(const radix_edit_t &edit)
{
    const auto *pack    = edit.pack;
    const auto  ordinal = (edit.slot.byte_offset - k_pack_header_bytes) >> k_extent_page_log2;
    if (!pack || pack->id != edit.slot.object_id || pack->header.page_log2 != k_extent_page_log2 ||
        pack->header.page_count > (k_max_pack_payload_bytes >> k_extent_page_log2) ||
        ordinal >= pack->header.page_count || pack->crcs.size() != 4ULL * pack->header.page_count)
        return invalid("invalid staged scoped pack metadata");
    std::uint32_t crc = 0;
    for (unsigned j = 0; j < 4; ++j)
        crc |= std::to_integer<std::uint32_t>(pack->crcs[4 * ordinal + j]) << (8 * j);
    return scoped_mapping_t{pack->id, pack->header.page_count, static_cast<std::uint32_t>(ordinal), crc};
}

eresult_t<radix_root_t>
radix_t::rebuild_dense(radix_root_t root, std::uint64_t mask_from, std::span<const radix_edit_t> edits,
                       staged_ledger_t &ledger, const scoped_rebuild_t &bounds)
{
    dense_root_t inherited;
    std::size_t  size = 0;
    if (root.dense_root) {
        // A warm lookup is not proof of the stored bytes at publication time.
        auto old = fetch_dense(root.root_node_id, bounds.pinned_pages, bounds.claims, size, true);
        if (!old)
            return std::unexpected(std::move(old.error()));
        inherited = std::move(*old);
        inherited.resize(mask_from);
    }
    const auto pages = bounds.final_pages;
    if (!pages)
        return radix_root_t{};
    if (pages <= k_max_dense_pages) {
        auto candidate = inherited;
        for (const auto &edit : edits) {
            if (edit.page > candidate.size())
                break; // Sorted edits cannot fill this gap later.
            auto mapping = staged_mapping(edit);
            if (!mapping)
                return std::unexpected(std::move(mapping.error()));
            if (edit.page == candidate.size())
                candidate.push_back(*mapping);
            else
                candidate[edit.page] = *mapping;
        }
        if (candidate.size() == pages) {
            if (auto checked = validate_scoped(bounds.claims, 0, pages, candidate); !checked)
                return std::unexpected(std::move(checked.error()));
            auto encoded = encode_dense_root(candidate);
            if (!encoded)
                return std::unexpected(
                    engine_error_t{encoded.error().code, reason_t::none, encoded.error().message});
            if (*encoded) {
                auto digest = sha256(**encoded);
                if (!digest)
                    return std::unexpected(
                        engine_error_t{digest.error().code, reason_t::none, digest.error().message});
                if (root.dense_root && *digest == root.root_node_id) {
                    auto kept = ledger.record_reuse(store_, immutable_kind_t::node, *digest, size);
                    if (!kept)
                        return std::unexpected(staged_writer_t::upload_error(std::move(kept.error())));
                    return root;
                }
                auto written = staged_writer_t::dense_root(store_, ledger, std::move(**encoded),
                                                           observations_ ? &observations_->stats : nullptr);
                if (!written)
                    return std::unexpected(std::move(written.error()));
                return radix_root_t{*written, 1, true};
            }
        }
    }
    // Expand just the retained prefix as virtual leaves; edits overlay it in the ordinary v3 writer.
    const scoped_rebuild_t fallback{bounds.pinned_pages, pages, bounds.claims, inherited};
    const auto             height = static_cast<std::uint8_t>((std::bit_width((pages - 1) | 1ULL) + 7) / 8);
    return copy_path({}, height, 0, mask_from, edits, &ledger, map_policy_t::scoped, true, &fallback);
}

eresult_t<radix_root_t>
radix_t::rebuild(radix_root_t root, std::uint64_t mask_from, std::span<const radix_edit_t> edits,
                 staged_ledger_t *ledger, map_policy_t policy, const scoped_rebuild_t *scoped)
{
    if (!valid_root(root))
        return corrupt("invalid radix root");
    if (mask_from > geometry_.page_limit())
        return invalid("mask outside radix domain");
    for (std::size_t i = 0; i < edits.size(); ++i) {
        const auto &edit = edits[i];
        if (edit.page >= geometry_.page_limit() || (i && edits[i - 1].page >= edit.page))
            return invalid("expected sorted unique radix page slots");
        if (!valid_page(edit.slot)) {
            if (edit.slot.kind == slot_kind_t::external_page)
                return corrupt("invalid external page binding or offset");
            return invalid("invalid radix page slot");
        }
    }

#ifdef OBJSTORE_LIVE_S3_SLOTS
    if (uses_node_bundle(store_)) {
        if (!ledger || policy != map_policy_t::fixed || binding_ || geometry_.log2() != k_extent_page_log2)
            return invalid("bundle requires journaled native fixed 4 KiB pages");
        return rebuild_bundle(root, mask_from, edits, *ledger);
    }
#endif
    auto height = root.height;
    if (is_scoped(policy) != (scoped != nullptr) ||
        (root.dense_root && (policy != map_policy_t::scoped_adaptive || root.height != 1)))
        return invalid("missing or unexpected scoped rebuild bounds");
    if (scoped) {
        const auto pages = scoped->final_pages;
        if (binding_ || geometry_.log2() != k_extent_page_log2 || !ledger ||
            root.height > k_max_scoped_height || scoped->pinned_pages > geometry_.page_limit() ||
            pages > geometry_.page_limit() || mask_from > std::min(pages, scoped->pinned_pages) ||
            (!edits.empty() && edits.back().page >= pages))
            return invalid("invalid scoped mapping bounds");
        // A populated v3 tree stays a tree, even if later edits would fit one object.
        if (policy == map_policy_t::scoped_adaptive && (!root.height || root.dense_root))
            return rebuild_dense(root, mask_from, edits, *ledger, *scoped);
        if (!pages)
            return radix_root_t{};
        // Even trailing holes must be addressable by the v3 root. Shrink on the way down.
        height = std::max<std::uint8_t>(height, (std::bit_width((pages - 1) | 1ULL) + 7) / 8);
    }
    else if (!edits.empty()) {
        const auto bits = std::bit_width(edits.back().page | 1ULL); // Page zero also needs one leaf.
        height          = std::max<std::uint8_t>(height, (bits + 7) / 8);
    }
    if (geometry_.log2() != k_extent_page_log2)
        policy = map_policy_t::fixed;
    if (height == 1 && policy == map_policy_t::hybrid && edits.size() == k_node_fanout_m1)
        height = 2; // Try promotion before writing the first leaf.
    if (!height)
        return radix_root_t{};
    // Reuse an unchanged id on an edited path only after a verified read in this rebuild.
    // Start cold; copy_path still skips untouched and discarded subtrees.
    cache_.clear();
    fifo_.clear();
    return copy_path(root, height, 0, mask_from, edits, ledger, policy, true, scoped);
}

eresult_t<radix_root_t>
radix_t::copy_path(radix_root_t old, std::uint8_t height, std::uint64_t base, std::uint64_t mask_from,
                   std::span<const radix_edit_t> edits, staged_ledger_t *ledger, map_policy_t policy,
                   bool at_root, const scoped_rebuild_t *scoped, bool replacing, const node_slot_t *extent,
                   std::optional<write_object_result_t> *pending_sibling)
{
    const bool prefix = scoped && base < scoped->prefix.size();
    if (!prefix && edits.empty() && ((!old.height && !extent) || base >= mask_from))
        return radix_root_t{};

    // Rebuild a fully masked subtree from edits alone. Propagate the integrity check to
    // every replacement child: even an identical root id says nothing about missing leaves.
    if (base >= mask_from && old.height == height) {
        replacing = true;
        old       = {};
    }

    // With unchanged EOF the last partial subtree needs no trim. On growth, check the old
    // boundary against the pinned EOF before any previously hidden slots can become visible.
    if (edits.empty() && old.height == height && (scoped || !at_root || height == 1) &&
        ((scoped && mask_from == scoped->pinned_pages && mask_from == scoped->final_pages) ||
         (height < k_max_tree_height && mask_from - base >= (1ULL << (8 * height)))))
        return old;

    // The early full-keep return above inherits a subtree without staging it.
    auto reuse = [&](const sha256_t &id, std::uint64_t size) -> eresult_t<radix_root_t> {
        if (ledger) {
            auto recorded = ledger->record_reuse(store_, immutable_kind_t::node, id, size);
            if (!recorded)
                return std::unexpected(engine_error_t{recorded.error().code, reason_t::none,
                                                      std::move(recorded.error().message)});
        }
        return radix_root_t{id, height};
    };

    if (height == 1 && scoped) {
        scoped_leaf_t leaf{};
        if (prefix) {
            const auto count = std::min<std::size_t>(leaf.size(), scoped->prefix.size() - base);
            std::copy_n(scoped->prefix.begin() + base, count, leaf.begin());
        }
        std::size_t size    = 0;
        bool        changed = !old.height;
        if (old.height) {
            auto loaded =
                fetch_scoped(old.root_node_id, base, scoped->pinned_pages, scoped->claims, size, true);
            if (!loaded)
                return std::unexpected(std::move(loaded.error()));
            leaf = std::move(*loaded);
            for (auto i = mask_from - base; i < leaf.size(); ++i) {
                changed |= leaf[i].has_value();
                leaf[i].reset();
            }
        }
        for (const auto &edit : edits) {
            auto mapping = staged_mapping(edit);
            if (!mapping)
                return std::unexpected(std::move(mapping.error()));
            auto       &slot = leaf[edit.page - base];
            const auto &next = *mapping;
            changed |= slot != next;
            slot = next;
        }
        if (!changed)
            return reuse(old.root_node_id, size);
        if (std::ranges::none_of(leaf, [](const auto &m) { return m.has_value(); }))
            return radix_root_t{};
        if (auto checked = validate_scoped(scoped->claims, base, scoped->final_pages, leaf); !checked)
            return std::unexpected(std::move(checked.error()));
        if (replacing) {
            auto bytes = encode_scoped_leaf(leaf);
            if (!bytes)
                return std::unexpected(
                    engine_error_t{bytes.error().code, reason_t::none, bytes.error().message});
            auto id = sha256(*bytes);
            if (!id)
                return std::unexpected(engine_error_t{id.error().code, reason_t::none, id.error().message});
            auto existing = fetch_scoped(*id, base, scoped->final_pages, scoped->claims, size, true);
            if (existing)
                return reuse(*id, size);
            if (existing.error().code != errc_t::not_found)
                return std::unexpected(std::move(existing.error()));
        }
        auto written = staged_writer_t::scoped_leaf(store_, *ledger, leaf,
                                                    observations_ ? &observations_->stats : nullptr);
        if (!written)
            return std::unexpected(std::move(written.error()));
        return radix_root_t{*written, height};
    }

    node_t node;
    // At most one uploaded direct leaf child of this level-1 node waits here for its sibling.
    // It is flushed explicitly before this node is written. Error returns just drop it: no I/O
    // runs in a destructor, and the failed upload or pair has already vetoed the ledger.
    std::optional<write_object_result_t> pending;
    std::uint64_t                        inherited_size = 0;
    node.level                                          = height - 1;
    const bool inherited                                = old.height == height;
    if (inherited) {
        auto loaded = load(old.root_node_id, node.level, nullptr);
        if (!loaded)
            return std::unexpected(loaded.error());
        node           = (*loaded)->node;
        inherited_size = (*loaded)->encoded_size;
        if (scoped) {
            if (auto checked = validate_directory(node, base, scoped->pinned_pages); !checked)
                return std::unexpected(std::move(checked.error()));
        }
    }

    // Visit high digits first. When zero is the only surviving root digit, its child becomes
    // the root directly, before either a new wrapper or a soon-to-collapse node can be written.
    const auto leaf_edits = edits;
    const auto shift      = 8 * node.level;
    bool       changed = !inherited, occupied = false;
    bool       check_native = extent && extent->kind == slot_kind_t::native_extent;
    for (std::size_t i = node.slots.size(); i-- > 0;) {
        const auto start = base | (std::uint64_t{i} << shift);
        auto       split = edits.size();
        while (split && edits[split - 1].page >= start)
            --split;
        const auto group = edits.subspan(split);
        edits            = edits.first(split);

        auto       &slot = node.slots[i];
        node_slot_t next;
        if (!node.level) {
            if (!group.empty())
                next = group.front().slot;
            else if (start < mask_from && extent) {
                // load() checks sidecar bounds. Before inheriting even one native page,
                // check the original extent once, including any trimmed suffix.
                if (check_native) {
                    auto checked = check_pack_range(store_, format_hex64(extent->object_id),
                                                    extent->byte_offset, geometry_.size(), k_node_fanout_m1);
                    if (!checked)
                        return std::unexpected(engine_error_t{checked.error().code, reason_t::none,
                                                              std::move(checked.error().message)});
                    check_native = false;
                }
                const auto kind = extent->kind == slot_kind_t::native_extent ? slot_kind_t::page
                                                                             : slot_kind_t::external_page;
                next            = {kind, extent->object_id, extent->byte_offset + i * geometry_.size()};
            }
            else if (start < mask_from)
                next = slot;
        }
        else if (node.level == 1 && policy == map_policy_t::hybrid && contiguous(group)) {
            next = group.front().slot;
            next.kind =
                next.kind == slot_kind_t::page ? slot_kind_t::native_extent : slot_kind_t::external_extent;
        }
        else if (is_extent(slot.kind) && group.empty() && start < mask_from &&
                 mask_from - start >= k_node_fanout_m1)
            next = slot;
        else {
            radix_root_t child;
            if (slot.kind == slot_kind_t::child)
                child = {slot.object_id, node.level};
            else if (i == 0 && !inherited)
                child = old; // Virtual growth: a shorter old tree lives under digit zero.
            const auto *source = is_extent(slot.kind) ? &slot : nullptr;
            if (!child.height && group.empty() && !source && !(prefix && start < scoped->prefix.size()))
                continue;
            const bool collapse =
                at_root && i == 0 && !occupied && (!scoped || scoped->final_pages <= (1ULL << shift));
            const bool pair = node.level == 1 && !collapse && ledger && store_.concurrent_sibling_heads();
            auto result     = copy_path(child, node.level, start, mask_from, group, ledger, policy, collapse,
                                        scoped, replacing, source, pair ? &pending : nullptr);
            if (!result || collapse)
                return result;
            if (result->height)
                next = {slot_kind_t::child, result->root_node_id, 0};
        }
        occupied |= next.kind != slot_kind_t::empty;
        changed |= slot.kind != next.kind || slot.object_id != next.object_id ||
                   slot.byte_offset != next.byte_offset;
        slot = next;
    }
    if (!occupied)
        return radix_root_t{};
    // The parent must not be recorded before its children.
    if (pending) {
        auto staged = ledger->record(store_, immutable_kind_t::node, pending->id, pending->encoded_size,
                                     pending->receipt);
        if (!staged)
            return std::unexpected(staged_writer_t::upload_error(std::move(staged.error())));
    }
    if (!node.level) {
        if (auto merged = merge_packs(node, leaf_edits); !merged)
            return std::unexpected(std::move(merged.error()));
    }
    // Identical mappings still require agreement with staged pack metadata.
    if (!changed)
        return reuse(old.root_node_id, inherited_size);
    if (replacing) {
        auto bytes = encode_node(node);
        if (!bytes)
            return std::unexpected(engine_error_t{bytes.error().code, reason_t::none, bytes.error().message});
        auto id = sha256(*bytes);
        if (!id)
            return std::unexpected(engine_error_t{id.error().code, reason_t::none, id.error().message});
        // M1 verifies the stored bytes against the candidate digest. A cache hit cannot.
        auto existing = fetch(*id, node.level, nullptr);
        if (existing)
            return reuse(*id, existing->encoded_size);
        const auto &error = existing.error();
        if (error.code != errc_t::not_found)
            return std::unexpected(engine_error_t{error.code, reason_t::none, error.message});
    }
    auto written = staged_writer_t::node(store_, ledger, node, pending_sibling,
                                         observations_ ? &observations_->stats : nullptr);
    if (!written)
        return std::unexpected(std::move(written.error()));
    return radix_root_t{*written, height};
}

eresult_t<void>
radix_t::merge_packs(node_t &node, std::span<const radix_edit_t> leaf_edits)
{
    {
        // Inherited entries came from the verified node. Drop dead packs before
        // merging staged tables, including after a suffix trim or full overwrite.
        std::erase_if(node.packs, [&](const leaf_pack_t &pack) {
            return std::ranges::find(node.slots, pack.id, &node_slot_t::object_id) == node.slots.end();
        });
        const auto  inherited_count = node.packs.size();
        std::size_t size            = k_node_header_bytes + 4;
        for (const auto &slot : node.slots)
            if (slot.kind != slot_kind_t::empty)
                size += 8;
        for (const auto &pack : node.packs)
            size += 40 + pack.crcs.size();
        for (const auto &edit : leaf_edits) {
            if (!edit.pack)
                continue;
            const auto &pack = *edit.pack;
            if (pack.id != edit.slot.object_id || pack.header.page_log2 != geometry_.log2())
                return invalid("inconsistent staged pack metadata");
            auto it = std::ranges::find(node.packs, pack.id, &leaf_pack_t::id);
            if (it != node.packs.end()) {
                if (it->table_digest != pack.table_digest || it->header.page_count != pack.header.page_count)
                    return corrupt("conflicting staged pack metadata");
                continue;
            }
            size += 40 + pack.crcs.size();
            if (size > k_max_node_bytes)
                break;
            node.packs.push_back(pack);
        }
        auto missing = [&](const node_slot_t &slot) {
            return slot.kind != slot_kind_t::empty &&
                   (slot.kind != slot_kind_t::page ||
                    std::ranges::find(node.packs, slot.object_id, &leaf_pack_t::id) == node.packs.end());
        };
        if (size > k_max_node_bytes || (!node.packs.empty() && std::ranges::any_of(node.slots, missing))) {
            for (const auto &pack : std::span(node.packs).first(inherited_count))
                if (auto checked = verify_downgrade(store_, pack); !checked)
                    return std::unexpected(std::move(checked.error()));
            node.packs.clear();
        }
    }
    return {};
}

#ifdef OBJSTORE_LIVE_S3_SLOTS
eresult_t<std::shared_ptr<const node_bundle_t>>
radix_t::load_bundle(radix_root_t root, bool rebuilding)
{
    if (root.height != 2 || geometry_.log2() != k_extent_page_log2 || binding_)
        return corrupt("invalid bundle root geometry");
    if (observations_)
        ++observations_->stats.lookups[1];
    // As in copy_path, re-verify inherited bytes during the rebuild, even after a cache hit.
    if (!rebuilding && bundle_ && bundle_id_ == root.root_node_id)
        return bundle_;
    auto object = read_bundle(store_, root.root_node_id);
    if (observations_) {
        auto      &stats = observations_->stats;
        const auto bytes = object ? object->encoded_size : 0;
        ++stats.misses[1];
        ++stats.store_reads[1];
        stats.store_bytes[1] += bytes;
        if (rebuilding) {
            ++stats.rebuild_reads[1];
            stats.rebuild_bytes[1] += bytes;
        }
    }
    if (!object)
        return std::unexpected(engine_error_t{object.error().code, reason_t::none, object.error().message});
    for (const auto &[index, leaf] : object->leaves)
        if (auto checked = validate(leaf.node, 0); !checked)
            return std::unexpected(std::move(checked.error()));
    auto ptr = std::make_shared<const node_bundle_t>(std::move(*object));
    if (capacity_) {
        bundle_    = ptr;
        bundle_id_ = root.root_node_id;
    }
    return ptr;
}

eresult_t<radix_root_t>
radix_t::rebuild_bundle(radix_root_t root, std::uint64_t mask_from, std::span<const radix_edit_t> edits,
                        staged_ledger_t &ledger)
{
    if (!edits.empty() && edits.back().page >= k_bundle_leaves * k_node_fanout_m1)
        return invalid("edit outside bundle domain");
    node_bundle_t next;
    if (root.height) {
        auto inherited = load_bundle(root, true);
        if (!inherited)
            return std::unexpected(std::move(inherited.error()));
        next = **inherited;
    }
    for (unsigned index = 0; index < k_bundle_leaves; ++index) {
        const auto start = index * k_node_fanout_m1;
        const auto end   = start + k_node_fanout_m1;
        const auto split = std::ranges::lower_bound(edits, end, {}, &radix_edit_t::page);
        const auto group = edits.first(split - edits.begin());
        edits            = edits.subspan(group.size());
        if (group.empty() && (mask_from >= end || !next.leaves.contains(index)))
            continue; // Keep the inherited wire record exactly as verified.
        auto &leaf = next.leaves[index];
        auto &node = leaf.node;
        for (unsigned i = 0; i < node.slots.size(); ++i)
            if (start + i >= mask_from)
                node.slots[i] = {};
        for (const auto &edit : group) {
            if (!edit.pack)
                return invalid("bundle requires staged compact pack metadata");
            node.slots[edit.page - start] = edit.slot;
        }
        if (std::ranges::all_of(node.slots, [](const auto &s) { return s.kind == slot_kind_t::empty; })) {
            next.leaves.erase(index);
            continue;
        }
        if (auto merged = merge_packs(node, group); !merged)
            return std::unexpected(std::move(merged.error()));
        if (node.packs.empty())
            return invalid("bundle requires compact leaves");
        auto encoded = encode_node(node);
        if (!encoded)
            return std::unexpected(
                engine_error_t{encoded.error().code, reason_t::none, encoded.error().message});
        leaf.wire = std::move(*encoded);
    }
    if (next.leaves.empty())
        return radix_root_t{};
    auto written =
        staged_writer_t::bundle(store_, ledger, next, observations_ ? &observations_->stats : nullptr);
    if (!written)
        return std::unexpected(std::move(written.error()));
    return radix_root_t{*written, 2};
}

eresult_t<sha256_t>
staged_writer_t::bundle(object_store_t &store, staged_ledger_t &ledger, const node_bundle_t &bundle,
                        index_stats_t *stats)
{
    auto upload = write_bundle(store, bundle);
    if (stats && upload) {
        ++stats->rewritten_nodes[1];
        stats->serialized_bytes[1] += upload->encoded_size;
    }
    return finish(store, &ledger, immutable_kind_t::node, std::move(upload));
}
#endif

eresult_t<sha256_t>
staged_writer_t::dense_root(object_store_t &store, staged_ledger_t &ledger, std::vector<std::byte> bytes,
                            index_stats_t *stats)
{
    auto upload = write_dense_root(store, std::move(bytes));
    if (stats && upload) {
        ++stats->rewritten_nodes[0];
        stats->serialized_bytes[0] += upload->encoded_size;
    }
    return finish(store, &ledger, immutable_kind_t::node, std::move(upload));
}

eresult_t<sha256_t>
staged_writer_t::scoped_leaf(object_store_t &store, staged_ledger_t &ledger, const scoped_leaf_t &leaf,
                             index_stats_t *stats)
{
    auto upload = write_scoped_leaf(store, leaf);
    if (stats && upload) {
        ++stats->rewritten_nodes[0];
        stats->serialized_bytes[0] += upload->encoded_size;
    }
    return finish(store, &ledger, immutable_kind_t::node, std::move(upload));
}

eresult_t<sha256_t>
staged_writer_t::node(object_store_t &store, staged_ledger_t *ledger, const node_t &node,
                      std::optional<write_object_result_t> *pending_sibling, index_stats_t *stats)
{
    auto upload = write_node(store, node);
    if (stats && upload) {
        ++stats->rewritten_nodes[node.level];
        stats->serialized_bytes[node.level] += upload->encoded_size;
    }
    // Never defer a verified creation. Only siblings that still need HEADs can form a pair.
    if (upload && pending_sibling && !(upload->receipt.created && store.full_creation_readback())) {
        if (!*pending_sibling) {
            const auto id = upload->id;
            pending_sibling->emplace(std::move(*upload));
            return id;
        }
        auto first = std::move(**pending_sibling);
        pending_sibling->reset();
        auto recorded = ledger->record_sibling_pair(store, first, *upload);
        if (!recorded)
            return std::unexpected(upload_error(std::move(recorded.error())));
        return upload->id;
    }
    return finish(store, ledger, immutable_kind_t::node, std::move(upload));
}

} // namespace objstore
