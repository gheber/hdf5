#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "objstore/publication_journal.hpp"
#include "radix.hpp"
#include "store_test_common.hpp"

using namespace objstore;

namespace {

// Count attempts, not just newly created objects. A redundant PUT is still a write.
struct nodes_t final : object_store_t {
    std::map<std::string, std::vector<std::byte>> objects;
    std::vector<std::string>                      reads, writes, node_stats;
    errc_t                                        fail_put         = errc_t::ok;
    bool                                          allow_node_stats = false;

    void
    reset_counts()
    {
        reads.clear();
        writes.clear();
        node_stats.clear();
    }

    result_t<put_receipt_t>
    put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> bytes) override
    {
        CHECK(kind == immutable_kind_t::node);
        writes.emplace_back(id);
        if (fail_put != errc_t::ok)
            return std::unexpected(objstore::error_t{fail_put, "injected PUT"});
        auto [it, created] = objects.try_emplace(std::string(id), bytes.begin(), bytes.end());
        CHECK(std::ranges::equal(it->second, bytes));
        return put_receipt_t{"nodes/" + std::string(id), {}, bytes.size(), sha256(bytes).value(), created};
    }

    result_t<std::vector<std::byte>>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t max_size) override
    {
        CHECK(kind == immutable_kind_t::node);
        reads.emplace_back(id);
        auto it = objects.find(std::string(id));
        if (it == objects.end())
            return std::unexpected(objstore::error_t{errc_t::not_found, "missing node"});
        CHECK(it->second.size() <= max_size);
        return it->second;
    }

    store_capabilities_t
    capabilities() const noexcept override
    {
        return {};
    }
    // Only the native demotion fixture supplies a pack. Never serve a neighbour.
    std::vector<std::byte> pack;
    unsigned               headers = 0, stats = 0;
    result_t<object_meta_t>
    stat_immutable(immutable_kind_t kind, std::string_view id) override
    {
        if (kind == immutable_kind_t::node) {
            CHECK(allow_node_stats);
            node_stats.emplace_back(id);
            return object_meta_t{objects.at(std::string(id)).size(), {}};
        }
        CHECK(kind == immutable_kind_t::pack && !pack.empty() && id == format_hex64(sha256_t{1}));
        ++stats;
        return object_meta_t{pack.size(), {}};
    }
    result_t<void>
    get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        CHECK(kind == immutable_kind_t::pack && !pack.empty() && id == format_hex64(sha256_t{1}));
        CHECK(offset == 0 && out.size() == k_pack_header_bytes);
        ++headers;
        std::copy_n(pack.begin(), out.size(), out.begin());
        return {};
    }
    result_t<object_meta_t>
    stat_external(const external_ref_t &) override
    {
        throw std::logic_error("unexpected base stat");
    }
    result_t<void>
    get_external_range(const external_ref_t &, std::uint64_t, std::span<std::byte>) override
    {
        throw std::logic_error("unexpected base read");
    }
    result_t<ref_object_t>
    get_ref(std::string_view) override
    {
        throw std::logic_error("unexpected ref");
    }
    put_ref_result_t
    put_ref(std::string_view, std::span<const std::byte>, const ref_condition_t &) override
    {
        throw std::logic_error("unexpected ref update");
    }
};

node_slot_t
page(std::uint8_t tag, std::uint64_t offset = 64)
{
    return {slot_kind_t::page, {tag}, offset};
}

radix_root_t
apply(radix_t &tree, radix_root_t root, std::uint64_t mask, std::initializer_list<radix_edit_t> edits)
{
    return tree.rebuild(root, mask, edits).value();
}

using model_t = std::map<std::uint64_t, std::pair<sha256_t, std::uint64_t>>;

// Enumerate the actual persisted slots independently of lookup, including unexpected mappings.
void
enumerate(nodes_t &store, radix_root_t root, std::uint64_t prefix, model_t &actual)
{
    const auto node = read_node(store, format_hex64(root.root_node_id)).value();
    CHECK(node.level + 1 == root.height);
    for (std::size_t i = 0; i < node.slots.size(); ++i) {
        const auto &slot = node.slots[i];
        const auto  key  = 256 * prefix + i;
        if (slot.kind == slot_kind_t::child)
            enumerate(store, {slot.object_id, node.level}, key, actual);
        else if (slot.kind == slot_kind_t::page)
            CHECK(actual.try_emplace(key, slot.object_id, slot.byte_offset).second);
    }
}

