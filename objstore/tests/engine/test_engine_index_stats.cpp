#include <array>
#include <numeric>

#include "engine_fixture.hpp"
#include "radix.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

struct meter_t : observed_store_t {
    using observed_store_t::observed_store_t;
    std::uint64_t gets = 0, bytes = 0, written = 0;

    result_t<std::vector<std::byte>>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        auto result = observed_store_t::get_immutable(kind, id, limit);
        if (kind == immutable_kind_t::node) {
            ++gets;
            if (result)
                bytes += result->size();
        }
        return result;
    }

    result_t<put_receipt_t>
    put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> data) override
    {
        if (kind == immutable_kind_t::node)
            written += data.size();
        return observed_store_t::put_immutable(kind, id, data);
    }
};

auto
sum(const auto &values)
{
    return std::accumulate(values.begin(), values.end(), std::uint64_t{});
}

void
check_index()
{
    base_fixture_t f;
    auto           g = page_geometry_t::make(12).value();
    node_t         leaf, root;
    leaf.slots[0]                = {slot_kind_t::page, {1}, 64};
    leaf.slots[7]                = {slot_kind_t::page, {2}, 64};
    const auto child             = write_node(*f.store, leaf).value();
    root.level                   = 1;
    root.slots[0]                = {slot_kind_t::child, child.id, 0};
    root.slots[1]                = root.slots[0]; // Same node, different logical region.
    root.slots[3]                = {slot_kind_t::native_extent, {3}, 64};
    root.slots[4]                = {slot_kind_t::external_extent, {4}, 40};
    const auto            parent = write_node(*f.store, root).value();
    const radix_root_t    pin{parent.id, 2};
    const radix_binding_t binding{{4}, 40 + k_extent_bytes};
    meter_t               store(*f.store);
    node_cache_t          shared(store, 2);
    radix_t               tree(store, g, 2, binding, true);
    CHECK(!tree.lookup(pin, 1, &shared).value()); // Hole in a nonempty leaf.
    CHECK(tree.lookup(pin, 0).value());
    CHECK(tree.lookup(pin, 256).value());
    CHECK(!tree.lookup(pin, 512).value());
    CHECK(tree.lookup(pin, 768).value());
    CHECK(tree.lookup(pin, 1025).value());
    CHECK(!tree.lookup(pin, 65536).value());
    const auto &s = *tree.index_stats();
    CHECK(s.lookups[0] == 3 && s.lookups[1] == 6 && sum(s.misses) == 2);
    CHECK(s.fetch_depth[0] == 6 && s.fetch_depth[2] == 1 && sum(s.fetch_depth) == 7);
    CHECK(s.distinct_regions == 6 && s.extent_regions == 2 && !s.regions_truncated);
    CHECK(s.mapped_pages[0] == 2 && s.mapped_pages[2] == 2 && s.mapped_pages[256] == 2);
    CHECK(s.cache_nodes[0] == 1 && s.cache_nodes[1] == 1 && s.cache_bytes == s.store_bytes);
    CHECK(s.store_bytes[0] == child.encoded_size && s.store_bytes[1] == parent.encoded_size);
    CHECK(store.gets == 2 && sum(s.store_reads) == store.gets && sum(s.store_bytes) == store.bytes);
    radix_t second(store, g, 1, binding, true);
    CHECK(second.lookup(pin, 0, &shared).value());
    const auto &warm = *second.index_stats();
    CHECK(sum(warm.misses) == 2 && sum(warm.shared_hits) == 2 && sum(warm.shared_bytes) == store.bytes);
    CHECK(warm.fetch_depth[0] == 1 && !sum(warm.store_reads) && store.gets == 2);
    CHECK(warm.cache_nodes[0] == 1 && !warm.cache_nodes[1]);
    radix_t off(store, g, 0, binding);
    CHECK(!off.index_stats() && off.lookup(pin, 0).value() && store.gets == 4);

    radix_t bounded(store, g, 0, {}, true);
    for (std::size_t i = 0; i <= index_stats_t::region_limit; ++i)
        CHECK(!bounded.lookup({}, i * 256).value());
    const auto &b = *bounded.index_stats();
    CHECK(b.regions_truncated && b.distinct_regions == b.region_limit && b.mapped_pages[0] == b.region_limit);
    CHECK(b.fetch_depth[0] == b.region_limit + 1 && !sum(b.store_reads));

    meter_t          writes(*f.store);
    radix_t          writer(writes, g, 0, binding, true);
    const std::array edits{radix_edit_t{0, {slot_kind_t::page, {5}, 64}}};
    CHECK(writer.rebuild(pin, g.page_limit(), edits));
    const auto &w = *writer.index_stats();
    CHECK(writes.nodes == 2 && w.rewritten_nodes[0] == 1 && w.rewritten_nodes[1] == 1);
    CHECK(sum(w.serialized_bytes) == writes.written);
    CHECK(w.serialized_bytes[0] == child.encoded_size && w.serialized_bytes[1] == parent.encoded_size);
    CHECK(w.rebuild_reads == w.store_reads && sum(w.rebuild_reads) == writes.gets);
    CHECK(w.rebuild_bytes == w.store_bytes && sum(w.store_bytes) == writes.bytes);
    CHECK(!sum(w.fetch_depth) && !sum(w.cache_nodes));
}

} // namespace

int
main()
{
    check_index();
}
