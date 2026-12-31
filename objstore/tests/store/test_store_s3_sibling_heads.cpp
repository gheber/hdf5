// Transport regression for sibling node HEADs. ONE thread and ONE writer session write distinct pages
// 0 and 256 (and 512 in the odd cases), so a single flush builds several leaf nodes under one radix
// parent and a single publish follows. Nothing in the test is concurrent: any overlap comes from the
// engine, through real loopback slot backends (s3_slot_store_t over the CRT client).
//
// Every case first runs the same write serially on a baseline emulator to learn the deterministic node
// keys and bytes. Seed both siblings as duplicates in measured runs so they still require HEADs.
//  - serial:      leaves the default transport alone and requires no overlap;
//  - rendezvous:  sets concurrent_sibling_heads and holds the first two node HEADs at a bounded
//                 rendezvous, which must see both HEADs in flight together;
//  - fail_first / fail_second: also answers 503 to every HEAD of one sibling's node key. Publish must
//                 then fail, and no parent node PUT, commit PUT or slot PUT may follow. The flush
//                 result is deliberately not asserted.
// The odd cases write a third leaf (page 512), which must stay serial and unaffected.
#include <algorithm>
#include <set>

#include "objstore/engine.hpp"
#include "objstore/format.hpp"
#include "objstore/publication_journal.hpp"
#include "s3_ref_emulator.hpp"
#include "s3_slot_store.hpp"
#include "store_test_common.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using m7_s3::live_write_config_t;
using m7_s3::slot_access_t;

enum class fault_mode_t { serial, rendezvous, fail_first, fail_second };

// Use main before measuring the sibling write on side. The scoped write creates one pack.
void
check_pack_ranges(s3_ref_emulator_t &server, object_store_t &store, local_journal_t &journal)
{
    engine_config_t cfg;
    cfg.map_policy                      = map_policy_t::scoped;
    auto                         writer = session_t::open_branch_write(store, journal, "main", cfg).value();
    const std::vector<std::byte> page(writer->page_size(), std::byte{0x5a});
    CHECK(writer->set_eoa(page.size()));
    CHECK(writer->write(0, page));
    CHECK(writer->flush());
    const auto published = writer->publish();
    CHECK(published.status == publish_status_t::published);
    writer.reset();

    const auto  prefix = server.run_prefix + "lineage/packs/";
    std::string key;
    std::size_t cursor, total;
    {
        std::lock_guard lock(server.mu);
        for (const auto &r : server.log)
            if (r.method == "PUT" && r.key.starts_with(prefix))
                key = r.key;
        CHECK(!key.empty());
        total  = server.objects.at(key).body.size();
        cursor = server.log.size();
    }
    const auto id             = key.substr(prefix.size());
    auto       check_requests = [&](unsigned expected_heads, std::size_t bytes, unsigned expected_gets = 1) {
        std::lock_guard lock(server.mu);
        unsigned        heads = 0, gets = 0;
        for (; cursor < server.log.size(); ++cursor) {
            const auto &r = server.log[cursor];
            if (!r.key.starts_with(prefix))
                continue;
            CHECK(r.key == key);
            if (r.method == "HEAD") {
                CHECK(r.status == 200 && gets == 0);
                ++heads;
            }
            else {
                CHECK(r.method == "GET" && r.status == 206 && r.response_body_bytes == bytes);
                ++gets;
            }
        }
        CHECK(heads == expected_heads && gets == expected_gets);
    };

    std::vector<std::byte> out(3);
    CHECK(store.get_checked_pack_range(id, total, k_pack_header_bytes, out));
    CHECK(std::ranges::equal(out, std::span(page).first(3)));
    check_requests(0, out.size());

    // Keep the interval in bounds: only the Content-Range total disagrees.
    const auto bad = store.get_checked_pack_range(id, total + 1, k_pack_header_bytes, out);
    CHECK(!bad && bad.error().code == errc_t::corrupt);
    check_requests(0, out.size());
    CHECK(store.get_immutable_range(immutable_kind_t::pack, id, k_pack_header_bytes, out));
    check_requests(1, out.size());

    engine_config_t reader_cfg;
    reader_cfg.page_cache_max  = 1;
    reader_cfg.page_validation = page_validation_t::strict;
    auto reader                = session_t::open_commit(store, published.commit_id, reader_cfg).value();
    CHECK(reader->set_eoa(page.size()));
    out.assign(page.size(), std::byte{});
    CHECK(reader->read(0, out) && out == page);
    check_requests(0, page.size());

    // A strict cache hit checks the pack size without fetching the page again.
    out.assign(page.size(), std::byte{});
    CHECK(reader->read(0, out) && out == page);
    check_requests(1, 0, 0);
}

