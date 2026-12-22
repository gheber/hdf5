// The native smoke fixture supplies main, the scratch directory and genesis.
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "objstore_vfd.h"
#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#ifdef OBJSTORE_NATIVE_PROFILE
#include "native_profile.hpp"
#endif

extern "C" int smoke_genesis(const char *, const char *, const char *);
extern "C" int smoke_map(const char *, const char *, const char *, haddr_t, int);

namespace {
namespace fs           = std::filesystem;
using bytes_t          = std::vector<unsigned char>;
using clock_t          = std::chrono::steady_clock;
constexpr hsize_t  mib = 1 << 20, start = 12345, length = 64;
constexpr unsigned seed = 6301;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x))                                                                                            \
            throw std::runtime_error(#x);                                                                    \
    } while (0)

hid_t
valid(hid_t id)
{
    CHECK(id >= 0);
    return id;
}

void
create(hid_t file, const char *name, const bytes_t &data, bool chunked = false, bool compress = false)
{
    const hsize_t size = data.size(), initial = chunked ? 0 : size, limit = H5S_UNLIMITED, chunk = 65536;
    auto          space = valid(H5Screate_simple(1, &initial, chunked ? &limit : nullptr));
    auto          props = valid(H5Pcreate(H5P_DATASET_CREATE));
    if (chunked)
        CHECK(H5Pset_chunk(props, 1, &chunk) >= 0);
    if (compress)
        CHECK(H5Pset_deflate(props, 4) >= 0);
    auto d = valid(H5Dcreate2(file, name, H5T_STD_U8LE, space, H5P_DEFAULT, props, H5P_DEFAULT));
    if (chunked)
        CHECK(H5Dset_extent(d, &size) >= 0);
    CHECK(H5Dwrite(d, H5T_NATIVE_UCHAR, H5S_ALL, H5S_ALL, H5P_DEFAULT, data.data()) >= 0);
    CHECK(H5Dclose(d) >= 0 && H5Pclose(props) >= 0 && H5Sclose(space) >= 0);
}

void
edit(hid_t file, const bytes_t &edited)
{
    auto d     = valid(H5Dopen2(file, "dense", H5P_DEFAULT));
    auto space = valid(H5Dget_space(d));
    auto mem   = valid(H5Screate_simple(1, &length, nullptr));
    CHECK(H5Sselect_hyperslab(space, H5S_SELECT_SET, &start, nullptr, &length, nullptr) >= 0);
    CHECK(H5Dwrite(d, H5T_NATIVE_UCHAR, mem, space, H5P_DEFAULT, edited.data() + start) >= 0);
    CHECK(H5Sclose(mem) >= 0 && H5Sclose(space) >= 0 && H5Dclose(d) >= 0);
}

haddr_t
verify(hid_t file, const char *name, const bytes_t &expected)
{
    auto d     = valid(H5Dopen2(file, name, H5P_DEFAULT));
    auto space = valid(H5Dget_space(d));
    CHECK(H5Sget_simple_extent_npoints(space) == static_cast<hssize_t>(expected.size()));
    bytes_t actual(expected.size());
    CHECK(H5Dread(d, H5T_NATIVE_UCHAR, H5S_ALL, H5S_ALL, H5P_DEFAULT, actual.data()) >= 0);
    CHECK(actual == expected);
    auto offset = H5Dget_offset(d);
    CHECK(H5Sclose(space) >= 0 && H5Dclose(d) >= 0);
    return offset;
}

struct run_t {
    fs::path         dir;
    std::string_view driver;
    int              trial, order;
    fs::path         root = dir / "store", external = dir / "external", path = external / "base.h5";
    int              policy = driver == "hybrid" ? OS_MAP_HYBRID : OS_MAP_FIXED;
    os_store_t      *store  = nullptr;
    os_txn_t        *txn    = nullptr;
    os_info_t        info{};
    hid_t            backing = H5I_INVALID_HID;
#ifdef OBJSTORE_NATIVE_PROFILE
    native_profile::timer_t timer{};
#endif

    void
    publish()
    {
        CHECK(os_decide(txn, 1) == OS_OK);
#ifdef OBJSTORE_NATIVE_PROFILE
        timer.publication();
#endif
        CHECK(os_publish(txn) == OS_OK);
    }