void
check_map(nodes_t &store, page_geometry_t g, radix_root_t root, const model_t &model,
          const std::vector<std::uint64_t> &probes)
{
    model_t actual;
    if (model.empty())
        CHECK(root == radix_root_t{});
    else {
        unsigned height = 1;
        for (auto n = model.rbegin()->first; n >= 256; n /= 256)
            ++height;
        CHECK(root.height == height);
        enumerate(store, root, 0, actual);
        CHECK(actual == model);
    }
    radix_t reader(store, g, 3);
    for (auto p : probes) {
        const auto slot = reader.lookup(root, p).value();
        const auto it   = model.find(p);
        CHECK(slot.has_value() == (it != model.end()));
        if (slot) {
            CHECK(slot->kind == slot_kind_t::page);
            CHECK(slot->object_id == it->second.first && slot->byte_offset == it->second.second);
        }
    }
}

void
test_model(std::uint8_t log2, std::uint8_t max_height)
{
    nodes_t                    store;
    const auto                 g = page_geometry_t::make(log2).value();
    radix_t                    tree(store, g, 1);
    const std::uint64_t        limit = 1ULL << (64 - log2), wide = 1ULL << 32;
    std::vector<std::uint64_t> probes{0,     1,     254,      255,  256,      257,       65534,    65535,
                                      65536, 65537, wide - 1, wide, wide + 1, limit - 2, limit - 1};
    if (log2 == 5)
        probes.insert(probes.end() - 2, {(1ULL << 56) - 1, 1ULL << 56});
    std::vector<radix_edit_t> batch;
    model_t                   model;
    std::uint8_t              tag = 1;
    for (auto p : probes) {
        const auto slot = page(tag++, 64 + (p % 3) * (1ULL << log2));
        model[p]        = {slot.object_id, slot.byte_offset};
        batch.push_back({p, slot});
    }
    const auto original       = tree.rebuild({}, limit, batch).value();
    const auto original_nodes = store.writes;
    CHECK(original.height == max_height);
    check_map(store, g, original, model, probes);
    const auto snapshot = model;

    radix_root_t ascending, descending;
    for (auto &edit : batch)
        ascending = apply(tree, ascending, limit, {edit});
    for (auto it = batch.rbegin(); it != batch.rend(); ++it)
        descending = apply(tree, descending, limit, {*it});
    CHECK(ascending == original && descending == original);
    store.reset_counts();
    CHECK(tree.rebuild(original, limit, batch).value() == original);
    CHECK(store.writes.empty());
    store.reset_counts();
    CHECK(tree.rebuild(original, 0, batch).value() == original);
    CHECK(std::ranges::is_permutation(store.reads, original_nodes) && store.writes.empty());

    auto root = original;
    for (auto it = probes.rbegin(); it != probes.rend(); ++it) {
        model.erase(model.lower_bound(*it), model.end());
        root = apply(tree, root, *it, {});
        check_map(store, g, root, model, probes);
    }
    // Replace a surviving offset and reintroduce two pages above the trim in the same batch.
    root = apply(tree, original, 256, {{0, page(1, 64 + (1ULL << log2))}, {257, page(41)}, {wide, page(42)}});
    model = snapshot;
    model.erase(model.lower_bound(256), model.end());
    model[0].second = 64 + (1ULL << log2);
    model[257]      = {{41}, 64};
    model[wide]     = {{42}, 64};
    check_map(store, g, root, model, probes);
    check_map(store, g, original, snapshot, probes);
}

