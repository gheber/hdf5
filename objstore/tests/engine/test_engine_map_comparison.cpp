// RFC test 11: ctest -V -R '^engine_map_comparison$'. Local object-store calls,
// not filesystem syscalls, timings or a simulation of a remote backend.
#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

constexpr std::uint64_t page = 4096, span_pages = 256, spans = 4, target = 42;
constexpr auto          pack_target = k_pack_header_bytes + span_pages * (page + 4);
using bytes_t                       = std::vector<std::byte>;
using kind_t                        = immutable_kind_t;

enum class layout_t { dense, sparse, scattered };

// Every page (and thus every dense pack) is distinct, including across span boundaries.
std::array<std::byte, page>
contents(std::uint64_t number, bool edited)
{
    std::array<std::byte, page> bytes;
    bytes.fill(edited && number == target ? std::byte{0xde} : std::byte{0x35});
    for (unsigned i = 0; i < 8; ++i)
        bytes[i] = static_cast<std::byte>((number >> (8 * i)) & 255);
    return bytes;
}

struct traffic_t : counted_store_t {
    using counted_store_t::counted_store_t;
    struct upload_t {
        kind_t      kind;
        std::string id;
        std::size_t size;
        bool        created;
    };
    std::vector<upload_t> uploads;
    std::string           sequence;
    std::uint64_t         received = 0;

    result_t<put_receipt_t>
    put_immutable(kind_t kind, std::string_view id, std::span<const std::byte> data) override
    {
        auto result = counted_store_t::put_immutable(kind, id, data);
        if (result)
            uploads.push_back({kind, std::string(id), data.size(), result->created});
        return result;
    }

    result_t<bytes_t>
    get_immutable(kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        CHECK(kind == kind_t::commit || kind == kind_t::node);
        sequence += kind == kind_t::commit ? 'C' : 'N';
        auto data = counted_store_t::get_immutable(kind, id, limit);
        if (data)
            received += data->size();
        return data;
    }

    result_t<object_meta_t>
    stat_immutable(kind_t kind, std::string_view id) override
    {
        sequence += kind == kind_t::pack ? 'S' : 'M';
        return counted_store_t::stat_immutable(kind, id);
    }

    result_t<void>
    get_immutable_range(kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        CHECK(kind == kind_t::pack);
        if (offset == 0) {
            CHECK(out.size() == k_pack_header_bytes);
            sequence += 'H';
        }
        else {
            CHECK(out.size() == page || out.size() == 4);
            sequence += out.size() == page ? 'P' : 'I';
        }
        received += out.size();
        return counted_store_t::get_immutable_range(kind, id, offset, out);
    }
};

// Walk the published tree, not the upload log. Count each physical node once,
// but visit every logical path even if content addressing shares a subtree.
struct index_t {
    std::set<std::string>                packs;
    std::map<std::string, std::size_t>   nodes;
    std::map<std::uint64_t, node_slot_t> pages;
    std::set<std::uint64_t>              extents;
    std::uint64_t                        bytes = 0;

    void
    visit(object_store_t &store, const sha256_t &id, unsigned height, std::uint64_t base)
    {
        const auto key  = format_hex64(id);
        const auto node = read_node_with_extents(store, key, 12).value();
        CHECK(height > 0 && node.level == height - 1);
        if (!nodes.contains(key)) {
            const auto count = std::ranges::count_if(
                node.slots, [](const auto &slot) { return slot.kind != slot_kind_t::empty; });
            auto size = count == 256 ? k_node_total_bytes_m1 : 64 + 48 * std::size_t(count);
            if (!node.packs.empty()) {
                size = 36 + 8 * count;
                for (const auto &pack : node.packs)
                    size += 40 + pack.crcs.size();
            }
            CHECK(store.stat_immutable(kind_t::node, key).value().size == size);
            nodes.emplace(key, size);
            bytes += size;
        }
        for (std::uint64_t i = 0; i < node.slots.size(); ++i) {
            auto slot = node.slots[i];
            if (slot.kind == slot_kind_t::empty)
                continue;
            const auto start = base + (i << (8 * node.level));
            if (slot.kind == slot_kind_t::child) {
                visit(store, slot.object_id, node.level, start);
                continue;
            }
            CHECK(slot.kind == slot_kind_t::page || slot.kind == slot_kind_t::native_extent);
            packs.insert(format_hex64(slot.object_id));
            const bool extent = slot.kind == slot_kind_t::native_extent;
            if (extent)
                extents.insert(start);
            for (std::uint64_t j = 0; j < (extent ? span_pages : 1); ++j) {
                CHECK(pages.emplace(start + j, slot).second);
                slot.byte_offset += page;
            }
        }
    }