struct observed_t {
    std::vector<std::string> node_puts; // Node keys relative to the run prefix, PUT after open, in order.
    std::vector<std::string> node_bodies;
    std::size_t              commit_puts = 0;
    std::size_t              slot_puts   = 0;
    bool                     flushed     = false;
    publish_status_t         status      = publish_status_t::refused;
    bool                     ref_moved   = false;
};

// `leaves`: 2 writes pages 0 and 256, 3 also writes page 512.
observed_t
run_once(unsigned leaves, fault_mode_t mode, const observed_t &baseline, bool test_ranges = false)
{
    s3_ref_emulator_t   server;
    live_write_config_t run{"bucket", "us-east-1",
                            "experiments/publish/" +
                                std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::system_clock::now().time_since_epoch())
                                                   .count()),
                            true, server.port};
    run.concurrent_sibling_heads = mode != fault_mode_t::serial;
    server.run_prefix            = run.prefix + "/";
    server.slots = server.mixed = true;
    server.tokens               = s3_ref_emulator_t::tokens_t::content;
    server.slot_contract = "M8.3/create-only/retained/no-lifecycle/loopback:" + std::to_string(server.port) +
                           "/us-east-1/bucket/" + run.prefix;
    server.start();

    scratch_dir_t dir{"sibling-journal", false};
    const auto    identity = format_hex32(mint_id128().value());
    const auto    lineage  = parse_hex32(identity).value();
    auto          store    = s3_slot_store_t::loopback(run, slot_access_t::provision, identity);
    CHECK(store);
    const journal_binding_t binding{m7_s3::slot_namespace(run), lineage};
    auto journal = local_journal_t::open(dir.lineage_root().parent_path(), binding).value();

    genesis_spec_t spec;
    spec.branch  = "main";
    const auto g = create_genesis(*store, *journal, spec);
    CHECK(g.status == publish_status_t::published);
    const std::string branch = "side";
    CHECK(fork_branch(*store, *journal, g.commit_id, branch).status == publish_status_t::published);
    if (test_ranges)
        check_pack_ranges(server, *store, *journal);
    const auto head = store->get_ref(branch).value().version_token;

    std::string failed_key;
    if (mode != fault_mode_t::serial) {
        const auto &baseline_nodes = baseline.node_puts;
        {
            std::lock_guard lock(server.mu);
            for (unsigned i = 0; i < 2; ++i)
                server.objects[server.run_prefix + baseline_nodes.at(i)] = {baseline.node_bodies.at(i),
                                                                            "\"t\""};
        }
        std::set<std::string> fail;
        if (mode == fault_mode_t::fail_first || mode == fault_mode_t::fail_second) {
            CHECK(baseline_nodes.size() == leaves + 1u);
            failed_key = server.run_prefix + baseline_nodes[mode == fault_mode_t::fail_first ? 0 : 1];
            fail.insert(failed_key);
        }
        server.arm_head_rendezvous(server.run_prefix + "lineage/nodes/", 2, std::chrono::seconds(5),
                                   std::move(fail));
    }
    std::size_t log_start = 0;
    {
        std::lock_guard g2(server.mu);
        log_start = server.log.size();
    }

    observed_t out;
    {
        auto opened = session_t::open_branch_write(*store, *journal, branch, {});
        CHECK(opened);
        auto                   &s       = **opened;
        const auto              size    = s.page_size();
        constexpr std::uint64_t pages[] = {0, 256, 512};
        CHECK(s.set_eoa((pages[leaves - 1] + 1) * size));
        for (unsigned i = 0; i < leaves; ++i) {
            std::vector<std::byte> page(size, std::byte(i + 1));
            CHECK(s.write(pages[i] * size, page));
        }
        out.flushed = bool(s.flush());
        out.status  = s.publish().status;
    }
    out.ref_moved = store->get_ref(branch).value().version_token != head;
    server.stop();
    CHECK(!server.violations && !server.signed_requests);

    for (std::size_t i = log_start; i < server.log.size(); ++i) {
        const auto &o = server.log[i];
        if (mode == fault_mode_t::serial)
            CHECK(o.method != "HEAD" || !o.key.starts_with(server.run_prefix + "lineage/nodes/"));
        if (o.method != "PUT")
            continue;
        if (o.key.starts_with(server.run_prefix + "lineage/nodes/")) {
            out.node_puts.push_back(o.key.substr(server.run_prefix.size()));
            out.node_bodies.push_back(server.objects.at(o.key).body);
        }
        else if (o.key.starts_with(server.run_prefix + "lineage/commits/"))
            ++out.commit_puts;
        else if (o.key.starts_with(server.run_prefix + "lineage/slots/"))
            ++out.slot_puts;
    }
    if (mode != fault_mode_t::serial) {
        std::lock_guard g2(server.gate.mu);
        CHECK(!server.gate.timed_out && server.gate.arrived == 2); // Both HEADs were in flight together.
        CHECK(server.gate.seen.size() == 2 && server.gate.seen[0] != server.gate.seen[1]);
        if (mode == fault_mode_t::rendezvous)
            CHECK(server.gate.failed.empty());
        else
            CHECK(server.gate.failed.size() == 1 && server.gate.failed.contains(failed_key));
    }
    return out;
}

