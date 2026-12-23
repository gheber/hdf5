// M7.8: a transport experiment, not publication. Only the loopback build is a CTest.
#include <array>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <future>
#include <spawn.h>
#include <sys/wait.h>

#include "objstore_vfd.h"
#include "s3_ref_store.hpp"
#include "store_test_common.hpp"
#ifndef OBJSTORE_LIVE_S3_WRITE
#include "s3_ref_emulator.hpp"
#endif

namespace {
using namespace objstore;
using namespace objstore_test;
using m7_s3::live_write_config_t;
using bytes_t             = std::vector<std::byte>;
constexpr hsize_t count   = 8192;
constexpr size_t  page    = 4096;
constexpr char    name[]  = "m78.h5";
constexpr char    probe[] = "etag-probe";

std::string
new_prefix()
{
    using namespace std::chrono;
    const auto stamp = duration_cast<nanoseconds>(system_clock::now().time_since_epoch());
    return "experiments/publish/" + std::to_string(stamp.count());
}

// Capture the default-format HDF5 image in memory. No local file, external base or writable VFD.
bytes_t
image()
{
    hid_t p = H5Pcreate(H5P_FILE_ACCESS);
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
    CHECK(n > 0 && size_t(n) <= k_node_fanout_m1 * page);
    bytes_t bytes(n);
    CHECK(H5Fget_file_image(file, bytes.data(), bytes.size()) == n && H5Fclose(file) >= 0);
    return bytes;
}

sha256_t
fixture(s3_ref_store_t &store)
{
    auto put = [&](immutable_kind_t kind, const bytes_t &bytes) {
        const auto digest = sha256(bytes).value();
        const auto id     = format_hex64(digest);
        for (bool created : {true, false}) {
            const auto receipt = store.put_immutable(kind, id, bytes);
            CHECK(receipt && receipt->created == created && receipt->sha256 == digest &&
                  receipt->size == bytes.size());
        }
        std::printf("%s/%s bytes=%zu create and duplicate verified\n", kind_prefix(kind).data(), id.c_str(),
                    bytes.size());
        return digest;
    };
    auto     bytes = image();
    commit_t commit;
    commit.eof    = bytes.size();
    commit.branch = "fixture";
    commit.op_id.fill(1);
    commit.height = 1;
    bytes.resize((bytes.size() + page - 1) / page * page);
    const auto pack = put(immutable_kind_t::pack, encode_pack(commit.page_log2, bytes).value());
    node_t     leaf;
    for (size_t i = 0; i < bytes.size() / page; ++i)
        leaf.slots[i] = {slot_kind_t::page, pack, k_pack_header_bytes + i * page};
    commit.root_node_id = put(immutable_kind_t::node, encode_node(leaf).value());
    return put(immutable_kind_t::commit, encode_commit(commit).value());
}

void
read_exact(const live_write_config_t &run, const char *tip)
{
    CHECK(m7_s3::valid_run(run) && validate_object_id(tip));
    const auto     cfg = run_reader(run);
    os_s3_config_t s3{cfg.bucket.c_str(),
                      cfg.region.c_str(),
                      cfg.lineage_prefix.c_str(),
                      cfg.external_prefix.c_str(),
                      nullptr,
                      0,
                      cfg.loopback_port};
    os_store_t    *store = nullptr;
    os_txn_t      *txn   = nullptr;
    CHECK(os_store_open_s3(&s3, nullptr, nullptr, &store) == OS_OK);
    CHECK(os_begin(store, OS_UPDATE, probe, nullptr, name, 1, &txn) == OS_REFUSED && !txn);
    CHECK(os_begin(store, OS_COMMIT, tip, nullptr, name, 1, &txn) == OS_OK);
    hid_t p = H5Pcreate(H5P_FILE_ACCESS), file = -1;
    CHECK(p >= 0 && H5Pset_fapl_objstore(p, txn) >= 0);
    CHECK(os_open(txn, p, &file) == OS_OK && H5Pclose(p) >= 0);
    os_info_t info{};
    CHECK(os_info(txn, &info) == OS_OK && std::string_view(info.pin) == tip);
    hid_t d = H5Dopen2(file, "values", H5P_DEFAULT);
    CHECK(d >= 0);
    hid_t   space = H5Dget_space(d);
    hsize_t n     = 0;
    CHECK(space >= 0 && H5Sget_simple_extent_ndims(space) == 1 &&
          H5Sget_simple_extent_dims(space, &n, nullptr) == 1 && n == count);
    std::array<int, count> values{};
    CHECK(H5Dread(d, H5T_NATIVE_INT, space, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
    for (size_t i = 0; i < values.size(); ++i)
        CHECK(values[i] == 3 * int(i) - 100);
    CHECK(H5Sclose(space) >= 0 && H5Dclose(d) >= 0 && os_close(txn) == OS_OK);
    CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK && os_store_free(&store) == OS_OK);
    std::printf("fresh all-S3 H5Dread pin=%s verified %zu values\n", tip, values.size());
}

void
fresh_reader(live_write_config_t run, std::string tip)
{
    std::string exe = "/proc/self/exe", role = "--read-exact", port = std::to_string(run.loopback_port);
    char       *args[] = {exe.data(),        role.data(), run.bucket.data(), run.region.data(),
                          run.prefix.data(), tip.data(),  port.data(),       nullptr};
    pid_t       pid;
    CHECK(posix_spawn(&pid, exe.c_str(), nullptr, nullptr, args, environ) == 0);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// Only this disposable key receives a replay of old bytes. Never call the publication protocol.
bool
probe_etag(s3_ref_store_t &store, const sha256_t &tip)
{
    auto body = [&](unsigned generation) {
        ref_head_t head{tip};
        head.incarnation.fill(1);
        head.generation.fill(generation);
        return encode_ref(head).value();
    };
    auto verify = [&](const auto &expected, const put_ref_result_t &put) {
        CHECK(put.outcome == cas_outcome_t::ok && !put.version_token.empty());
        const auto get = store.get_ref(probe);
        CHECK(get && get->version_token == put.version_token && std::ranges::equal(get->body, expected));
    };
    const auto a = body(1), b = body(2), c = body(3);
    const auto initial = store.put_ref(probe, a, if_none_match_star_t{});
    verify(a, initial);
    CHECK(store.put_ref(probe, b, if_none_match_star_t{}).outcome == cas_outcome_t::lost);
    verify(a, initial);
    const if_match_t original{initial.version_token};
    std::barrier     start(2);
    auto             compete = [&](const auto &target) {
        start.arrive_and_wait();
        return store.put_ref(probe, target, original);
    };
    auto        left   = std::async(std::launch::async, [&] { return compete(b); });
    auto        right  = compete(c);
    auto        first  = left.get();
    const bool  won    = first.outcome == cas_outcome_t::ok;
    const auto &winner = won ? first : right;
    const auto &next = won ? b : c, &delayed = won ? c : b;
    const auto &loser = won ? right : first;
    if (winner.outcome != cas_outcome_t::ok || loser.outcome != cas_outcome_t::lost)
        std::fprintf(stderr, "inconclusive competition: first=%s second=%s; no retry\n",
                     first.message.c_str(), right.message.c_str());
    CHECK(loser.outcome == cas_outcome_t::lost);
    verify(next, winner);
    CHECK(store.put_ref(probe, delayed, original).outcome == cas_outcome_t::lost);
    verify(next, winner);
    std::puts("ref created; duplicate=412 competition=200/412 stale=412");

    const auto restored = store.put_ref(probe, a, if_match_t{winner.version_token});
    verify(a, restored);
    const bool reused =
        restored.version_token == initial.version_token || restored.version_token == winner.version_token;
    std::printf("A-B-A ETag reused=%s; writable admission=NEGATIVE (%s)\n", reused ? "yes" : "no",
                reused ? "ETag reuse" : "a sample cannot establish non-reuse");
    const auto replay = store.put_ref(probe, delayed, original);
    CHECK(replay.outcome == cas_outcome_t::ok || replay.outcome == cas_outcome_t::lost);
    const bool accepted = replay.outcome == cas_outcome_t::ok;
    std::printf("original If-Match after restore=%s\n", accepted ? "accepted (200)" : "rejected (412)");
    verify(accepted ? delayed : a, accepted ? replay : restored);
    CHECK(accepted == (restored.version_token == original.expected_token));
    return reused;
}

bool
qualify(const live_write_config_t &run)
{
    CHECK(run.allow_write && m7_s3::valid_run(run));
    std::printf("M7.8 bucket=%s region=%s prefix=%s (retained, no deletes)\n", run.bucket.c_str(),
                run.region.c_str(), run.prefix.c_str());
    auto store = s3_ref_store_t::reserve(run);
    CHECK(store && "reservation refused, collision or incomplete response; do not resume this prefix");
    CHECK(store->capabilities().writable_refs && !store->capabilities().non_reusable_tokens);
    auto tip = fixture(*store);
    fresh_reader(run, format_hex64(tip));
    const bool reused = probe_etag(*store, tip);
    CHECK(!store->capabilities().non_reusable_tokens);
    return reused;
}

#ifndef OBJSTORE_LIVE_S3_WRITE
void
offline(s3_ref_emulator_t::tokens_t mode)
{
    s3_ref_emulator_t   server;
    live_write_config_t run{"bucket", "us-east-1", new_prefix(), true, server.port};
    server.mixed      = true;
    server.tokens     = mode;
    server.run_prefix = run.prefix + "/";
    server.start();
    CHECK(qualify(run) == (mode == s3_ref_emulator_t::tokens_t::content));
    CHECK(!s3_ref_store_t::reserve(run));
    server.stop();
    CHECK(!server.violations && !server.signed_requests && server.objects.size() == 5);
    CHECK(server.log.front().key == server.run_prefix + "_reserved" && server.log.front().applied);
    CHECK(server.log.back().key == server.log.front().key && server.log.back().status == 412);
    size_t      puts = 0, ranges = 0, matches = 0;
    std::string original;
    for (const auto &r : server.log) {
        CHECK(r.key.starts_with(server.run_prefix));
        if (r.method == "PUT" && r.key.ends_with("/etag-probe") && !r.if_match.empty()) {
            if (matches == 0)
                original = r.if_match;
            CHECK((r.if_match == original) == (matches != 3));
            ++matches;
        }
        if (r.key.starts_with(server.run_prefix + "lineage/") && !r.key.ends_with("/etag-probe")) {
            if (r.method == "PUT") {
                CHECK(r.if_none_match == "*" && r.status == (puts % 2 ? 412 : 200));
                ++puts;
            }
            if (r.status == 206 && r.key.contains("/packs/"))
                ++ranges;
        }
    }
    CHECK(puts == 6 && ranges > 0 && matches == 5);
}

void
guards()
{
    s3_ref_emulator_t   server;
    live_write_config_t run{"bucket", "us-east-1", new_prefix(), false, server.port};
    server.run_prefix = run.prefix + "/";
    server.start();
    CHECK(!m7_s3::connect_live_write(run));
    run.allow_write = true;
    for (auto suffix : {"/..", "/", "?", "%2f", "//nested"}) {
        auto bad = run;
        bad.prefix += suffix;
        CHECK(!m7_s3::connect_live_write(bad));
    }
    auto client = m7_s3::connect_live_write(run);
    CHECK(client);
    for (auto key : {"../other", "lineage/refs/main", "lineage/packs/../bad", "lineage/nodes/short",
                     "lineage/commits/%2e%2e", "_reserved"}) {
        CHECK(!client->request(false, key, {}, {}, 1).ok);
        CHECK(!client->ref_request("PUT", key, "*", {}, "x", 4096).ok);
    }
    const auto key = "lineage/refs/etag-probe";
    CHECK(!client->ref_request("PUT", key, {}, "\"abc\"", "x", 4096).ok);
    CHECK(client->ref_request("PUT", key, "*", {}, "x", 4096).status == 200);
    for (auto bad : {"", "*", "unquoted", "\"a\",\"b\"", "\"a\r\nb\""})
        CHECK(!client->ref_request("PUT", key, {}, bad, "x", 4096).ok);
    CHECK(!client->ref_request("DELETE", key, {}, {}, {}, 4096).ok);
    server.stop();
    CHECK(server.log.size() == 2 && !server.violations);

    // A lost success reply leaves the run occupied; neither attempt yields a usable writer.
    s3_ref_emulator_t lost;
    run.loopback_port = lost.port;
    lost.run_prefix   = run.prefix + "/";
    lost.fault_next(s3_ref_emulator_t::fault_t::drop_reply_after_apply);
    lost.start();
    CHECK(!m7_s3::connect_live_write(run));
    CHECK(!m7_s3::connect_live_write(run));
    lost.stop();
    CHECK(!lost.violations && lost.log.size() == 2 && lost.log[0].applied && lost.log[1].status == 412);
}
#endif
} // namespace

int
main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    return objstore_test::run_test_main([&] {
        if (argc == 7 && std::string_view(argv[1]) == "--read-exact") {
            const auto port = std::stoul(argv[6]);
#ifdef OBJSTORE_LIVE_S3_WRITE
            CHECK(port == 0 && std::string_view(argv[6]) == "0");
#else
            CHECK(port > 0 && port <= 65535);
#endif
            read_exact({argv[2], argv[3], argv[4], false, unsigned(port)}, argv[5]);
            return;
        }
#ifdef OBJSTORE_LIVE_S3_WRITE
        if (argc != 4 || std::string_view(argv[1]) != "--allow-live-s3-write") {
            std::fprintf(stderr, "usage: %s --allow-live-s3-write BUCKET REGION\n", argv[0]);
            throw failure_t("live writes require explicit opt-in");
        }
        qualify({argv[2], argv[3], new_prefix(), true});
#else
        CHECK(argc == 1);
        guards();
        offline(s3_ref_emulator_t::tokens_t::content);
        offline(s3_ref_emulator_t::tokens_t::unique);
#endif
    });
}