    // Analytical only: one flat immutable list of maximal logical AND physical
    // runs. Each record has a 64-bit start, count and offset plus a 32-byte pack ID.
    // No framing; rewrite the entire list per revision and GET it once when cold.
    std::size_t
    runs() const
    {
        std::size_t count = 0;
        for (auto it = pages.begin(); it != pages.end(); ++it) {
            const auto next = std::next(it);
            if (next == pages.end() || next->first != it->first + 1 ||
                next->second.object_id != it->second.object_id ||
                next->second.byte_offset != it->second.byte_offset + page)
                ++count;
        }
        return count;
    }
};

void
report_uploads(const traffic_t &calls, const index_t &index, const index_t &prior)
{
    std::size_t submitted = 0, created = 0, dedup = 0, discarded = 0, new_nodes = 0;
    for (const auto &put : calls.uploads) {
        if (put.kind == kind_t::commit)
            continue;
        submitted += put.size;
        if (put.created)
            created += put.size;
        else
            dedup += put.size;
        const bool live =
            put.kind == kind_t::node ? index.nodes.contains(put.id) : index.packs.contains(put.id);
        if (!live)
            discarded += put.size;
        else if (put.kind == kind_t::node && put.created)
            new_nodes += put.size;
    }
    std::size_t added = 0, added_bytes = 0;
    for (const auto &[key, size] : index.nodes)
        if (!prior.nodes.contains(key)) {
            ++added;
            added_bytes += size;
        }
    CHECK(new_nodes == added_bytes);
    CHECK(calls.nodes == added && dedup == 0 && discarded == 0);
    CHECK(calls.commits == 1 && calls.refs == 1);
    std::cout << " node_puts=" << calls.nodes << " new_node_B=" << new_nodes << " pack_puts=" << calls.packs
              << " pack_B=" << created - new_nodes << " submitted_B=" << submitted << " created_B=" << created
              << " dedup_B=" << dedup << " discarded_B=" << discarded;
}

void
cold_read(object_store_t &store, const sha256_t &pin, std::uint64_t number, bool edited,
          unsigned expected_nodes, bool conventional)
{
    traffic_t calls(store);
    auto      reader = session_t::open_commit(calls, pin, {}).value();
    CHECK(reader->set_eoa(reader->eof()));
    CHECK(calls.sequence == "C" && calls.reads == 1);
    const auto open_bytes = calls.received;
    check_bytes(*reader, number * page, contents(number, edited));
    CHECK(calls.sequence == "C" + std::string(expected_nodes, 'N') + (conventional ? "HSPI" : "SP"));
    CHECK(calls.reads == calls.sequence.size());
    std::cout << (number == target ? " target_cold=" : " untouched_cold=") << calls.sequence
              << " read_requests=" << calls.reads - 1 << " read_B=" << calls.received - open_bytes;
}

