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
    uint32_t elements = 1048576, updates = 3, width = 1024;
};

void
history(os_store_t *store, workload_t w)
{
    std::vector<std::string> commits;
    std::set<std::string>    seen;
    std::vector<uint32_t>    data(w.elements);
    const hsize_t            extent = w.elements;
    for (uint64_t v = 0; v <= w.updates; ++v) {
        const hsize_t count = v ? w.width : extent;
        const hsize_t start = v ? ((v - 1) * w.width) % (extent - count + 1) : 0;
        for (size_t i = 0; i < count; ++i)
            data[i] = uint32_t(start + i + v);
        transaction_t tx;
        hid_t         file = tx.open(store);
        handle_t      mem(H5Screate_simple(1, &count, nullptr), H5Sclose);
        handle_t      d(
            v ? H5Dopen2(file, "/data", H5P_DEFAULT)
              : H5Dcreate2(file, "/data", H5T_STD_U32LE, mem.id, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT),
            H5Dclose);
        handle_t space(H5Dget_space(d.id), H5Sclose);
        check(H5Sselect_hyperslab(space.id, H5S_SELECT_SET, &start, nullptr, &count, nullptr) >= 0, "select");
        auto begin   = timer_t_::now();
        auto rc      = H5Dwrite(d.id, H5T_NATIVE_UINT32, mem.id, space.id, H5P_DEFAULT, data.data());
        auto written = timer_t_::now();
        check(rc >= 0, "H5Dwrite");
        space.close();
        mem.close();
        d.close();
        check(os_close(tx.ptr) == OS_OK && os_decide(tx.ptr, 1) == OS_OK, "close and approve");
        auto status    = os_publish(tx.ptr);
        auto published = timer_t_::now();
        check(status == OS_OK, "os_publish");
        os_info_t info{};
        check(os_info(tx.ptr, &info) == OS_OK && info.state == OS_PUBLISHED && info.attempted[0] &&
                  seen.insert(info.attempted).second,
              "missing or duplicate commit");
        commits.emplace_back(info.attempted);
        check(os_free(&tx.ptr) == OS_OK, "free writer");
        using ms_t = std::chrono::duration<double, std::milli>;
        std::printf("version=%zu commit=%s start=%zu bytes=%zu write_ms=%.6f publication_ms=%.6f\n",
                    commits.size() - 1, info.attempted, size_t(start), size_t(count) * sizeof(uint32_t),
                    ms_t(written - begin).count(), ms_t(published - written).count());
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
        std::printf("verified version=%zu commit=%s elements=%u\n", v, commits[v].c_str(), w.elements);
    }
}
} // namespace

int
run_write(int argc, char **argv)
try {
    workload_t  w;
    std::string path;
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
        else if (!number("--elements=", w.elements) && !number("--updates=", w.updates) &&
                 !number("--update-elements=", w.width)) {
            std::fprintf(stderr, "bad write argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (path.empty() || path.find("://") != std::string::npos || !w.width || w.width >= w.elements ||
        w.elements > (1u << 24)) {
        std::fprintf(stderr,
                     "need --store=NEW_LOCAL_DIR and 0 < --update-elements < --elements <= 16777216\n");
        return 2;
    }
    auto root = fs::absolute(path);
    check(fs::create_directory(root), "refusing to reuse existing directory");
    genesis(root);
    store_t store;
    check(os_store_open((root / "store").c_str(), (root / "external").c_str(), &store.ptr) == OS_OK &&
              os_store_bind_journal(store.ptr, (root / "journal").c_str(), "objperf",
                                    "01000000000000000000000000000000") == OS_OK,
          "open store and bind journal");
    history(store.ptr, w);
    check(os_store_free(&store.ptr) == OS_OK, "free store");
    std::printf("result verified=%llu ok\n", 1ull + w.updates);
    return 0;
}
catch (const std::exception &e) {
    std::fprintf(stderr, "write failed: %s\n", e.what());
    return 1;
}
