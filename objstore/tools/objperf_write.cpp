#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <sys/stat.h>
#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore/publication_journal.hpp"
#include "objperf_jsonl.hpp"
#include "objstore_vfd.h"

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

struct transaction_t {
    os_txn_t *ptr = nullptr;
    ~transaction_t()
    {
        if (ptr) {
            os_decide(ptr, 0);
            os_release(ptr);
            os_abort(ptr);
            os_free(&ptr);
        }
    }
    hid_t
    open(os_store_t *store, const char *commit = nullptr)
    {
        check(os_begin(store, commit ? OS_COMMIT : OS_UPDATE, commit ? commit : "main", nullptr, "objperf.h5",
                       1, &ptr) == OS_OK,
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

void
genesis(const fs::path &root)
{
    using namespace objstore;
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
    auto           store   = local_store_t::open({root / "store", root / "external", true}).value();
    auto           journal = local_journal_t::open(root / "journal", {"objperf", {1}}).value();
    genesis_spec_t spec;
    spec.branch = "main";
    spec.base   = commit_base_binding_t{"base.h5", {}, bytes.size(), sha256(bytes).value()};
    check(create_genesis(*store, *journal, spec).status == publish_status_t::published, "create genesis");
}

struct workload_t {
    uint32_t elements = 1048576, updates = 0, width = 1024;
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

void
history(os_store_t *store, workload_t w, const objperf::output_t &out, const fs::path &root)
{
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
        for (size_t i = 0; i < count; ++i)
            data[i] = uint32_t(start + i + v);
        const int64_t     dir_before = out.jsonl && timed ? dir_bytes(store_dir) : 0;
        objperf::timers_t t;
        transaction_t     tx;
        auto              t0   = timer_t_::now();
        hid_t             file = tx.open(store);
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
        auto decided   = timer_t_::now();
        t.decide       = secs(closed, decided);
        auto status    = os_publish(tx.ptr);
        auto published = timer_t_::now();
        t.publish      = secs(decided, published);
        check(status == OS_OK, "os_publish");
        os_info_t info{};
        check(os_info(tx.ptr, &info) == OS_OK && info.state == OS_PUBLISHED && info.attempted[0] &&
                  seen.insert(info.attempted).second,
              "missing or duplicate commit");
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
            c.logical_bytes         = int64_t(count) * int64_t(sizeof(uint32_t));
            c.eoa_bytes             = int64_t(info.eoa);
            c.eof_bytes             = int64_t(info.eof);
            c.store_dir_bytes       = dir_bytes(store_dir);
            c.store_dir_bytes_delta = *c.store_dir_bytes - dir_before;
            auto j                  = out.record("transaction");
            j.str("mode", w.mode == mode_t::write    ? "write"
                          : w.mode == mode_t::update ? "update"
                                                     : "commit")
                .u64("version", commits.size() - 1)
                .str("commit", info.attempted)
                .u64("start", start)
                .u64("elements", count);
            objperf::put_timers(j, t);
            j.null("http"); // Native workloads here use only a local store.
            objperf::put_counters(j, c);
            out.emit(j);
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
        if (out.jsonl) {
            auto j = out.record("verified");
            j.u64("version", v).str("commit", commits[v]).u64("elements", w.elements).boolean("ok", true);
            out.emit(j);
        }
        else
            std::printf("verified version=%zu commit=%s elements=%u\n", v, commits[v].c_str(), w.elements);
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
        hid_t             file = tx.open(store);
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
        auto decided   = timer_t_::now();
        t.decide       = secs(closed, decided);
        auto status    = os_publish(tx.ptr);
        auto published = timer_t_::now();
        t.publish      = secs(decided, published);
        check(status == OS_OK, "os_publish");
        os_info_t info{};
        check(os_info(tx.ptr, &info) == OS_OK && info.state == OS_PUBLISHED && info.attempted[0] &&
                  seen.insert(info.attempted).second,
              "missing or duplicate commit");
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
    workload_t        w;
    std::string       path;
    objperf::output_t out;
    bool              updates_set = false, width_set = false;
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
        if (arg.starts_with("--store="))
            path = arg.substr(8);
        else if (arg == "--format=jsonl")
            out.jsonl = true;
        else if (arg == "--format=text")
            out.jsonl = false;
        else if (number("--updates=", w.updates))
            updates_set = true;
        else if (number("--update-elements=", w.width))
            width_set = true;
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
    auto root = fs::absolute(path);
    check(fs::create_directory(root), "refusing to reuse existing directory");
    genesis(root);
    if (out.jsonl) {
        out.run_id = objperf::make_run_id();
        auto j     = out.record("run");
        objperf::put_metadata(j, argc, argv);
        out.emit(j);
    }
    store_t store;
    check(os_store_open((root / "store").c_str(), (root / "external").c_str(), &store.ptr) == OS_OK &&
              os_store_bind_journal(store.ptr, (root / "journal").c_str(), "objperf",
                                    "01000000000000000000000000000000") == OS_OK,
          "open store and bind journal");
    if (w.mode >= workload_t::mode_t::append)
        series(store.ptr, w, out, root);
    else
        history(store.ptr, w, out, root);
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