void
run_case(unsigned leaves, fault_mode_t mode)
{
    // Serial baseline: learn the node keys and show the unfaulted write publishes.
    const bool test_ranges = mode == fault_mode_t::serial && leaves == 2;
    const auto base        = run_once(leaves, fault_mode_t::serial, {}, test_ranges);
    CHECK(base.flushed && base.status == publish_status_t::published && base.ref_moved);
    CHECK(base.node_puts.size() == leaves + 1u); // Leaves first, one radix parent last.
    CHECK(base.commit_puts >= 1 && base.slot_puts >= 1);
    if (mode == fault_mode_t::serial)
        return;

    const auto got = run_once(leaves, mode, base);
    if (mode == fault_mode_t::rendezvous) {
        CHECK(got.flushed && got.status == publish_status_t::published && got.ref_moved);
        CHECK(got.node_puts.size() == leaves + 1u && got.commit_puts >= 1 && got.slot_puts >= 1);
        return;
    }
    // The failure must surface at publish: nothing above the failed sibling may be written, and the
    // branch stays where it was. got.flushed is not asserted.
    const auto &parent = base.node_puts.back();
    CHECK(got.status != publish_status_t::published && !got.ref_moved);
    CHECK(std::ranges::find(got.node_puts, parent) == got.node_puts.end());
    CHECK(got.commit_puts == 0 && got.slot_puts == 0);
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 2);
        std::string_view which = argv[1];
        const bool       odd   = which.starts_with("odd_");
        if (odd)
            which.remove_prefix(4);
        fault_mode_t mode;
        if (which == "serial")
            mode = fault_mode_t::serial;
        else if (which == "rendezvous")
            mode = fault_mode_t::rendezvous;
        else if (which == "fail_first")
            mode = fault_mode_t::fail_first;
        else if (which == "fail_second")
            mode = fault_mode_t::fail_second;
        else
            throw failure_t("unknown case");
        run_case(odd ? 3 : 2, mode);
    });
}