void
test_promotion(bool external)
{
    nodes_t                   store; // Rejects all payload I/O.
    const auto                g = page_geometry_t::make(12).value();
    radix_t                   tree(store, g, 0, radix_binding_t{{1}, 2 * k_extent_bytes});
    const auto                kind   = external ? slot_kind_t::external_page : slot_kind_t::page;
    const auto                extent = external ? slot_kind_t::external_extent : slot_kind_t::native_extent;
    const std::uint64_t       offset = external ? 53 : 64;
    std::vector<radix_edit_t> run;
    for (std::uint64_t i = 0; i < 256; ++i)
        run.push_back({i, {kind, {1}, offset + i * g.size()}});
    auto build = [&](const auto &batch, radix_root_t old = {}) {
        return tree.rebuild(old, g.page_limit(), batch, nullptr, map_policy_t::hybrid).value();
    };
    const auto fixed = tree.rebuild({}, g.page_limit(), run).value();
    CHECK(fixed.height == 1);
    store.reset_counts();
    const auto dense = build(run);
    CHECK(dense.height == 2 && store.writes.size() == 1);
    CHECK(tree.lookup(dense, 255).value().value().kind == extent);
    CHECK(build(std::span(run).first(255), fixed) == fixed); // No inherited last page.
    auto edits = run;
    edits.erase(edits.begin() + 42);
    CHECK(build(edits).height == 1);
    edits = run;
    edits.back().slot.byte_offset += g.size();
    CHECK(build(edits).height == 1);
    edits = run;
    std::swap(edits[41].slot, edits[42].slot);
    CHECK(build(edits).height == 1);
    if (!external) {
        edits                    = run;
        edits[42].slot.object_id = {2};
        CHECK(build(edits).height == 1);
    }
    edits = run;
    for (auto &edit : edits)
        ++edit.page;
    const auto shifted = build(edits);
    CHECK(tree.lookup(shifted, 1).value().value().kind == kind);
    CHECK(tree.lookup(shifted, 256).value().value().kind == kind);
    for (auto &edit : edits)
        edit.page += 255;
    const auto two = build(edits, dense);
    CHECK(tree.lookup(two, 256).value().value().kind == extent);
    store.reset_counts();
    if (!external)
        store.pack = encode_pack(12, std::vector<std::byte>(k_extent_bytes)).value();
    const auto mixed = apply(tree, two, 500, {{257, page(3)}, {299, page(4)}});
    CHECK(store.writes.size() == 2); // One demoted leaf and its parent.
    CHECK(tree.lookup(mixed, 499).value().value().byte_offset == offset + 243 * g.size());
    CHECK(!tree.lookup(mixed, 500).value());
    CHECK(apply(tree, two, 256, {}) == dense); // No pack needed for a discarded span.
    CHECK(store.headers == (external ? 0u : 1u) && store.stats == store.headers);
}

void
test_sharing()
{
    nodes_t    store;
    const auto g = page_geometry_t::make(12).value();
    radix_t    tree(store, g, 0);
    const auto end = g.page_limit();
    const auto old =
        apply(tree, {}, end, {{0, page(1)}, {256, page(2)}, {65536, page(3)}, {1ULL << 24, page(4)}});
    CHECK(old.height == 4);
    store.reset_counts();
    const auto updated = apply(tree, old, end, {{0, page(5)}});
    CHECK(updated.height == 4 && store.writes.size() == 4 && store.reads.size() == 4);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(decode_node(store.objects.at(store.writes[i])).value().level == i);
    auto before = old.root_node_id;
    auto after  = updated.root_node_id;
    for (unsigned i = 0; i < 3; ++i) {
        auto a = read_node(store, format_hex64(before)).value();
        auto b = read_node(store, format_hex64(after)).value();
        CHECK(a.slots[1].kind == slot_kind_t::child && a.slots[1].object_id == b.slots[1].object_id);
        before = a.slots[0].object_id;
        after  = b.slots[0].object_id;
        CHECK(before != after);
    }
    CHECK(tree.lookup(old, 0).value().value().object_id == page(1).object_id);
    CHECK(tree.lookup(updated, 0).value().value().object_id == page(5).object_id);

    store.reset_counts();
    auto batch = apply(tree, old, end, {{0, page(6)}, {1, page(7)}, {2, page(8)}, {256, page(9)}});
    CHECK(batch.height == 4 && store.writes.size() == 5);
    store.reset_counts();
    auto small = apply(tree, batch, 3, {{1, page(10)}});
    CHECK(small.height == 1 && store.writes.size() == 1);
    store.reset_counts();
    auto grown = apply(tree, small, end, {{1ULL << 24, page(11)}});
    CHECK(grown.height == 4 && store.writes.size() == 6 && store.reads.empty());
    store.reset_counts();
    CHECK(apply(tree, grown, 256, {}) == small);
    CHECK(store.writes.empty() && store.reads.size() == 3);
    store.reset_counts();
    CHECK(apply(tree, grown, 0, {}) == radix_root_t{});
    CHECK(store.reads.empty() && store.writes.empty());
}

