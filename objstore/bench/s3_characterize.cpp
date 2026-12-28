// M7.9d: one pinned M7.8 image, one production store, four independent native sessions.
#include <array>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "objstore/object_store.hpp"
#include "objstore_vfd.h"
#include "s3_http_telemetry.hpp"
#include "store_test_common.hpp"
#ifndef OBJSTORE_LIVE_S3_BENCH
#include "objstore/format.hpp"
#include "s3_ref_emulator.hpp"
#endif

namespace {
using namespace objstore;
using namespace objstore_bench;

constexpr char    region[] = "us-east-2";
constexpr char    prefix[] = "experiments/publish/1797980045726985879";
constexpr char    name[]   = "m78.h5";
constexpr hsize_t count = 8192, start = 4096, slab = 16;
constexpr size_t  pages = 9;
static_assert(start + slab <= count && sizeof(int) == 4 &&
              (2048 + count * sizeof(int) + 4095) / 4096 == pages);

#ifdef OBJSTORE_LIVE_S3_BENCH
// The retained synthetic fixture in docs/history/m7-writable-qualification.md. No ref or marker lookup.
constexpr char pin[] = "62076f4c3dcf01a4e82049565ebbe84cf863de610494e8e01941f28ddc3fc11c";

bool
valid_bucket(std::string_view bucket)
{
    return bucket.size() >= 3 && bucket.size() <= 63 &&
           bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") == std::string_view::npos &&
           bucket.find_first_of("-.") != 0 && bucket.find_last_of("-.") != bucket.size() - 1 &&
           !bucket.contains("..") && !bucket.contains(".-") && !bucket.contains("-.");
}
#else
using objstore_test::s3_ref_emulator_t;
using bytes_t = std::vector<std::byte>;

// Match tests/native/s3_qualification.cpp::image and fixture. Seed the emulator directly, before
// starting its listener. HDF5 object timestamps can differ; always address the actual encoded bytes.
std::string
seed(s3_ref_emulator_t &server)
{
    constexpr size_t page = 4096;
    hid_t            p    = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_fapl_core(p, page, false) >= 0);
    hid_t file = H5Fcreate(name, H5F_ACC_TRUNC, H5P_DEFAULT, p);
    CHECK(file >= 0 && H5Pclose(p) >= 0);
    hid_t space = H5Screate_simple(1, &count, nullptr);
    CHECK(space >= 0);
    hid_t d = H5Dcreate2(file, "values", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    std::array<int, count> values;
    for (size_t i = 0; i < values.size(); ++i)
        values[i] = 3 * int(i) - 100;
    CHECK(d >= 0 && H5Dwrite(d, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
    CHECK(H5Dclose(d) >= 0 && H5Sclose(space) >= 0 && H5Fflush(file, H5F_SCOPE_GLOBAL) >= 0);
    const auto n = H5Fget_file_image(file, nullptr, 0);
    CHECK(n == 2048 + 4 * count);
    bytes_t bytes(n);
    CHECK(H5Fget_file_image(file, bytes.data(), bytes.size()) == n && H5Fclose(file) >= 0);

    server.immutable_only = true;
    server.run_prefix     = std::string(prefix) + "/";
    auto add              = [&](immutable_kind_t kind, const bytes_t &body, size_t expected) {
        CHECK(body.size() == expected);
        const auto digest = sha256(body).value();
        const auto id     = format_hex64(digest);
        const auto key    = server.run_prefix + "lineage/" + std::string(kind_prefix(kind)) + "/" + id;
        s3_ref_emulator_t::entry_t entry{{reinterpret_cast<const char *>(body.data()), body.size()},
                                         "\"" + id + "\""};
        CHECK(validate_object_id(id) && server.objects.emplace(key, std::move(entry)).second);
        return digest;
    };
    commit_t commit;
    commit.eof    = bytes.size();
    commit.branch = "fixture";
    commit.op_id.fill(1);
    commit.height = 1;
    bytes.resize((bytes.size() + page - 1) / page * page);
    const auto pack = add(immutable_kind_t::pack, encode_pack(commit.page_log2, bytes).value(), 36964);
    node_t     leaf;
    for (size_t i = 0; i < bytes.size() / page; ++i)
        leaf.slots[i] = {slot_kind_t::page, pack, k_pack_header_bytes + i * page};
    // The loopback writer uses the current codec, unlike the retained dense live fixture.
    constexpr auto leaf_bytes = k_node_header_bytes + k_node_bitmap_bytes + pages * k_node_slot_bytes;
    commit.root_node_id       = add(immutable_kind_t::node, encode_node(leaf).value(), leaf_bytes);
    return format_hex64(add(immutable_kind_t::commit, encode_commit(commit).value(), 195));
}

// Exercise the actual transport gate. Only the rejected calls reach the client;
// check_server below would see any dispatch outside the measured phases.
void
check_admission(unsigned port, const std::string &key, size_t max_calls)
{
    auto client = m7_s3::connect("bucket", region, port);
    CHECK(client);
    for (bool put : {false, true}) {
        http_collector_t       collector(false, max_calls);
        http_telemetry_scope_t scope(collector);
        if (!put) {
            for (size_t i = 0; i < max_calls; ++i) {
                CHECK(http_collector_t::admit(m7_s3::http_method_t::get, &collector));
                http_collector_t::on_exchange({}, &collector);
            }
            CHECK(collector.all_exchanges().size() == max_calls);
        }
        const auto reply = put ? client->ref_request("PUT", key, "*", {}, "denied", 4096)
                               : client->request(true, key, {}, {}, 0);
        CHECK(!reply.ok && !reply.status);
        bool denied = false;
        try {
            collector.clear_phase();
        }
        catch (const std::runtime_error &) {
            denied = true;
        }
        CHECK(denied); // An empty response alone does not prove the collector rejected it.
    }
}

void
check_server(const s3_ref_emulator_t &server, const std::vector<m7_s3::http_exchange_t> &events)
{
    CHECK(!server.violations && !server.signed_requests && server.objects.size() == 3);
    CHECK(server.log.size() == events.size());
    for (size_t i = 0; i < events.size(); ++i) {
        const auto &r = server.log[i];
        const auto &e = events[i];
        CHECK(server.objects.contains(r.key) && !r.applied);
        CHECK(r.method == (e.method == m7_s3::http_method_t::head ? "HEAD" : "GET"));
        CHECK(r.status == e.status && (r.status == 206) == e.ranged && r.body_bytes == e.request_body_bytes &&
              r.response_body_bytes == e.response_body_bytes);
    }
}
#endif

void
measure(http_collector_t &collector, const char *bucket, unsigned port, const char *tip, std::ostream &csv,
        bool cache)
{
    CHECK(validate_object_id(tip) && !native_test::trace().enabled);
    const auto lineage = std::string(prefix) + "/lineage", external = std::string(prefix) + "/external";
    const os_s3_config_t cfg{bucket, region, lineage.c_str(), external.c_str(), nullptr, 0, port};
    os_store_t          *store = nullptr;
    CHECK(os_store_open_s3(&cfg, nullptr, nullptr, &store) == OS_OK);
    size_t calls = 0;
    csv << "trial,phase,logical_bytes," << k_http_csv_header << '\n';
    for (unsigned trial = 0; trial <= 3; ++trial) {
        auto phase = [&](const char *label, size_t logical_bytes, auto fn) {
            const auto row = collector.measure_phase(fn);
            CHECK(!row.s3_put_total_calls && !row.request_body_bytes && !row.s3_get_404_calls &&
                  !row.s3_read_other_calls);
            calls += row.s3_http_total_calls;
            csv << trial << ',' << label << ',' << logical_bytes << ',';
            row.write_csv(csv);
            csv << '\n';
            return row.response_2xx_bytes;
        };
        os_txn_t  *txn = nullptr;
        hid_t      d = -1, space = -1;
        const auto opened = phase("open", 0, [&] {
            CHECK((cache ? os_begin_read_cached(store, OS_COMMIT, tip, name, 1, pages, &txn)
                         : os_begin(store, OS_COMMIT, tip, nullptr, name, 1, &txn)) == OS_OK);
            hid_t p = H5Pcreate(H5P_FILE_ACCESS), file = -1;
            CHECK(p >= 0 && H5Pset_fapl_objstore(p, txn) >= 0);
            CHECK(os_open(txn, p, &file) == OS_OK && H5Pclose(p) >= 0);
            d = H5Dopen2(file, "values", H5P_DEFAULT);
            CHECK(d >= 0);
            space = H5Dget_space(d);
            CHECK(space >= 0);
        });
        os_info_t  info{};
        CHECK(opened > 0 && os_info(txn, &info) == OS_OK && std::string_view(info.pin) == tip);
        hsize_t n = 0;
        CHECK(H5Sget_simple_extent_ndims(space) == 1 && H5Sget_simple_extent_dims(space, &n, nullptr) == 1 &&
              n == count);
        hid_t type = H5Dget_type(d);
        CHECK(type >= 0 && H5Tequal(type, H5T_STD_I32LE) > 0 && H5Tclose(type) >= 0);
        hid_t mem = H5Screate_simple(1, &slab, nullptr);
        CHECK(mem >= 0 && H5Sselect_hyperslab(space, H5S_SELECT_SET, &start, nullptr, &slab, nullptr) >= 0);

        // Read the identical selection twice before the full scan can prime the data cache.
        auto read = [&](const char *label, hid_t memory, hid_t selection, auto &values, size_t first) {
            values.fill(0);
            phase(label, values.size() * sizeof(int), [&] {
                CHECK(H5Dread(d, H5T_NATIVE_INT, memory, selection, H5P_DEFAULT, values.data()) >= 0);
            });
            for (size_t i = 0; i < values.size(); ++i)
                CHECK(values[i] == 3 * int(first + i) - 100);
        };
        std::array<int, slab>  small;
        std::array<int, count> full;
        read("slab_cold", mem, space, small, start);
        read("slab_repeat", mem, space, small, start);
        read("full", H5S_ALL, H5S_ALL, full, 0);
        phase("close", 0, [&] {
            CHECK(H5Sclose(mem) >= 0 && H5Sclose(space) >= 0 && H5Dclose(d) >= 0);
            CHECK(os_close(txn) == OS_OK && os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
        });
    }
    CHECK(os_store_free(&store) == OS_OK);
    // No unaccounted requests in setup, verification or teardown.
    CHECK(calls == collector.all_exchanges().size());
}

// Opt-in --sweep. Fixed hard bounds, far below any budget: the collector refuses the 2049th HTTP
// request before dispatch (8 sessions of 186 requests = 1488 expected), PUT is never admitted, and
// the cumulative successful response body (about 1.3 MB expected) is checked after every phase.
constexpr size_t sweep_page = 4096, sweep_trials = 7, sweep_max_requests = 2048, sweep_max_body = 4u << 20;
struct sweep_read_t {
    const char *label;
    size_t      byte, ints, reads; // absolute file byte of the first int; ints per read; adjacent reads
};
// Page 0 holds HDF5 metadata in 0..2047 (read by open) and dataset bytes 2048..4095; pages 1..8
// hold the rest of the dataset (4096..34815). Each geometry read before full32k targets disjoint
// pages in 1..8 so phases stay independent even if a lower layer ever caches pages.
constexpr sweep_read_t sweep_reads[] = {
    {"within64", 2 * sweep_page + 256, 16, 1}, {"straddle64", 5 * sweep_page - 32, 16, 1},
    {"aligned4k", 6 * sweep_page, 1024, 1},    {"shifted4k", 7 * sweep_page + 4, 1024, 1},
    {"small16x64", sweep_page + 512, 16, 16},  {"contig1024", 3 * sweep_page + 512, 256, 1},
};

void
measure_sweep(http_collector_t &collector, const char *bucket, unsigned port, const char *tip,
              std::ostream &csv, bool cache)
{
    CHECK(validate_object_id(tip) && !native_test::trace().enabled);
    const auto lineage = std::string(prefix) + "/lineage", external = std::string(prefix) + "/external";
    const os_s3_config_t cfg{bucket, region, lineage.c_str(), external.c_str(), nullptr, 0, port};
    os_store_t          *store = nullptr;
    CHECK(os_store_open_s3(&cfg, nullptr, nullptr, &store) == OS_OK);
    size_t calls = 0, body = 0;
    csv << "trial,phase,logical_bytes,file_offset," << k_http_csv_header << '\n';
    for (unsigned trial = 0; trial <= sweep_trials; ++trial) { // trial 0 is the excluded warmup
        auto phase = [&](const char *label, size_t logical_bytes, size_t file_offset, auto fn) {
            const auto row = collector.measure_phase(fn);
            CHECK(!row.s3_put_total_calls && !row.request_body_bytes && !row.s3_get_404_calls &&
                  !row.s3_read_other_calls);
            calls += row.s3_http_total_calls;
            body += row.response_2xx_bytes;
            CHECK(calls <= sweep_max_requests && body <= sweep_max_body);
            csv << trial << ',' << label << ',' << logical_bytes << ',' << file_offset << ',';
            row.write_csv(csv);
            csv << '\n';
            return row.response_2xx_bytes;
        };
        os_txn_t  *txn = nullptr;
        hid_t      d = -1, space = -1;
        const auto opened = phase("open", 0, 0, [&] {
            CHECK((cache ? os_begin_read_cached(store, OS_COMMIT, tip, name, 1, pages, &txn)
                         : os_begin(store, OS_COMMIT, tip, nullptr, name, 1, &txn)) == OS_OK);
            hid_t p = H5Pcreate(H5P_FILE_ACCESS), file = -1;
            CHECK(p >= 0 && H5Pset_fapl_objstore(p, txn) >= 0);
            CHECK(os_open(txn, p, &file) == OS_OK && H5Pclose(p) >= 0);
            d = H5Dopen2(file, "values", H5P_DEFAULT);
            CHECK(d >= 0);
            space = H5Dget_space(d);
            CHECK(space >= 0);
        });
        os_info_t  info{};
        CHECK(opened > 0 && os_info(txn, &info) == OS_OK && std::string_view(info.pin) == tip);
        hsize_t n = 0;
        CHECK(H5Sget_simple_extent_ndims(space) == 1 && H5Sget_simple_extent_dims(space, &n, nullptr) == 1 &&
              n == count);
        hid_t type = H5Dget_type(d);
        CHECK(type >= 0 && H5Tequal(type, H5T_STD_I32LE) > 0 && H5Tclose(type) >= 0);
        // The data are one contiguous extent at this file address; every phase below is derived from it.
        const haddr_t off = H5Dget_offset(d);
        CHECK(off != HADDR_UNDEF && off == 2048 && off % sizeof(int) == 0 &&
              H5Dget_storage_size(d) == count * sizeof(int));
        unsigned touched_pages = 1u; // page 0 is read by open; geometry reads partition pages 1..8
        for (const auto &r : sweep_reads) {
            const size_t bytes = r.ints * r.reads * sizeof(int), last = r.byte + bytes - 1;
            CHECK(r.byte >= off && last < off + count * sizeof(int) && r.reads <= 16 &&
                  (r.byte - off) % sizeof(int) == 0);
            for (size_t page = r.byte / sweep_page; page <= last / sweep_page; ++page) {
                CHECK(page < pages && !(touched_pages & (1u << page)));
                touched_pages |= 1u << page;
            }
            if (std::string_view(r.label) == "within64")
                CHECK(r.byte / sweep_page == last / sweep_page);
            if (std::string_view(r.label) == "straddle64")
                CHECK(r.byte / sweep_page + 1 == last / sweep_page);
            if (std::string_view(r.label) == "aligned4k")
                CHECK(r.byte % sweep_page == 0 && last % sweep_page == sweep_page - 1);
            if (std::string_view(r.label) == "shifted4k")
                CHECK(r.byte % sweep_page == sizeof(int));
            const size_t     first = (r.byte - off) / sizeof(int);
            const hsize_t    len   = r.ints;
            hid_t            mem   = H5Screate_simple(1, &len, nullptr);
            std::vector<int> values(r.ints * r.reads, 0);
            CHECK(mem >= 0);
            phase(r.label, bytes, r.byte, [&] { // Selection calls are inside the timed region.
                for (size_t k = 0; k < r.reads; ++k) {
                    const hsize_t at = first + k * r.ints;
                    CHECK(H5Sselect_hyperslab(space, H5S_SELECT_SET, &at, nullptr, &len, nullptr) >= 0);
                    CHECK(H5Dread(d, H5T_NATIVE_INT, mem, space, H5P_DEFAULT, values.data() + k * r.ints) >=
                          0);
                }
            });
            for (size_t i = 0; i < values.size(); ++i)
                CHECK(values[i] == 3 * int(first + i) - 100);
            CHECK(H5Sclose(mem) >= 0);
        }
        CHECK(touched_pages == (1u << pages) - 1);
        std::array<int, count> full;
        full.fill(0);
        phase("full32k", full.size() * sizeof(int), off,
              [&] { CHECK(H5Dread(d, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, full.data()) >= 0); });
        for (size_t i = 0; i < full.size(); ++i)
            CHECK(full[i] == 3 * int(i) - 100);
        phase("close", 0, 0, [&] {
            CHECK(H5Sclose(space) >= 0 && H5Dclose(d) >= 0);
            CHECK(os_close(txn) == OS_OK && os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
        });
    }
    CHECK(os_store_free(&store) == OS_OK);
    CHECK(calls == collector.all_exchanges().size());
}
} // namespace

int
main(int argc, char **argv)
{
#ifdef OBJSTORE_LIVE_S3_BENCH
    if ((argc != 4 && !(argc == 5 && std::string_view(argv[4]) == "--sweep")) ||
        std::string_view(argv[1]) != "--allow-live-s3-read" || !valid_bucket(argv[2]) ||
        std::string_view(argv[3]) != region) {
        std::fputs("usage: bench_s3_live --allow-live-s3-read BUCKET us-east-2 [--sweep]\n", stderr);
        return 2;
    }
    const bool sweep = argc == 5, cache = false; // No cache in live mode.
#else
    bool sweep = false, cache = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--sweep" && !sweep)
            sweep = true;
        else if (arg == "--cache" && !cache)
            cache = true;
        else {
            std::fputs("usage: bench_s3_loopback [--sweep] [--cache]\n", stderr);
            return 2;
        }
    }
#endif
    try {
        CHECK(H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr) >= 0);
        std::ostringstream csv;
        csv.exceptions(std::ios::failbit | std::ios::badbit);
        const size_t           max_calls = sweep ? sweep_max_requests : 512;
        http_collector_t       collector(false, max_calls);
        http_telemetry_scope_t scope(collector);
#ifdef OBJSTORE_LIVE_S3_BENCH
        (sweep ? measure_sweep : measure)(collector, argv[2], 0, pin, csv, cache);
#else
        s3_ref_emulator_t server;
        const auto        pin = seed(server);
        const auto        key = server.objects.begin()->first;
        server.start();
        check_admission(server.port, key, max_calls);
        (sweep ? measure_sweep : measure)(collector, "bucket", server.port, pin.c_str(), csv, cache);
        server.stop();
        check_server(server, collector.all_exchanges());
#endif
        std::cout << csv.str() << std::flush;
        return std::cout ? 0 : 1;
    }
    catch (...) {
        std::fputs("S3 characterization incomplete; no retry\n", stderr);
        return 1;
    }
}