void
compare(layout_t layout, map_policy_t policy)
{
    const bool                 sparse    = layout == layout_t::sparse;
    const bool                 scattered = layout == layout_t::scattered;
    const bool                 promote   = layout == layout_t::dense && policy == map_policy_t::hybrid;
    std::vector<std::uint64_t> keys;
    if (sparse)
        keys = {target, (1ULL << 16) + target, (1ULL << 24) + target, (1ULL << 28) - 1};
    else
        for (std::uint64_t p = 0; p < spans * span_pages; ++p)
            keys.push_back(p);
    const auto     eof = (keys.back() + 1) * page;
    scratch_dir_t  dir("map_comparison");
    auto           store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    test_journal_t owner;
    auto           genesis = create_genesis(*store, *owner.journal, {"main", 12, {}, {}});
    CHECK(genesis.status == publish_status_t::published);
    const engine_config_t config{.pack_target_bytes = pack_target, .map_policy = policy};
    index_t               prior;
    auto                  parent = genesis.commit_id;
    for (bool edited : {false, true}) {
        std::cout << (sparse      ? "sparse"
                      : scattered ? "scattered"
                                  : "dense")
                  << (policy == map_policy_t::fixed ? " fixed" : " hybrid")
                  << (edited ? " edit" : " initial");
        traffic_t calls(*store);
        auto      writer = session_t::open_branch_write(calls, *owner.journal, "main", config).value();
        CHECK(writer->set_eoa(eof));
        if (edited)
            CHECK(writer->write(target * page, contents(target, true)));
        else {
            // Staging sorts by page. Flush evens separately so even a fully
            // occupied logical span has no physically adjacent neighbours.
            for (auto p : keys)
                if (!scattered || p % 2 == 0)
                    CHECK(writer->write(p * page, contents(p, false)));
            if (scattered) {
                CHECK(writer->flush());
                for (auto p : keys)
                    if (p % 2)
                        CHECK(writer->write(p * page, contents(p, false)));
            }
        }
        const auto result = writer->publish();
        CHECK(result.status == publish_status_t::published);
        const auto pin    = result.commit_id;
        const auto commit = read_commit(*store, format_hex64(pin)).value();
        CHECK(commit.parent_id == parent && commit.eof == eof);
        index_t index;
        index.visit(*store, commit.root_node_id, commit.height, 0);
        CHECK(index.pages.size() == keys.size());
        CHECK(index.extents.size() == (promote ? spans - edited : 0));
        // Sparse: one root, three distinct top digits, four paths below them.
        CHECK(index.nodes.size() == (sparse ? 1 + 3 + 4 + 4 : 1 + spans - index.extents.size()));
        CHECK(index.packs.size() == (sparse ? 1 : spans) + edited);
        const auto runs = index.runs();
        CHECK(runs == (layout == layout_t::dense ? spans + 2 * edited : keys.size()));
        const auto demoted =
            std::ranges::count_if(prior.extents, [&](auto start) { return !index.extents.contains(start); });
        if (edited) {
            CHECK(demoted == (promote ? 1u : 0u) && !index.extents.contains(0));
            CHECK(calls.nodes == (sparse ? 4u : 2u));
            CHECK(calls.pack_sizes == std::vector<std::size_t>{k_pack_header_bytes + page + 4});
            // Publication also stats each new pack to verify its receipt.
            CHECK(calls.pack_stats == calls.packs + demoted);
            const auto headers = std::ranges::count(calls.sequence, 'H');
            CHECK(headers == demoted);
            CHECK(calls.sequence.find_first_of("PI") == std::string::npos);
            std::cout << " writer_immutable=" << calls.sequence
                      << " node_gets=" << std::ranges::count(calls.sequence, 'N')
                      << " validation_headers=" << headers << " header_B=" << headers * k_pack_header_bytes
                      << " validation_stats=" << calls.pack_stats - calls.packs
                      << " receipt_pack_stats=" << calls.packs
                      << " other_stats=" << std::ranges::count(calls.sequence, 'M');
        }
        std::cout << " pages=" << index.pages.size() << " reachable_node_B=" << index.bytes
                  << " extents=" << index.extents.size() << " demoted=" << demoted;
        report_uploads(calls, index, prior);
        cold_read(*store, pin, target, edited, sparse ? 4 : promote && !edited ? 1 : 2, promote);
        if (edited) {
            const auto untouched = sparse ? keys[1] : span_pages + target;
            CHECK(index.extents.contains(span_pages) == promote);
            cold_read(*store, pin, untouched, false, sparse ? 4 : promote ? 1 : 2, promote);
        }
        std::cout << " analytical_runs=" << runs << " list_rewrite_B=" << 56 * runs
                  << " onion_index_B=" << 20 * keys.size() << '\n';

        // Verify independently of both the counters and the policy used to write.
        auto reader = session_t::open_commit(*store, pin, {}).value();
        CHECK(reader->set_eoa(eof));
        bytes_t expected;
        for (auto p : keys) {
            CHECK(index.pages.contains(p));
            const auto bytes = contents(p, edited);
            if (sparse)
                check_bytes(*reader, p * page, bytes);
            else
                expected.insert(expected.end(), bytes.begin(), bytes.end());
        }
        if (sparse)
            check_bytes(*reader, (target + 1) * page, bytes_t(page));
        else {
            bytes_t image;
            CHECK(export_bytes(*store, pin, image) && image == expected);
        }
        if (edited) {
            auto old = session_t::open_commit(*store, parent, {}).value();
            CHECK(old->set_eoa(eof));
            check_bytes(*old, target * page, contents(target, false));
        }
        prior  = std::move(index);
        parent = pin;
    }
}

} // namespace

int
main()
{
    return run_test_main([] {
        std::cout << "4 KiB pages, 256 pages/pack; submissions = nodes + packs only.\n"
                     "Immutable reads: C=commit (excluded from cold totals), N=node, H=pack header,\n"
                     "S=pack stat, M=other stat, P=page, I=CRC.\n"
                     "Analytical only: flat extent list 56 B/run, one cold index GET; Onion 20 B/page.\n";
        for (auto layout : {layout_t::dense, layout_t::sparse, layout_t::scattered})
            for (auto policy : {map_policy_t::fixed, map_policy_t::hybrid})
                compare(layout, policy);
    });
}