// The dense header has no occupancy fields or body checksum. Clear records in a
// full encoding to reproduce a partial legacy object the current writer never emits.
sha256_t
legacy_node(nodes_t &store, const node_t &node)
{
    CHECK(node.slots[0].kind != slot_kind_t::empty);
    auto full = node;
    for (auto &slot : full.slots)
        if (slot.kind == slot_kind_t::empty)
            slot = node.slots[0];
    auto bytes = encode_node(full).value();
    CHECK(bytes.size() == 12320 && bytes[11] == std::byte{1});
    for (std::size_t i = 0; i < node.slots.size(); ++i)
        if (node.slots[i].kind == slot_kind_t::empty)
            std::fill_n(bytes.begin() + 32 + 48 * i, 48, std::byte{});
    const auto id = sha256(bytes).value();
    CHECK(store.put_immutable(immutable_kind_t::node, format_hex64(id), bytes));
    CHECK(sha256(encode_node(node).value()).value() != id);
    return id;
}

void
test_mixed_sharing()
{
    nodes_t    store;
    const auto g = page_geometry_t::make(12).value();
    radix_t    tree(store, g, 3);
    node_t     leaf;
    leaf.slots[0]     = page(1);
    const auto legacy = legacy_node(store, leaf);
    leaf.slots[255]   = page(2);
    const auto bitmap = write_node(store, leaf).value();
    CHECK(bitmap.encoded_size == 160);
    node_t parent;
    parent.level    = 1;
    parent.slots[0] = {slot_kind_t::child, legacy, 0};
    parent.slots[1] = {slot_kind_t::child, bitmap.id, 0};
    const radix_root_t               old{legacy_node(store, parent), 2};
    const model_t                    model{{0, {{1}, 64}}, {256, {{1}, 64}}, {511, {{2}, 64}}};
    const std::vector<std::uint64_t> probes{0, 1, 255, 256, 257, 510, 511};
    check_map(store, g, old, model, probes);

    // Exercise actual reuse verification on both wire formats, not the untouched fast path.
    const radix_edit_t same[] = {{0, page(1)}, {511, page(2)}};
    staged_ledger_t    ledger;
    store.allow_node_stats = true;
    store.reset_counts();
    CHECK(tree.rebuild(old, g.page_limit(), same, &ledger).value() == old);
    CHECK(store.writes.empty());
    for (const auto &id : {legacy, bitmap.id, old.root_node_id})
        CHECK(std::ranges::count(store.node_stats, format_hex64(id)) == 2);

    // Copy just the right path. The new bitmap root must still refer to the legacy leaf.
    store.reset_counts();
    const auto updated = apply(tree, old, g.page_limit(), {{511, page(3)}});
    CHECK((store.reads == std::vector<std::string>{format_hex64(old.root_node_id), bitmap.id_hex}));
    CHECK(store.writes.size() == 2 && store.writes.back() == format_hex64(updated.root_node_id));
    for (const auto &key : store.writes)
        CHECK(store.objects.at(key).size() == 160 && store.objects.at(key)[11] == std::byte{2});
    const auto root = read_node(store, store.writes.back()).value();
    CHECK(root.slots[0].object_id == legacy && format_hex64(root.slots[1].object_id) == store.writes[0]);
    auto next          = model;
    next.at(511).first = {3};
    check_map(store, g, updated, next, probes);
    check_map(store, g, old, model, probes);
}