    hid_t
    open(bool write, const char *branch)
    {
        auto  p = valid(H5Pcreate(H5P_FILE_ACCESS));
        hid_t file;
        if (store) {
            CHECK(os_begin_with_map(store, write ? OS_UPDATE : OS_BRANCH, branch, nullptr, "logical.h5", 1,
                                    policy, &txn) == OS_OK);
            CHECK(H5Pset_fapl_objstore(p, txn) >= 0);
        }
        else if (driver == "onion") {
            H5FD_onion_fapl_info_t onion{
                H5FD_ONION_FAPL_INFO_VERSION_CURR,       backing, 4096, H5FD_ONION_STORE_TARGET_ONION,
                H5FD_ONION_FAPL_INFO_REVISION_ID_LATEST, 0,       0,    "map benchmark"};
            CHECK(H5Pset_fapl_onion(p, &onion) >= 0);
        }
        else
            CHECK(H5Pset_fapl_sec2(p) >= 0);
        CHECK(H5Pset_alignment(p, mib, mib) >= 0);
        if (store)
            CHECK(os_open(txn, p, &file) == OS_OK);
        else
            file = valid(H5Fopen(path.c_str(), write ? H5F_ACC_RDWR : H5F_ACC_RDONLY, p));
        CHECK(H5Pclose(p) >= 0);
        return file;
    }

    void
    close(hid_t file, bool write)
    {
        if (!store) {
            CHECK(H5Fclose(file) >= 0);
            return;
        }
        CHECK(os_close(txn) == OS_OK);
        if (write)
            publish();
        else
            CHECK(os_abort(txn) == OS_OK);
    }

    void
    report(const char *phase, clock_t::duration elapsed)
    {
        using namespace objstore;
        std::uintmax_t nodes = 0, packs = 0, node_bytes = 0, pack_bytes = 0, extents = 0;
        if (store) {
            for (auto &e : fs::recursive_directory_iterator(root / "nodes"))
                if (e.is_regular_file()) {
                    ++nodes;
                    node_bytes += e.file_size();
                }
            for (auto &e : fs::recursive_directory_iterator(root / "packs"))
                if (e.is_regular_file()) {
                    ++packs;
                    pack_bytes += e.file_size();
                }
            auto local  = local_store_t::open({root, external, false}).value();
            auto commit = read_commit(*local, info.attempted).value();
            CHECK(commit.height == 2 && commit.page_log2 == 12);
            auto node = read_node_with_extents(*local, format_hex64(commit.root_node_id), 12).value();
            for (auto &slot : node.slots)
                extents += slot.kind == slot_kind_t::native_extent;
            CHECK(policy == OS_MAP_HYBRID || !extents);
        }
        std::cout << trial << ',' << order << ',' << seed << ',' << driver << ',' << phase << ','
                  << std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() << ',';
        if (store)
            std::cout << nodes << ',' << node_bytes << ',' << packs << ',' << pack_bytes << ',' << extents;
        else
            std::cout << ",,,,";
#ifdef OBJSTORE_NATIVE_PROFILE
        timer.report(std::cout, store != nullptr);
#endif
        std::cout << '\n';
    }

    auto
    measure(auto operation)
    {
#ifdef OBJSTORE_NATIVE_PROFILE
        timer.start();
#endif
        const auto begin = clock_t::now();
        operation();
        const auto end = clock_t::now();
#ifdef OBJSTORE_NATIVE_PROFILE
        timer.stop(begin, end);
#endif
        return end - begin;
    }

    void
    phase(const char *name, auto write, auto check, const char *branch = "main")
    {
        const auto elapsed = measure([&] {
            auto file = open(true, branch);
            write(file);
            close(file, true);
        });
        if (store) {
            CHECK(os_info(txn, &info) == OS_OK && os_free(&txn) == OS_OK);
        }
        auto file = open(false, branch);
        check(file);
        close(file, false);
        if (store)
            CHECK(os_free(&txn) == OS_OK);
        report(name, elapsed);
    }

