#include "test_map.h"
#include <array>
#include <fstream>

#include "test_binding.hpp"
#include "objstore/local_store.hpp"
#include "restart.hpp"

namespace {
using namespace restart;
namespace fs = std::filesystem;

struct target_t {
    sha256_t id;
    fs::path path;
    uint64_t offset;
};

// Change just the low byte of one unfiltered I32LE element. Its page is the only
// mapping, so a lost node or pack has a valid but wrong HDF5 image beneath it.
target_t
prepare(string_view object, const fixture_t &s, nt::bytes_t &image)
{
    if (object == "base")
        return {s.root.head.tip_commit_id, base_path, s.address};

    auto store   = local_store_t::open({fs::absolute("lineage"), fs::absolute("external")}).value();
    auto journal = objstore_test::native_journal(".");
    auto writer  = session_t::open_branch_write(*store, *journal, "main", {}).value();
    image.at(s.address) ^= std::byte{2};
    CHECK(writer->set_eoa(s.length) && writer->write(s.address, std::span(image).subspan(s.address, 1)));
    auto child = writer->publish();
    CHECK(child.status == publish_status_t::published);
    auto id     = child.commit_id;
    auto commit = read_commit(*store, format_hex64(id)).value();
    CHECK(commit.parent_id == s.root.head.tip_commit_id && commit.height == 1 &&
          commit.base_limit == s.length);
    if (object == "commit")
        return {id, fs::path("lineage/commits") / format_hex64(id), k_commit_header_bytes};
    auto node = format_hex64(commit.root_node_id);
    auto leaf = read_node(*store, node).value();
    auto slot = leaf.slots.at(s.address / page);
    CHECK(slot.kind == slot_kind_t::page);
    if (object == "node")
        // The only populated slot is the first record, regardless of its logical page.
        return {id, fs::path("lineage/nodes") / node, k_node_header_bytes + k_node_bitmap_bytes};
    CHECK(object == "pack");
    return {id, fs::path("lineage/packs") / format_hex64(slot.object_id),
            slot.byte_offset + s.address % page};
}

errc_t
damage(const target_t &target, string_view fault)
{
    const auto &path = target.path;
    auto        size = fs::file_size(path);
    CHECK(target.offset < size);
    std::printf("%s %s offset=%zu size=%zu\n", fault.data(), path.c_str(), size_t(target.offset),
                size_t(size));
    if (fault == "missing") {
        CHECK(fs::remove(path));
        return errc_t::not_found;
    }
    if (fault == "short") {
        fs::resize_file(path, size - 1);
        return errc_t::short_object;
    }
    CHECK(fault == "corrupt");
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    char         byte;
    CHECK(file.seekg(target.offset).get(byte) && file.seekp(target.offset).put(byte ^ 1));
    file.close();
    CHECK(file && fs::file_size(path) == size);
    return errc_t::corrupt;
}

// Require the actual object fetch on each path. Metadata can come from the
// external file, but a mapped element must never be requested there.
void
check_requests(const target_t &target, uint64_t address)
{
    CHECK(!trace().lost);
    const auto key   = target.path.filename().string();
    const auto id    = format_hex64(target.id);
    bool       found = false;
    for (const auto &r : trace().requests) {
        CHECK(!r.threw);
        if (r.kind == immutable_kind_t::commit)
            CHECK(r.key == id);
        if (r.key == key)
            found = true;
        if (target.path != base_path && r.op == "get_external_range")
            CHECK(address < r.offset || address - r.offset >= r.length);
    }
    CHECK(found);
}

// Correlate the negative callback with the damaged object, not an unrelated
// library error. The raw pack is needed only when H5Dread reaches this chunk.
void
check_failed_read(const target_t &target, bool pack, uint64_t address)
{
    const auto key = target.path.filename().string();
    CHECK(std::ranges::any_of(trace().events, [&](const auto &e) {
        if (e.op != "read" || e.result >= 0)
            return false;
        if (pack && (e.type != H5FD_MEM_DRAW || address < e.address || address - e.address >= e.length))
            return false;
        return std::ranges::any_of(trace().requests, [&](const auto &r) {
            return r.key == key && r.serial == e.serial && r.sequence == e.sequence && r.order > e.order;
        });
    }));
}

void
native_read(const target_t &target, string_view object, os_mode_t mode, bool verify, bool fail,
            int32_t expected)
{
    os_store_t *store = nullptr;
    CHECK(os_store_open(fs::absolute("lineage").c_str(), fs::absolute("external").c_str(), &store) == OS_OK);
    os_txn_t *t        = nullptr;
    auto      id       = format_hex64(target.id);
    auto      selector = mode == OS_COMMIT ? id.c_str() : "main";
    auto      rc       = test_begin(store, mode, selector, nullptr, "logical.h5", verify, &t);
    if (fail && object == "commit") {
        CHECK(rc == OS_ERROR && !t);
        CHECK(os_store_free(&store) == OS_OK);
        return;
    }
    os_info_t info{};
    CHECK(rc == OS_OK && t && os_info(t, &info) == OS_OK && info.pin == id);
    auto p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_cache(p, 0, 0, 0, 0.0) >= 0 && H5Pset_fapl_objstore(p, t) >= 0);
    hid_t f;
    rc = os_open(t, p, &f);
    CHECK(H5Pclose(p) >= 0);
    if (fail && object != "pack") {
        CHECK(rc == OS_ERROR && f == H5I_INVALID_HID);
        CHECK(os_release(t) == OS_OK);
    }
    else {
        CHECK(rc == OS_OK && f >= 0);
        auto d = H5Dopen2(f, "data", H5P_DEFAULT);
        CHECK(d >= 0);
        if (fail) {
            std::array<int32_t, elements> data{};
            CHECK(H5Dread(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, data.data()) < 0);
            CHECK(os_decide(t, 0) == OS_OK);
        }
        else
            verify_dataset(d, expected);
        CHECK(H5Dclose(d) >= 0);
        CHECK((fail ? os_release(t) : os_close(t)) == OS_OK);
    }
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK && os_store_free(&store) == OS_OK);
}