void
test_shared_cache_length()
{
    nodes_t      store;
    const auto   g = page_geometry_t::make(12).value();
    node_cache_t cache(store, 2);
    store.allow_node_stats = true;
    node_t leaf;
    leaf.slots[0]     = page(1);
    leaf.slots[255]   = page(2);
    const auto dense  = legacy_node(store, leaf);
    const auto bitmap = write_node(store, leaf).value();
    CHECK(bitmap.encoded_size == 160);
    auto check = [&](sha256_t id, std::size_t wrong_size, errc_t error) {
        const auto key   = format_hex64(id);
        auto      &bytes = store.objects.at(key);
        const auto saved = bytes;
        CHECK(valid_node_size(wrong_size)); // Plausible for a different node.
        auto lookup = [&] {
            radix_t reader(store, g, 1); // No private hits across attempts.
            return reader.lookup({id, 1}, 255, &cache);
        };
        CHECK(lookup().value().value().object_id == page(2).object_id);
        store.reset_counts();
        CHECK(lookup().value().value().object_id == page(2).object_id);
        CHECK(store.reads.empty() && store.node_stats == std::vector<std::string>{key});
        bytes.resize(wrong_size);
        store.reset_counts();
        const auto bad = lookup();
        CHECK(!bad && bad.error().code == error);
        CHECK(store.reads.empty() && store.node_stats == std::vector<std::string>{key});
        bytes = saved;
        store.reset_counts();
        CHECK(lookup().value().value().object_id == page(2).object_id);
        CHECK(store.reads == std::vector<std::string>{key} && store.node_stats.empty()); // Evicted.
    };
    check(dense, 160, errc_t::short_object); // Same length as the re-encoded legacy leaf.
    check(bitmap.id, 112, errc_t::short_object);
    check(bitmap.id, 208, errc_t::corrupt);
}

void
test_masked_replacement()
{
    nodes_t    store;
    const auto g = page_geometry_t::make(12).value();
    radix_t    tree(store, g, 3);
    const auto old    = apply(tree, {}, g.page_limit(), {{0, page(1)}, {256, page(2)}});
    const auto parent = read_node(store, format_hex64(old.root_node_id)).value();
    const auto leaf   = format_hex64(parent.slots[0].object_id);
    CHECK(tree.lookup(old, 0).value()); // Cache both levels before removing the leaf.

    // An identical parent is not proof that its children still exist.
    CHECK(store.objects.erase(leaf) == 1);
    const radix_edit_t edits[] = {{0, page(1)}, {256, page(2)}};
    store.reset_counts();
    CHECK(tree.rebuild(old, 0, edits).value() == old);
    CHECK(store.writes == std::vector<std::string>{leaf});
    CHECK(read_node(store, leaf));

    store.reset_counts();
    const auto changed = apply(tree, old, 0, {{0, page(1)}, {256, page(3)}});
    CHECK(store.writes.size() == 2);
    CHECK(std::ranges::find(store.writes, leaf) == store.writes.end());
    CHECK(store.writes.back() == format_hex64(changed.root_node_id));
    CHECK(tree.lookup(changed, 256).value().value().object_id == page(3).object_id);
}

void
test_identical_child(bool warm, bool trim, errc_t code)
{
    nodes_t            store;
    const auto         g = page_geometry_t::make(12).value();
    radix_t            tree(store, g, 3);
    const radix_edit_t edit{65537, page(2)};
    const auto         old = apply(tree, {}, g.page_limit(), {{0, page(1)}, edit});
    CHECK(old.height == 3);
    const auto root   = format_hex64(old.root_node_id);
    const auto parent = format_hex64(read_node(store, root).value().slots[1].object_id);
    const auto leaf   = format_hex64(read_node(store, parent).value().slots[0].object_id);
    if (warm)
        CHECK(tree.lookup(old, edit.page).value());
    if (code == errc_t::not_found)
        CHECK(store.objects.erase(leaf) == 1);
    else if (code == errc_t::short_object)
        store.objects.at(leaf).pop_back();
    else if (code == errc_t::corrupt)
        store.objects.at(leaf).back() ^= std::byte{1};

    // Both ancestors keep their ids. The boundary cuts through the leaf, not before it.
    store.reset_counts();
    auto result = tree.rebuild(old, trim ? edit.page : g.page_limit(), {&edit, 1});
    CHECK((store.reads == std::vector<std::string>{root, parent, leaf})); // Skip the page-zero branch.
    CHECK(store.writes.empty());
    if (code == errc_t::ok) {
        CHECK(result && *result == old);
        check_map(store, g, *result, {{0, {{1}, 64}}, {edit.page, {{2}, 64}}}, {0, 65536, edit.page});
    }
    else
        CHECK(!result && result.error().code == code && result.error().reason == reason_t::none);
}