    void
    run(const fs::path &base, const bytes_t &dense, const bytes_t &edited, bool compress)
    {
        fs::create_directories(external);
        fs::copy_file(base, path);
        backing = valid(H5Pcreate(H5P_FILE_ACCESS));
        CHECK(H5Pset_fapl_sec2(backing) >= 0);
        if (driver == "fixed" || driver == "hybrid") {
            CHECK(smoke_genesis(root.c_str(), external.c_str(), path.c_str()) == 0);
            CHECK(os_store_open(root.c_str(), external.c_str(), &store) == OS_OK);
            CHECK(os_store_bind_journal(store, (dir / "journal").c_str(), "native",
                                        "01000000000000000000000000000000") == OS_OK);
        }
        phase(
            "dense", [&](hid_t f) { create(f, "dense", dense); },
            [&](hid_t f) {
                auto offset = verify(f, "dense", dense);
                CHECK(offset != HADDR_UNDEF && offset % mib == 0);
                if (store)
                    for (size_t i = 0; i < dense.size(); i += mib)
                        CHECK(smoke_map(root.c_str(), external.c_str(), info.attempted, offset + i,
                                        policy == OS_MAP_HYBRID) == 0);
            });
        if (store) {
            const auto elapsed = measure([&] {
                CHECK(os_begin_with_map(store, OS_FORK, info.attempted, "left", nullptr, 0, policy, &txn) ==
                      OS_OK);
                publish();
            });
            CHECK(os_free(&txn) == OS_OK);
            auto file = open(false, "left");
            verify(file, "dense", dense);
            close(file, false);
            CHECK(os_free(&txn) == OS_OK);
            report("fork", elapsed);
        }
        phase(
            "edit", [&](hid_t f) { edit(f, edited); },
            [&](hid_t f) {
                auto offset = verify(f, "dense", edited);
                if (store) {
                    CHECK(smoke_map(root.c_str(), external.c_str(), info.attempted, offset, 0) == 0);
                    CHECK(smoke_map(root.c_str(), external.c_str(), info.attempted, offset + mib,
                                    policy == OS_MAP_HYBRID) == 0);
                }
            });
        std::vector<std::string> names;
        for (int i = 0; i < 256; ++i)
            names.push_back("group" + std::to_string(i));
        phase(
            "groups",
            [&](hid_t f) {
                for (auto &n : names)
                    CHECK(H5Gclose(valid(H5Gcreate2(f, n.c_str(), H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT))) >=
                          0);
            },
            [&](hid_t f) {
                for (auto &n : names)
                    CHECK(H5Gclose(valid(H5Gopen2(f, n.c_str(), H5P_DEFAULT))) >= 0);
            });
        for (bool zip : {false, true}) {
            if (zip && !compress)
                continue;
            auto name = zip ? "deflate" : "chunked";
            phase(
                name, [&](hid_t f) { create(f, name, dense, true, zip); },
                [&](hid_t f) { verify(f, name, dense); });
        }
        bytes_t replacement(dense.begin(), dense.begin() + mib);
        phase(
            "recreate",
            [&](hid_t f) {
                CHECK(H5Ldelete(f, "dense", H5P_DEFAULT) >= 0);
                create(f, "dense", replacement);
            },
            [&](hid_t f) { verify(f, "dense", replacement); });
        if (store) {
            auto file = open(false, "left");
            verify(file, "dense", dense);
            CHECK(H5Lexists(file, "group0", H5P_DEFAULT) == 0);
            close(file, false);
            CHECK(os_free(&txn) == OS_OK && os_store_free(&store) == OS_OK);
        }
        CHECK(H5Pclose(backing) >= 0);
        fs::remove_all(dir);
    }
};
} // namespace

extern "C" int
smoke_run(const char *root, const char *, const char *base, const char *)
try {
    int trials = 6;
    if (auto text = std::getenv("OBJSTORE_TRIALS")) {
        auto end    = text + std::string_view(text).size();
        auto result = std::from_chars(text, end, trials);
        CHECK(result.ec == std::errc{} && result.ptr == end && trials > 0);
    }
    auto p = valid(H5Pcreate(H5P_FILE_ACCESS));
    CHECK(H5Pset_fapl_sec2(p) >= 0);
    CHECK(H5Fclose(valid(H5Fcreate(base, H5F_ACC_EXCL, H5P_DEFAULT, p))) >= 0 && H5Pclose(p) >= 0);
    unsigned flags    = 0;
    bool     compress = H5Zfilter_avail(H5Z_FILTER_DEFLATE) > 0 &&
                    H5Zget_filter_info(H5Z_FILTER_DEFLATE, &flags) >= 0 &&
                    (flags & H5Z_FILTER_CONFIG_ENCODE_ENABLED) && (flags & H5Z_FILTER_CONFIG_DECODE_ENABLED);
    if (!compress)
        std::cerr << "Skipping deflate: filter not available for encode and decode\n";
    std::mt19937 rng(seed);
    bytes_t      dense(4 * mib);
    for (auto &v : dense)
        v = rng() % 16;
    auto edited = dense;
    std::fill_n(edited.begin() + start, length, 255);
    std::cout << "trial,order,seed,driver,phase,elapsed_ns,nodes,node_bytes,packs,pack_bytes,extents";
#ifdef OBJSTORE_NATIVE_PROFILE
    native_profile::header(std::cout);
#endif
    std::cout << '\n';
    const char *drivers[] = {"fixed", "hybrid", "sec2", "onion"};
    for (int i = 0; i < trials; ++i)
        for (int j = 0; j < 4; ++j) {
            auto driver = drivers[j ^ (i % 2)];
#ifdef OBJSTORE_NATIVE_PROFILE
            if (auto only = std::getenv("OBJSTORE_MAP_ONLY")) {
                CHECK(std::string_view(only) == "fixed" || std::string_view(only) == "hybrid");
                if (std::string_view(only) != driver)
                    continue;
            }
#endif
            run_t{fs::path(root) / std::to_string(i) / driver, driver, i + 1, j + 1}.run(base, dense, edited,
                                                                                         compress);
        }
    return 0;
}
catch (const std::exception &e) {
    std::cerr << "Map benchmark failed: " << e.what() << '\n';
    return 1;
}
