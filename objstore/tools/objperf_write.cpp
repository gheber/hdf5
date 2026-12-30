#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/stat.h>
#ifdef OBJSTORE_LIVE_S3_SLOTS
#include <cerrno>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#endif
#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore/publication_journal.hpp"
#include "objperf_jsonl.hpp"
#include "objstore_vfd.h"
#include "objperf_s3.hpp"
#include "objperf_writer_http.hpp"

namespace {
namespace fs   = std::filesystem;
using timer_t_ = std::chrono::steady_clock;

void
check(bool ok, const char *what)
{
    if (!ok)
        throw std::runtime_error(what);
}

struct handle_t {
    hid_t id;
    herr_t (*release)(hid_t);
    handle_t(hid_t h, herr_t (*fn)(hid_t)) : id(h), release(fn)
    {
        check(id >= 0, "HDF5 open/create");
    }
    handle_t(const handle_t &) = delete;
    ~handle_t()
    {
        if (id >= 0)
            release(id);
    }
    void
    close()
    {
        check(release(id) >= 0, "HDF5 close");
        id = -1;
    }
};

struct store_t {
    os_store_t *ptr = nullptr;
    ~store_t()
    {
        if (ptr)
            os_store_free(&ptr);
    }
};

void
report_unknown(const fs::path &root, const char *operation, const char *attempted, std::string_view reason)
{
    std::fprintf(stderr,
                 "OS_UNKNOWN: unresolved publication operation=%s attempted=%s journal=%s reason=%.*s; "
                 "preserve the journal, no automatic retry\n",
                 *operation ? operation : "unavailable", *attempted ? attempted : "unavailable",
                 (root / "journal").c_str(), int(reason.size()), reason.data());
}

struct transaction_t {
    os_txn_t *ptr = nullptr;
    ~transaction_t()
    {
        if (ptr) {
            os_info_t info{};
            if (os_info(ptr, &info) == OS_OK && info.state == OS_UNRESOLVED) {
                // Never abort an unresolved publication. A failed detach keeps the owner until exit.
                if (std::string_view(info.reason) == "journal_uncertain" || os_detach(ptr) != OS_OK)
                    std::fprintf(stderr, "unresolved publication not detached\n");
                else if (os_free(&ptr) != OS_OK)
                    std::fprintf(stderr, "failed to free detached writer\n");
                return;
            }
            os_decide(ptr, 0);
            os_release(ptr);
            os_abort(ptr);
            os_free(&ptr);
        }
    }
    os_info_t
    published_info(os_result_t status, const fs::path &root) const
    {
        os_info_t info{};
        check(os_info(ptr, &info) == OS_OK, "os_info after publish");
        if (status == OS_UNKNOWN)
            report_unknown(root, info.operation, info.attempted, info.reason);
        check(status == OS_OK && info.state == OS_PUBLISHED && info.attempted[0], "os_publish");
        return info;
    }
    hid_t
    open(os_store_t *store, const char *commit = nullptr, int policy = OS_MAP_FIXED)
    {
        check(os_begin_with_map(store, commit ? OS_COMMIT : OS_UPDATE, commit ? commit : "main", nullptr,
                                "objperf.h5", 1, policy, &ptr) == OS_OK,
              "os_begin");
        handle_t p(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
        hid_t    file;
        check(H5Pset_fapl_objstore(p.id, ptr) >= 0 && os_open(ptr, p.id, &file) == OS_OK, "os_open");
        p.close();
        return file; // Borrowed until os_close.
    }
    // Exact-commit reader through the verified page cache (verify=1). Writers keep using open().
    hid_t
    open_cached(os_store_t *store, const char *commit, size_t pages)
    {
        check(os_begin_read_cached(store, OS_COMMIT, commit, "objperf.h5", 1, pages, &ptr) == OS_OK && ptr,
              "os_begin_read_cached");
        os_info_t info{};
        check(os_info(ptr, &info) == OS_OK && std::string_view(commit) == info.pin,
              "reader pinned a different commit");
        handle_t p(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
        hid_t    file;
        check(H5Pset_fapl_objstore(p.id, ptr) >= 0 && os_open(ptr, p.id, &file) == OS_OK, "os_open reader");
        p.close();
        return file; // Borrowed until os_close.
    }
};

constexpr size_t verify_cache_pages = 256;

std::vector<std::byte>
base_image(const fs::path &root)
{
    const auto base = root / "external/base.h5";
    check(fs::create_directory(root / "external") && mkdir((root / "journal").c_str(), 0700) == 0,
          "create external and journal directories");
    handle_t p(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
    check(H5Pset_fapl_sec2(p.id) >= 0, "set sec2");
    handle_t file(H5Fcreate(base.c_str(), H5F_ACC_EXCL, H5P_DEFAULT, p.id), H5Fclose);
    file.close();
    p.close();
    std::ifstream          input(base, std::ios::binary);
    std::vector<std::byte> bytes(fs::file_size(base));
    check(!bytes.empty() && input.read(reinterpret_cast<char *>(bytes.data()), bytes.size()), "read base");
    return bytes;
}

void
check_setup(const objstore::publish_result_t &result, const fs::path &root, const char *what,
            objstore::session_t *writer = nullptr)
{
    using namespace objstore;
    if (result.status == publish_status_t::unknown || result.status == publish_status_t::journal_uncertain) {
        report_unknown(root, format_hex32(result.op).c_str(), format_hex64(result.commit_id).c_str(),
                       to_string(result.error.reason));
        // Genesis has no session. Only an installed intent permits a session to detach.
        if (writer && result.intent_digest && !writer->detach())
            std::fprintf(stderr, "unresolved publication not detached\n");
    }
    check(result.status == publish_status_t::published, what);
}

void
genesis(const fs::path &root, uint8_t page_log2)
{
    using namespace objstore;
    const auto     bytes   = base_image(root);
    auto           store   = local_store_t::open({root / "store", root / "external", true}).value();
    auto           journal = local_journal_t::open(root / "journal", {"objperf", {1}}).value();
    genesis_spec_t spec;
    spec.branch    = "main";
    spec.page_log2 = page_log2;
    spec.base      = commit_base_binding_t{"base.h5", {}, bytes.size(), sha256(bytes).value()};
    check_setup(create_genesis(*store, *journal, spec), root, "create genesis");
}

#ifdef OBJSTORE_LIVE_S3_SLOTS
void
s3_genesis(os_store_t &store, const std::vector<std::byte> &bytes, const fs::path &root, uint8_t page_log2,
           int policy)
{
    using namespace objstore;
    // A remote reader cannot resolve the local base. Publish the empty HDF5 image as native pages.
    genesis_spec_t spec;
    spec.branch    = "main";
    spec.page_log2 = page_log2;
    check_setup(create_genesis(*store.backend, *store.journal, spec), root, "create S3 genesis");
    engine_config_t cfg;
    if (policy == OS_MAP_SCOPED_ADAPTIVE)
        cfg.map_policy = map_policy_t::scoped_adaptive;
    auto writer = session_t::open_branch_write(*store.backend, *store.journal, spec.branch, cfg).value();
    check(writer->set_eoa(bytes.size()) && writer->write(0, bytes), "stage S3 base image");
    check_setup(writer->publish(), root, "publish S3 base image", writer.get());
}
#endif

bool
valid_target(std::string_view bucket, std::string_view region)
{
    constexpr std::string_view label = "abcdefghijklmnopqrstuvwxyz0123456789-";
    return bucket.size() >= 3 && bucket.size() <= 63 &&
           bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") == bucket.npos &&
           bucket.find_first_of("-.") != 0 && bucket.find_last_of("-.") != bucket.size() - 1 &&
           !bucket.contains("..") && !bucket.contains(".-") && !bucket.contains("-.") &&
           !(std::count(bucket.begin(), bucket.end(), '.') == 3 &&
             bucket.find_first_not_of("0123456789.") == bucket.npos) &&
           !region.empty() && region.size() <= 63 && region.find_first_not_of(label) == region.npos &&
           region.front() != '-' && region.back() != '-';
}

struct workload_t {
    uint32_t elements = 1048576, updates = 0, width = 1024;
    // Opt-in map experiments. The defaults are the established 4 KiB pages with the fixed map policy.
    uint32_t page_log2 = 12;
    int      map       = OS_MAP_FIXED;
    bool     bundle    = false; // Physical layout of the whole S3 lineage, including the base image.
    enum class mode_t { write, update, commit, append, history, mixed } mode = mode_t::write;
};

int64_t
dir_bytes(const fs::path &p)
{
    int64_t         n = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec))
            n += int64_t(it->file_size(ec));
    return n;
}

double
secs(timer_t_::time_point a, timer_t_::time_point b)
{
    return std::chrono::duration<double>(b - a).count();
}

struct target_t {
    std::string          bucket, region, prefix;
    unsigned             port;
    objperf::s3_limits_t limits;
    timer_t_::time_point deadline;
};

void
verify_versions(os_store_t *store, workload_t w, const std::vector<std::string> &commits, const auto &report)
{
    std::vector<uint32_t> data(w.elements);
    // Replay the expected changes only after all commits exist, including overlapping updates.
    std::vector<uint32_t> expected(w.elements);
    size_t                offset = 0;
    for (size_t v = 0; v < commits.size(); ++v) {
        for (size_t i = offset; i < offset + (v ? w.width : w.elements); ++i)
            expected[i] = uint32_t(i + v);
        if (v)
            offset = (offset + w.width) % (w.elements - w.width + 1);
        transaction_t tx;
        hid_t         file = tx.open_cached(store, commits[v].c_str(), verify_cache_pages);
        handle_t      d(H5Dopen2(file, "/data", H5P_DEFAULT), H5Dclose);
        handle_t      space(H5Dget_space(d.id), H5Sclose);
        handle_t      type(H5Dget_type(d.id), H5Tclose);
        check(H5Sget_simple_extent_ndims(space.id) == 1 &&
                  H5Sget_simple_extent_npoints(space.id) == w.elements &&
                  H5Tequal(type.id, H5T_STD_U32LE) > 0,
              "unexpected dataset shape or type");
        check(H5Dread(d.id, H5T_NATIVE_UINT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, data.data()) >= 0, "H5Dread");
        type.close();
        space.close();
        d.close();
        check(os_close(tx.ptr) == OS_OK && os_abort(tx.ptr) == OS_OK && os_free(&tx.ptr) == OS_OK,
              "close reader");
        if (data != expected)
            throw std::runtime_error("dataset mismatch at commit " + commits[v]);
        report(v);
    }
}

#ifdef OBJSTORE_LIVE_S3_SLOTS
void
verify_tip(os_store_t *store, const std::string &tip)
{
    const auto ref = objstore::read_ref(*store->backend, "main");
    check(ref && objstore::format_hex64(ref->head.tip_commit_id) == tip,
          "main does not resolve to the final commit");
}

#include "objperf_bundle.inc"
#endif

void
history(os_store_t *store, workload_t w, const objperf::output_t &out, const fs::path &root,
        objperf::writer_http_t *http, const objperf::prices_t &prices,
        [[maybe_unused]] const target_t &target)
{
    // S3 has one measured transaction. Keep its row open until all pinned reads have completed.
    std::optional<objperf::json_t> pending;
    objperf::counters_t            counters;
    using mode_t = workload_t::mode_t;
    std::vector<std::string> commits;
    std::set<std::string>    seen;
    std::vector<uint32_t>    data(w.elements);
    const hsize_t            extent    = w.elements;
    const auto               store_dir = root / "store";
    for (uint64_t v = 0; v <= w.updates; ++v) {
        const hsize_t count = v ? w.width : extent;
        const hsize_t start = v ? ((v - 1) * w.width) % (extent - count + 1) : 0;
        // Write mode times every version. Update and commit modes seed version 0 untimed.
        const bool timed = w.mode == mode_t::write || v;
        // Commit mode stages the update untimed and times only os_publish and os_free.
        const bool staged = w.mode == mode_t::commit && v;
        if (http)
            http->phase(timed ? "prepare" : "setup");
        for (size_t i = 0; i < count; ++i)
            data[i] = uint32_t(start + i + v);
        const int64_t     dir_before = out.jsonl && timed && !http ? dir_bytes(store_dir) : 0;
        objperf::timers_t t;
        transaction_t     tx;
        auto              t0   = timer_t_::now();
        hid_t             file = tx.open(store, nullptr, w.map);
        t.open                 = secs(t0, timer_t_::now());
        handle_t mem(H5Screate_simple(1, &count, nullptr), H5Sclose);
        handle_t d(
            v ? H5Dopen2(file, "/data", H5P_DEFAULT)
              : H5Dcreate2(file, "/data", H5T_STD_U32LE, mem.id, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT),
            H5Dclose);
        handle_t space(H5Dget_space(d.id), H5Sclose);
        check(H5Sselect_hyperslab(space.id, H5S_SELECT_SET, &start, nullptr, &count, nullptr) >= 0, "select");
        auto begin   = timer_t_::now();
        auto rc      = H5Dwrite(d.id, H5T_NATIVE_UINT32, mem.id, space.id, H5P_DEFAULT, data.data());
        auto written = timer_t_::now();
        check(rc >= 0, "H5Dwrite");
        t.write = secs(begin, written);
        space.close();
        mem.close();
        d.close();
        check(os_close(tx.ptr) == OS_OK, "close");
        auto closed = timer_t_::now();
        t.close     = secs(written, closed);
        check(os_decide(tx.ptr, 1) == OS_OK, "approve");
        auto decided = timer_t_::now();
        t.decide     = secs(closed, decided);
        if (http && timed) {
            http->phase("publish");
            decided = timer_t_::now();
        }
        auto status     = os_publish(tx.ptr);
        auto published  = timer_t_::now();
        t.publish       = secs(decided, published);
        const auto info = tx.published_info(status, root);
        check(seen.insert(info.attempted).second, "duplicate commit");
        commits.emplace_back(info.attempted);
        auto freeing = timer_t_::now();
        check(os_free(&tx.ptr) == OS_OK, "free writer");
        t.free = secs(freeing, timer_t_::now());
        if (staged)
            t.open = t.write = t.close = t.decide = std::nullopt;
        if (!timed)
            continue;
        if (out.jsonl) {
            objperf::counters_t c;
            c.logical_bytes = int64_t(count) * int64_t(sizeof(uint32_t));
            c.eoa_bytes     = int64_t(info.eoa);
            c.eof_bytes     = int64_t(info.eof);
            if (!http) {
                c.store_dir_bytes       = dir_bytes(store_dir);
                c.store_dir_bytes_delta = *c.store_dir_bytes - dir_before;
            }
            auto j = out.record("transaction");
            j.str("mode", w.mode == mode_t::write    ? "write"
                          : w.mode == mode_t::update ? "update"
                                                     : "commit")
                .u64("version", commits.size() - 1)
                .str("commit", info.attempted)
                .u64("start", start)
                .u64("elements", count);
            objperf::put_timers(j, t);
            if (http) {
                pending  = std::move(j);
                counters = c;
            }
            else {
                j.null("http");
                objperf::put_counters(j, c);
                out.emit(j);
            }
        }
        else {
            // An unmeasured phase prints n/a, never 0. Legacy publication_ms spans the end of H5Dwrite to the
            // end of os_publish (handle closure, os_close, approve, publish). Commit mode stages untimed, so
            // only its publish is measured and reported.
            char write_ms[40] = "n/a";
            if (t.write)
                std::snprintf(write_ms, sizeof write_ms, "%.6f", *t.write * 1e3);
            const double publication =
                staged ? *t.publish : t.close.value_or(0) + t.decide.value_or(0) + *t.publish;
            std::printf("version=%zu commit=%s start=%zu bytes=%zu write_ms=%s publication_ms=%.6f\n",
                        commits.size() - 1, info.attempted, size_t(start), size_t(count) * sizeof(uint32_t),
                        write_ms, publication * 1e3);
        }
    }

    if (http)
        http->phase("verify");
    auto report_verified = [&](size_t v) {
        if (out.jsonl) {
            auto j = out.record("verified");
            j.u64("version", v).str("commit", commits[v]).u64("elements", w.elements).boolean("ok", true);
            out.emit(j);
        }
        else
            std::printf("verified version=%zu commit=%s elements=%u\n", v, commits[v].c_str(), w.elements);
    };
#ifdef OBJSTORE_LIVE_S3_SLOTS
    if (w.bundle) {
        check(http != nullptr, "bundle verifier needs S3");
        verify_bundle(target, w, commits, *http);
    }
    else
#endif
    {
        verify_versions(store, w, commits, [&](size_t v) {
            if (!http)
                report_verified(v);
        });
#ifdef OBJSTORE_LIVE_S3_SLOTS
        if (http)
            verify_tip(store, commits.back());
#endif
    }
    if (http) {
        http->emit(pending.value(), counters, prices);
        out.emit(*pending);
        for (size_t v = 0; v < commits.size(); ++v)
            report_verified(v);
    }
}
// Chunked extensible dataset: version 0 creates /data with `elements`, version v grows it by `width` through
// H5Dset_extent and writes only the new tail (value i + v). Snapshot v therefore holds the first
// elements + v * width entries of one growing expected vector.
void
series(os_store_t *store, workload_t w, const objperf::output_t &out, const fs::path &root)
{
    using mode_t                       = workload_t::mode_t;
    const char *const        mode_name = w.mode == mode_t::append    ? "append"
                                         : w.mode == mode_t::history ? "history"
                                                                     : "mixed";
    const auto               store_dir = root / "store";
    std::vector<std::string> commits;
    std::set<std::string>    seen;
    std::vector<uint32_t>    expected, data;
    auto                     size_at = [&](uint64_t v) { return hsize_t(w.elements) + hsize_t(v) * w.width; };

    auto publish_version = [&](uint64_t v, bool timed) {
        const hsize_t count = v ? w.width : w.elements, start = v ? size_at(v - 1) : 0, total = start + count;
        data.resize(count);
        for (size_t i = 0; i < count; ++i)
            data[i] = uint32_t(start + i + v);
        expected.insert(expected.end(), data.begin(), data.end());
        const int64_t     dir_before = out.jsonl && timed ? dir_bytes(store_dir) : 0;
        objperf::timers_t t;
        transaction_t     tx;
        auto              t0   = timer_t_::now();
        hid_t             file = tx.open(store, nullptr, w.map);
        t.open                 = secs(t0, timer_t_::now());
        handle_t mem(H5Screate_simple(1, &count, nullptr), H5Sclose);
        auto     begin = timer_t_::now();
        hid_t    did;
        if (v) {
            did = H5Dopen2(file, "/data", H5P_DEFAULT);
            check(did >= 0, "H5Dopen2");
        }
        else {
            const hsize_t maxdim = H5S_UNLIMITED, chunk = w.width;
            handle_t      fs_(H5Screate_simple(1, &count, &maxdim), H5Sclose);
            handle_t      dcpl(H5Pcreate(H5P_DATASET_CREATE), H5Pclose);
            check(H5Pset_chunk(dcpl.id, 1, &chunk) >= 0, "set chunk");
            did = H5Dcreate2(file, "/data", H5T_STD_U32LE, fs_.id, H5P_DEFAULT, dcpl.id, H5P_DEFAULT);
            check(did >= 0, "H5Dcreate2");
        }
        handle_t d(did, H5Dclose);
        if (v)
            check(H5Dset_extent(d.id, &total) >= 0, "H5Dset_extent");
        handle_t space(H5Dget_space(d.id), H5Sclose);
        check(H5Sselect_hyperslab(space.id, H5S_SELECT_SET, &start, nullptr, &count, nullptr) >= 0, "select");
        check(H5Dwrite(d.id, H5T_NATIVE_UINT32, mem.id, space.id, H5P_DEFAULT, data.data()) >= 0, "H5Dwrite");
        auto written = timer_t_::now();
        t.write      = secs(begin, written); // includes H5Dset_extent
        space.close();
        mem.close();
        d.close();
        check(os_close(tx.ptr) == OS_OK, "close");
        auto closed = timer_t_::now();
        t.close     = secs(written, closed);
        check(os_decide(tx.ptr, 1) == OS_OK, "approve");
        auto decided    = timer_t_::now();
        t.decide        = secs(closed, decided);
        auto status     = os_publish(tx.ptr);
        auto published  = timer_t_::now();
        t.publish       = secs(decided, published);
        const auto info = tx.published_info(status, root);
        check(seen.insert(info.attempted).second, "duplicate commit");
        commits.emplace_back(info.attempted);
        auto freeing = timer_t_::now();
        check(os_free(&tx.ptr) == OS_OK, "free writer");
        t.free = secs(freeing, timer_t_::now());
        if (!timed)
            return;
        if (out.jsonl) {
            objperf::counters_t c;
            c.logical_bytes         = int64_t(count) * int64_t(sizeof(uint32_t));
            c.eoa_bytes             = int64_t(info.eoa);
            c.eof_bytes             = int64_t(info.eof);
            c.store_dir_bytes       = dir_bytes(store_dir);
            c.store_dir_bytes_delta = *c.store_dir_bytes - dir_before;
            auto j                  = out.record("transaction");
            j.str("mode", mode_name)
                .u64("version", v)
                .str("commit", info.attempted)
                .u64("start", start)
                .u64("elements", count);
            objperf::put_timers(j, t);
            j.null("http"); // Native workloads here use only a local store.
            objperf::put_counters(j, c);
            out.emit(j);
        }
        else
            std::printf("version=%zu commit=%s start=%zu bytes=%zu write_ms=%.6f publication_ms=%.6f\n",
                        size_t(v), info.attempted, size_t(start), size_t(count) * sizeof(uint32_t),
                        *t.write * 1e3, (*t.close + *t.decide + *t.publish) * 1e3);
    };

    // Pinned exact-commit read of the whole snapshot. Only H5Dread is timed; comparison is outside the timer.
    auto read_version = [&](uint64_t v, bool row) {
        const hsize_t         n = size_at(v);
        std::vector<uint32_t> got(n);
        transaction_t         tx;
        hid_t                 file = tx.open_cached(store, commits[v].c_str(), verify_cache_pages);
        handle_t              d(H5Dopen2(file, "/data", H5P_DEFAULT), H5Dclose);
        handle_t              space(H5Dget_space(d.id), H5Sclose);
        handle_t              type(H5Dget_type(d.id), H5Tclose);
        check(H5Sget_simple_extent_ndims(space.id) == 1 &&
                  hsize_t(H5Sget_simple_extent_npoints(space.id)) == n &&
                  H5Tequal(type.id, H5T_STD_U32LE) > 0,
              "unexpected dataset shape or type");
        auto r0 = timer_t_::now();
        auto rc = H5Dread(d.id, H5T_NATIVE_UINT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, got.data());
        auto rs = secs(r0, timer_t_::now());
        check(rc >= 0, "H5Dread");
        type.close();
        space.close();
        d.close();
        check(os_close(tx.ptr) == OS_OK && os_abort(tx.ptr) == OS_OK && os_free(&tx.ptr) == OS_OK,
              "close reader");
        if (!std::equal(got.begin(), got.end(), expected.begin()))
            throw std::runtime_error("dataset mismatch at commit " + commits[v]);
        if (!row)
            return;
        if (out.jsonl) {
            objperf::timers_t   t;
            objperf::counters_t c;
            t.read          = rs;
            c.logical_bytes = int64_t(n) * int64_t(sizeof(uint32_t));
            auto j          = out.record("transaction");
            j.str("mode", mode_name)
                .u64("version", v)
                .str("commit", commits[v])
                .u64("start", 0)
                .u64("elements", n);
            objperf::put_timers(j, t);
            j.null("http"); // Native workloads here use only a local store.
            objperf::put_counters(j, c);
            out.emit(j);
        }
        else
            std::printf("read version=%zu commit=%s bytes=%zu read_ms=%.6f\n", size_t(v), commits[v].c_str(),
                        size_t(n) * sizeof(uint32_t), rs * 1e3);
    };

    publish_version(0, false);
    for (uint64_t v = 1; v <= w.updates; ++v) {
        publish_version(v, w.mode != mode_t::history);
        if (w.mode == mode_t::mixed)
            read_version(v - 1, true);
    }
    for (uint64_t v = 0; v <= w.updates; ++v) {
        read_version(v, w.mode == mode_t::history);
        if (out.jsonl) {
            auto j = out.record("verified");
            j.u64("version", v).str("commit", commits[v]).u64("elements", size_at(v)).boolean("ok", true);
            out.emit(j);
        }
        else
            std::printf("verified version=%zu commit=%s elements=%zu\n", size_t(v), commits[v].c_str(),
                        size_t(size_at(v)));
    }
}
} // namespace

int
run_write(int argc, char **argv)
try {
#ifdef OBJSTORE_LIVE_S3_SLOTS
    if (argc == 3 && std::string_view(argv[2]) == "--internal-bundle-reader")
        return bundle_child();
#endif
    workload_t                 w;
    std::string                path;
    objperf::output_t          out;
    bool                       updates_set = false, width_set = false;
    std::string                bucket, region, prefix;
    uint32_t                   port       = 0;
    bool                       allow_live = false, retain = false, duplicate = false, preflight_only = false;
    std::string                cleanup_text;
    double                     campaign_usd = -1, transfer_rate = -1, storage_rate = -1, reserve_usd = -1;
    objperf::s3_limits_t       limits;
    objperf::prices_t          prices;
    std::set<std::string_view> options;
    if (argc < 2 || !std::string_view(argv[1]).starts_with("--mode=")) {
        std::fprintf(stderr, "first argument must be --mode=write|update|commit|append|history|mixed\n");
        return 2;
    }
    if (std::string_view m = std::string_view(argv[1]).substr(7); m == "write")
        w.mode = workload_t::mode_t::write;
    else if (m == "update")
        w.mode = workload_t::mode_t::update;
    else if (m == "commit")
        w.mode = workload_t::mode_t::commit;
    else if (m == "append")
        w.mode = workload_t::mode_t::append;
    else if (m == "history")
        w.mode = workload_t::mode_t::history;
    else if (m == "mixed")
        w.mode = workload_t::mode_t::mixed;
    else {
        std::fprintf(stderr, "bad write mode: %.*s\n", int(m.size()), m.data());
        return 2;
    }
    for (int i = 2; i < argc; ++i) {
        std::string_view arg(argv[i]);
        auto             number = [&](std::string_view prefix, uint32_t &out) {
            if (!arg.starts_with(prefix))
                return false;
            const char *end    = arg.data() + arg.size();
            auto        result = std::from_chars(arg.data() + prefix.size(), end, out);
            return result.ec == std::errc{} && result.ptr == end;
        };
        if (!options.insert(arg.substr(0, arg.find('='))).second)
            duplicate = true;
        if (arg.starts_with("--s3-bucket="))
            bucket = arg.substr(12);
        else if (arg.starts_with("--s3-region="))
            region = arg.substr(12);
        else if (arg == "--allow-live-s3-write")
            allow_live = true;
        else if (arg == "--retain-s3-objects")
            retain = true;
        else if (arg == "--preflight-only")
            preflight_only = true;
        else if (arg.starts_with("--cleanup-scheduled-by="))
            cleanup_text = arg.substr(23);
        else if (arg.starts_with("--campaign-remaining-usd=") || arg.starts_with("--transfer-usd-per-gb=") ||
                 arg.starts_with("--storage-usd-per-gb-month=") || arg.starts_with("--reserve-usd=")) {
            const auto v       = arg.substr(arg.find('=') + 1);
            double     x       = 0;
            auto [stop, error] = std::from_chars(v.data(), v.data() + v.size(), x);
            // Positive and finite; no value may exceed the campaign ceiling of 10 USD.
            if (error != std::errc{} || stop != v.data() + v.size() || !std::isfinite(x) || x <= 0 ||
                x > 10) {
                std::fprintf(stderr, "need 0 < %.*s <= 10\n", (int)arg.find('='), arg.data());
                return 2;
            }
            if (arg.starts_with("--campaign"))
                campaign_usd = x;
            else if (arg.starts_with("--transfer"))
                transfer_rate = x;
            else if (arg.starts_with("--storage"))
                storage_rate = x;
            else
                reserve_usd = x;
        }
        else if (number("--max-s3-requests=", limits.max_requests)) {
            if (!limits.max_requests || limits.max_requests > objperf::max_requests_cap) {
                std::fprintf(stderr, "need --max-s3-requests=1..%u\n", objperf::max_requests_cap);
                return 2;
            }
        }
        else if (arg.starts_with("--max-s3-bytes=")) {
            const auto v       = arg.substr(15);
            auto [stop, error] = std::from_chars(v.data(), v.data() + v.size(), limits.max_bytes);
            if (error != std::errc{} || stop != v.data() + v.size() || !limits.max_bytes ||
                limits.max_bytes > objperf::max_bytes_cap) {
                std::fprintf(stderr, "need --max-s3-bytes=1..%llu\n", objperf::max_bytes_cap);
                return 2;
            }
        }
        else if (arg.starts_with("--s3-loopback-port=")) {
            if (!number("--s3-loopback-port=", port) || !port || port > 65535) {
                std::fprintf(stderr, "need --s3-loopback-port=1..65535\n");
                return 2;
            }
        }
        else if (prices.parse(arg))
            continue;
        else if (arg.starts_with("--store="))
            path = arg.substr(8);
        else if (arg == "--format=jsonl")
            out.jsonl = true;
        else if (arg == "--format=text")
            out.jsonl = false;
        else if (number("--updates=", w.updates))
            updates_set = true;
        else if (number("--update-elements=", w.width))
            width_set = true;
        else if (arg == "--map=fixed")
            w.map = OS_MAP_FIXED;
        else if (arg == "--map=bundle")
            w.bundle = true;
        else if (arg == "--map=scoped-adaptive")
            w.map = OS_MAP_SCOPED_ADAPTIVE;
        else if (arg == "--map=hybrid")
            w.map = OS_MAP_HYBRID;
        else if (number("--page-log2=", w.page_log2)) {
            if (w.page_log2 < 12 || w.page_log2 > 16) {
                std::fprintf(stderr, "need --page-log2=12..16\n");
                return 2;
            }
        }
        else if (!number("--elements=", w.elements)) {
            std::fprintf(stderr, "bad write argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (!updates_set && w.mode != workload_t::mode_t::write)
        w.updates = 1;
    if (w.mode != workload_t::mode_t::write && !w.updates) {
        std::fprintf(stderr, "this mode needs --updates >= 1\n");
        return 2;
    }
    // Live experiments require one qualified option alone at default geometry.
    const bool map_options = options.contains("--map") || options.contains("--page-log2");
    const bool live_map =
        options.contains("--map") != options.contains("--page-log2") &&
        (options.contains("--map") ? w.map == OS_MAP_HYBRID || w.bundle : w.page_log2 == 15) &&
        w.elements == 1048576 && w.width == 1024;
    if (map_options &&
        ((!port && !live_map) || duplicate || ((w.map != OS_MAP_FIXED || w.bundle) && w.page_log2 != 12))) {
        std::fprintf(
            stderr,
            "--map and --page-log2 need --s3-loopback-port, no repeats, and hybrid, scoped-adaptive or "
            "bundle only "
            "with --page-log2=12; live S3 accepts only --map=hybrid, --map=bundle or --page-log2=15 alone "
            "with --elements=1048576 --update-elements=1024\n");
        return 2;
    }
    if (w.bundle && w.elements > (1u << 20)) {
        std::fprintf(stderr, "--map=bundle supports at most 1048576 elements\n");
        return 2;
    }
    const bool s3 = map_options || options.contains("--s3-bucket") || options.contains("--s3-region") ||
                    port || allow_live || retain || prices.read || prices.put || preflight_only ||
                    options.contains("--cleanup-scheduled-by") ||
                    options.contains("--campaign-remaining-usd") ||
                    options.contains("--transfer-usd-per-gb") ||
                    options.contains("--storage-usd-per-gb-month") || options.contains("--reserve-usd") ||
                    options.contains("--max-s3-requests") || options.contains("--max-s3-bytes");
    if (s3) {
        // Live S3 also needs a cleanup deadline within seven days, both request prices and a campaign
        // budget that covers the worst case. Loopback accepts none of them.
        const bool extra = !cleanup_text.empty() || campaign_usd > 0 || transfer_rate > 0 ||
                           storage_rate > 0 || reserve_usd > 0;
        bool live_ok = true;
        if (!port) {
            std::tm     tm{};
            const char *end   = strptime(cleanup_text.c_str(), "%Y-%m-%dT%H:%M:%SZ", &tm);
            const auto  at    = end && !*end ? timegm(&tm) : time_t(-1);
            const auto  now   = std::time(nullptr);
            limits.cleanup_by = at;
            live_ok           = bucket == "gheber-hdf5-objstore-test" && region == "us-east-2" && at > now &&
                      at <= now + 7 * 24 * 3600 && prices.read && prices.put && campaign_usd > 0 &&
                      transfer_rate > 0 && storage_rate > 0 && reserve_usd > 0;
            if (live_ok) {
                // Worst case: every request at the higher price, the whole byte cap both transferred and
                // stored for seven days (decimal GB and a 28 day month round up), plus the reserve.
                const double gb    = limits.max_bytes / 1e9;
                const double total = limits.max_requests * std::max(*prices.read, *prices.put) / 1000 +
                                     gb * transfer_rate + gb * storage_rate * (7.0 / 28.0) + reserve_usd;
                live_ok = std::isfinite(total) && total <= campaign_usd;
            }
        }
        const bool authorized = port ? !allow_live && !retain && !extra : allow_live && retain && live_ok;
        const bool one        = w.mode == workload_t::mode_t::write ? w.updates == 0 : w.updates == 1;
        if (duplicate || !authorized || !out.jsonl || !one || w.mode >= workload_t::mode_t::append ||
            !valid_target(bucket, region)) {
            std::fprintf(
                stderr,
                "S3 needs --mode=write|update|commit (one measured transaction), "
                "--store=NEW_LOCAL_DIR --format=jsonl --s3-bucket=NAME --s3-region=REGION "
                "and either --s3-loopback-port=N or --allow-live-s3-write --retain-s3-objects "
                "--cleanup-scheduled-by=YYYY-MM-DDTHH:MM:SSZ (within 7 days) "
                "--campaign-remaining-usd=0..10 --read-usd-per-1000=R --put-usd-per-1000=P "
                "--transfer-usd-per-gb=T --storage-usd-per-gb-month=S --reserve-usd=X "
                "with requests, byte-cap transfer, 7 day storage and the reserve within the campaign budget; "
                "do not repeat options\n");
            return 2;
        }
    }
    // The width only matters when an update exists, so a small --elements with no updates is valid.
    // An explicit width is always checked.
    const bool width_used = width_set || w.updates;
    if (path.empty() || path.find("://") != std::string::npos || !w.elements ||
        (width_used && (!w.width || w.width >= w.elements)) || w.elements > (1u << 24)) {
        std::fprintf(stderr,
                     "need --store=NEW_LOCAL_DIR and 0 < --update-elements < --elements <= 16777216\n");
        return 2;
    }
    // Series modes grow the dataset to elements + updates * width; the uint64 product cannot wrap
    // (both factors are uint32), so bound the final extent here.
    if (w.mode != workload_t::mode_t::write && w.mode != workload_t::mode_t::update &&
        w.mode != workload_t::mode_t::commit &&
        uint64_t(w.elements) + uint64_t(w.updates) * w.width > (uint64_t(1) << 26)) {
        std::fprintf(stderr, "final series size elements + updates * update-elements exceeds 67108864\n");
        return 2;
    }
#ifndef OBJSTORE_LIVE_S3_SLOTS
    if (s3) {
        std::fprintf(stderr, "S3 writes require OBJSTORE_LIVE_S3_SLOTS\n");
        return 2;
    }
#endif
    if (preflight_only) {
        // Offline gate only: no directory, no network, no credentials.
        std::printf("{\"preflight\":\"ok\",\"s3_loopback\":%s,\"s3_max_requests\":%u,\"s3_max_bytes\":%llu,"
                    "\"s3_cleanup_by_unix\":%lld}\n",
                    port ? "true" : "false", limits.max_requests, limits.max_bytes,
                    (long long)limits.cleanup_by);
        return 0;
    }
    const auto deadline = timer_t_::now() + std::chrono::seconds(300);
    auto       root     = fs::absolute(path);
    check(fs::create_directory(root), "refusing to reuse existing directory");
    objperf::writer_http_t http;
    store_t                store;
    if (s3) {
        const auto bytes = base_image(root);
        http.start();
        store.ptr = objperf::open_writer_s3(bucket, region, port, (root / "journal").string(), prefix, limits,
                                            w.bundle);
        if (!store.ptr && !prefix.empty())
            std::fprintf(stderr, "attempted S3 prefix: %s\n", prefix.c_str());
        check(store.ptr && !prefix.empty(), "open S3 writer");
        out.run_id = objperf::make_run_id();
        auto j     = out.record("run");
        objperf::put_metadata(j, argc, argv);
        j.str("backend", "s3")
            .str("s3_bucket", bucket)
            .str("s3_region", region)
            .str("s3_prefix", prefix)
            .boolean("s3_loopback", port != 0);
        out.emit(j);
#ifdef OBJSTORE_LIVE_S3_SLOTS
        s3_genesis(*store.ptr, bytes, root, uint8_t(w.page_log2), w.map);
#endif
    }
    else {
        genesis(root, uint8_t(w.page_log2));
        if (out.jsonl) {
            out.run_id = objperf::make_run_id();
            auto j     = out.record("run");
            objperf::put_metadata(j, argc, argv);
            out.emit(j);
        }
        check(os_store_open((root / "store").c_str(), (root / "external").c_str(), &store.ptr) == OS_OK &&
                  os_store_bind_journal(store.ptr, (root / "journal").c_str(), "objperf",
                                        "01000000000000000000000000000000") == OS_OK,
              "open store and bind journal");
    }
    if (w.mode >= workload_t::mode_t::append)
        series(store.ptr, w, out, root);
    else
        history(store.ptr, w, out, root, s3 ? &http : nullptr, prices,
                {bucket, region, prefix, port, limits, deadline});
    check(os_store_free(&store.ptr) == OS_OK, "free store");
    if (out.jsonl) {
        auto j = out.record("summary");
        j.u64("verified", 1ull + w.updates).boolean("ok", true);
        out.emit(j);
    }
    else
        std::printf("result verified=%llu ok\n", 1ull + w.updates);
    return 0;
}
catch (const std::exception &e) {
    std::fprintf(stderr, "write failed: %s\n", e.what());
    return 1;
}