void
test_pruning()
{
    nodes_t    store;
    const auto g = page_geometry_t::make(5).value();
    radix_t    tree(store, g, 0);
    auto       old    = apply(tree, {}, 0, {{0, page(1)}, {511, page(2)}, {512, page(3)}, {519, page(4)}});
    const auto id     = format_hex64(old.root_node_id);
    const auto parent = read_node(store, id).value();
    store.reset_counts();
    CHECK(apply(tree, old, 512, {{512, page(3)}, {519, page(4)}}) == old);
    const auto leaf = format_hex64(parent.slots[2].object_id);
    CHECK((store.reads == std::vector<std::string>{id, leaf}) && store.writes.empty());
    CHECK(store.objects.erase(leaf) == 1);
    store.reset_counts();
    auto cut = apply(tree, old, 512, {});
    CHECK(store.reads == std::vector<std::string>{id} && store.writes.size() == 1);
    CHECK(tree.lookup(cut, 511).value().has_value() && !tree.lookup(cut, 512).value());
    store.reset_counts();
    auto replaced = apply(tree, old, 512, {{519, page(5)}});
    CHECK(store.writes.size() == 2);
    CHECK((store.reads == std::vector<std::string>{id, store.writes.front()}));
    CHECK(!tree.lookup(replaced, 512).value());
    CHECK(tree.lookup(replaced, 519).value().value().object_id == page(5).object_id);
    auto missing = tree.lookup(old, 512);
    CHECK(!missing && missing.error().code == errc_t::not_found && missing.error().reason == reason_t::none);
    auto boundary = tree.rebuild(old, 513, {});
    CHECK(!boundary && boundary.error().code == errc_t::not_found);
}

void
test_empty_committed_node()
{
    nodes_t    store;
    radix_t    tree(store, page_geometry_t::make(12).value(), 2);
    const auto leaf = write_node(store, node_t{}).value();
    CHECK(read_node(store, leaf.id_hex)); // Valid wire encoding, not a valid subtree.
    CHECK(!tree.lookup({}, 0).value());
    node_t parent;
    parent.level    = 1;
    parent.slots[1] = {slot_kind_t::child, leaf.id, 0};
    const radix_root_t root{write_node(store, parent).value().id, 2};
    CHECK(!tree.lookup(root, 0).value());
    store.reset_counts();
    const auto lookup = tree.lookup(root, 256);
    CHECK(!lookup && lookup.error().code == errc_t::corrupt);
    const auto trim = tree.rebuild(root, 257, {});
    CHECK(!trim && trim.error().code == errc_t::corrupt);
    CHECK(store.writes.empty());
}