void
check_both(const target_t &target, string_view object, uint64_t address, bool verify, errc_t code,
           int32_t expected, const nt::bytes_t &image)
{
    std::printf("verify=%d expected=%s value=%d\n", verify, to_string(code).data(), expected);
    for (auto mode : {OS_COMMIT, OS_BRANCH}) {
        trace()         = {};
        trace().enabled = true;
        native_read(target, object, mode, verify, code != errc_t::ok, expected);
        check_requests(target, address);
        if (code != errc_t::ok && object != "commit")
            check_failed_read(target, object == "pack", address);
    }

    trace()               = {};
    trace().enabled       = true;
    auto            store = local_store_t::open({fs::absolute("lineage"), fs::absolute("external")}).value();
    auto            observer = nt::observe(*store);
    engine_config_t cfg;
    cfg.base_verify = verify ? base_verify_t::on : base_verify_t::off;
    nt::bytes_t out;
    auto        result = export_commit(*observer, target.id, cfg, [&](auto bytes) -> result_t<void> {
        out.insert(out.end(), bytes.begin(), bytes.end());
        return {};
    });
    if (code == errc_t::ok)
        CHECK(result && out == image);
    else {
        CHECK(!result && result.error().code == code);
        CHECK(out.empty()); // This fixture fits in a single export request.
    }
    check_requests(target, address);
}

void
run(string_view object, string_view fault)
{
    auto          s      = setup();
    auto          image  = contents(base_path);
    auto          target = prepare(object, s, image);
    const bool    base   = object == "base";
    const int32_t value  = base ? original : original ^ 2;
    check_both(target, object, s.address, false, errc_t::ok, value, image);
    if (base)
        check_both(target, object, s.address, true, errc_t::ok, value, image);

    auto code = damage(target, fault);
    if (base)
        check_both(target, object, s.address, true, code, value, image);
    if (base && code == errc_t::corrupt) {
        image.at(s.address) ^= std::byte{1};
        check_both(target, object, s.address, false, errc_t::ok, original ^ 1, image);
    }
    else
        check_both(target, object, s.address, false, code, value, image);
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 3 && H5open() >= 0 && H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr) >= 0);
        objstore_test::scratch_dir_t dir("native_n4");
        auto                         cwd = fs::current_path();
        fs::current_path(dir.external_root().parent_path());
        run(argv[1], argv[2]);
        fs::current_path(cwd);
        CHECK(H5close() >= 0);
    });
}