void
test_cache_and_errors()
{
    nodes_t    store;
    const auto g = page_geometry_t::make(5).value();
    radix_t    tree(store, g, 1);
    auto       a = apply(tree, {}, 0, {{0, page(1)}});
    auto       b = apply(tree, {}, 0, {{1, page(2)}});
    CHECK(!tree.lookup({}, 0).value() && !tree.lookup(a, 299).value());
    CHECK(store.reads.empty());
    CHECK(tree.lookup(a, 0).value() && !tree.lookup(a, 1).value());
    auto wrong = tree.lookup({a.root_node_id, 2}, 0);
    CHECK(!wrong && wrong.error().code == errc_t::corrupt && store.reads.size() == 1);
    CHECK(tree.lookup(b, 1).value() && tree.lookup(a, 0).value());
    CHECK(store.reads.size() == 3);
    radix_t cold(store, g, 0);
    CHECK(cold.lookup(a, 0).value() && cold.lookup(a, 0).value());
    CHECK(store.reads.size() == 5);
    wrong = cold.lookup({a.root_node_id, 2}, 0);
    CHECK(!wrong && wrong.error().code == errc_t::corrupt);

    node_t parent;
    parent.level    = 2;
    parent.slots[1] = {slot_kind_t::child, a.root_node_id, 0}; // Leaf where level one is required.
    radix_root_t malformed{write_node(store, parent).value().id, 3};
    radix_t      warm(store, g, 2);
    CHECK(warm.lookup(a, 0).value());
    store.reset_counts();
    auto descendant = warm.lookup(malformed, 65536);
    CHECK(!descendant && descendant.error().code == errc_t::corrupt);
    CHECK(store.reads.size() == 1 && store.writes.empty());
    store.reset_counts();
    auto bad_trim = warm.rebuild(malformed, 65537, {});
    CHECK(!bad_trim && bad_trim.error().code == errc_t::corrupt);
    CHECK((store.reads ==
           std::vector<std::string>{format_hex64(malformed.root_node_id), format_hex64(a.root_node_id)}));
    CHECK(store.writes.empty());

    for (auto log2 : {5, 12}) {
        const auto geometry = page_geometry_t::make(log2).value();
        radix_t    reader(store, geometry, 1);
        node_t     bad;
        bad.level                     = log2 == 5 ? 7 : 6;
        bad.slots[log2 == 5 ? 8 : 16] = {slot_kind_t::child, a.root_node_id, 0};
        radix_root_t root{write_node(store, bad).value().id, static_cast<std::uint8_t>(bad.level + 1)};
        auto         hole = reader.lookup(root, 0);
        CHECK(!hole && hole.error().code == errc_t::corrupt);
        auto trim = reader.rebuild(root, 1, {});
        CHECK(!trim && trim.error().code == errc_t::corrupt);
    }
    auto    unaligned = apply(tree, {}, 0, {{0, page(3, 96)}});
    radix_t large(store, page_geometry_t::make(12).value(), 0);
    auto    invalid = large.lookup(unaligned, 0);
    CHECK(!invalid && invalid.error().code == errc_t::corrupt);
    store.reset_counts();
    CHECK(!tree.lookup({a.root_node_id, 0}, 0) && !tree.lookup({{}, 1}, 0));
    CHECK(!tree.lookup({a.root_node_id, 9}, 0) && !tree.lookup(a, g.page_limit()));
    CHECK(!tree.rebuild(a, g.page_limit() + 1, {}));
    for (const auto &edits : std::vector<std::vector<radix_edit_t>>{{{1, page(1)}, {1, page(2)}},
                                                                    {{2, page(1)}, {0, page(2)}},
                                                                    {{g.page_limit(), page(1)}},
                                                                    {{0, page(0)}},
                                                                    {{0, {}}},
                                                                    {{0, page(1, 96)}},
                                                                    {{0, page(1, 64 + (1ULL << 28))}}}) {
        auto result = large.rebuild(a, 1, edits);
        CHECK(!result && result.error().code == errc_t::invalid_argument);
    }
    CHECK(store.reads.empty() && store.writes.empty());
    for (auto code : {errc_t::conflict, errc_t::io_error}) {
        store.fail_put = code;
        const radix_edit_t edit{0, page(9)};
        auto               result = tree.rebuild(a, 1, {&edit, 1});
        CHECK(!result && result.error().code == code && result.error().message == "injected PUT");
        const auto reason = code == errc_t::conflict ? reason_t::conflict : reason_t::upload_failed;
        CHECK(result.error().reason == reason);
    }
    store.objects.at(format_hex64(a.root_node_id)).back() ^= std::byte{1};
    auto damaged = cold.lookup(a, 0);
    CHECK(!damaged && damaged.error().code == errc_t::corrupt);
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_masked_replacement();
        for (bool warm : {false, true})
            for (bool trim : {false, true})
                for (auto code : {errc_t::ok, errc_t::not_found, errc_t::short_object, errc_t::corrupt})
                    test_identical_child(warm, trim, code);
        test_model(5, 8);
        test_model(12, 7);
        test_model(16, 6);
        test_promotion(false);
        test_promotion(true);
        test_sharing();
        test_mixed_sharing();
        test_shared_cache_length();
        test_pruning();
        test_empty_committed_node();
        test_cache_and_errors();
    });
}
