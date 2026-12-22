#include "test_map.h"
#include "test_binding.hpp"
#include "objstore/local_store.hpp"
#include "replay.hpp"
#include "reuse.hpp"

namespace reuse {
namespace fs = std::filesystem;
using nt::bytes_t;
using objstore_test::scratch_dir_t;
using restart::page;

namespace {
sha256_t
setup(const scratch_dir_t &dir, bytes_t &base)
{
    auto path = dir.external_root() / "base.h5";
    auto fcpl = H5Pcreate(H5P_FILE_CREATE), p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(fcpl >= 0 && H5Pset_file_space_strategy(fcpl, H5F_FSPACE_STRATEGY_FSM_AGGR, false, 1) >= 0);
    hsize_t userblock;
    CHECK(H5Pget_userblock(fcpl, &userblock) >= 0 && !userblock);
    CHECK(p >= 0 && H5Pset_fapl_sec2(p) >= 0);
    auto       f = H5Fcreate(path.c_str(), H5F_ACC_EXCL, fcpl, p);
    H5G_info_t root;
    CHECK(f >= 0 && H5Gget_info(f, &root) >= 0 && !root.nlinks);
    CHECK(H5Fclose(f) >= 0 && H5Pclose(fcpl) >= 0 && H5Pclose(p) >= 0);
    base = restart::contents(path.c_str());
    CHECK(!base.empty());
    genesis_spec_t spec;
    spec.branch  = "main";
    spec.base    = commit_base_binding_t{"base.h5", {}, base.size(), sha256(base).value()};
    auto store   = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    auto journal = objstore_test::native_journal(dir.lineage_root().parent_path());
    auto result  = create_genesis(*store, *journal, spec);
    CHECK(result.status == publish_status_t::published);
    const auto id = result.head.tip_commit_id;
    CHECK(replay::exported(*store, id) == base &&
          read_commit(*store, format_hex64(id)).value().page_log2 == 12);
    std::printf("base sec2 bytes=%zu sha256=%s root=%s FSM_AGGR persist=0 threshold=1 userblock=0\n",
                base.size(), sha256_hex(base).value().c_str(), format_hex64(id).c_str());
    return id;
}

values_t
reference(const fs::path &path, recipe_t recipe, bool child)
{
    auto p = access_list();
    CHECK(H5Pset_fapl_sec2(p) >= 0);
    auto f = H5Fopen(path.c_str(), H5F_ACC_RDWR, p);
    CHECK(f >= 0);
    if (child)
        recipe.update(f);
    else
        recipe.edit(f);
    CHECK(H5Fclose(f) >= 0);
    f = H5Fopen(path.c_str(), H5F_ACC_RDONLY, p);
    CHECK(f >= 0 && H5Pclose(p) >= 0);
    auto values = recipe.verify(f, child);
    CHECK(H5Fclose(f) >= 0);
    return values;
}

struct session_t {
    os_txn_t *txn{};
    hid_t     file;
    uint64_t  serial;
    os_info_t
    info() const
    {
        os_info_t i;
        CHECK(os_info(txn, &i) == OS_OK && i.serial);
        return i;
    }
    session_t(os_store_t *store, os_mode_t mode, const sha256_t &id)
    {
        const auto pin       = format_hex64(id);
        trace().phase        = "begin";
        const auto *selector = mode == OS_COMMIT ? pin.c_str() : "main";
        CHECK(test_begin(store, mode, selector, nullptr, "reuse.h5", 0, &txn) == OS_OK);
        serial = info().serial;
        CHECK(info().pin == pin && info().state == OS_READY);
        trace().phase = "open";
        auto p        = access_list();
        CHECK(H5Pset_fapl_objstore(p, txn) >= 0 && os_open(txn, p, &file) == OS_OK);
        CHECK(H5Pclose(p) >= 0 && info().state == OS_ACTIVE);
        const auto *live = nt::callbacks(txn).file;
        CHECK(live && live->cls && !live->feature_flags);
        const H5FD_mem_t single[] = H5FD_FLMAP_SINGLE, control[] = H5FD_FLMAP_DICHOTOMY;
        CHECK(std::ranges::equal(live->cls->fl_map, trace().dichotomy ? control : single));
    }
    session_t(const session_t &)            = delete;
    session_t &operator=(const session_t &) = delete;

    void
    close_reader()
    {
        trace().phase = "reader-close";
        CHECK(os_close(txn) == OS_OK && os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
    }
    os_info_t
    publish(size_t application)
    {
        trace().phase = "close";
        CHECK(os_close(txn) == OS_OK && info().state == OS_CLOSED);
        trace().phase = "decide";
        CHECK(os_decide(txn, 1) == OS_OK);
        trace().phase = "publish";
        CHECK(os_publish(txn) == OS_OK);
        const auto i = info();
        CHECK(i.state == OS_PUBLISHED && os_free(&txn) == OS_OK);
        restart::check_publication(i, "main", false, false);
        std::printf("serial=%zu application=%zu parent=%s published=%s\n", size_t(serial), application, i.pin,
                    i.attempted);
        return i;
    }
};

void
check_reuse(uint64_t serial, recipe_t recipe, const locations_t &loc)
{
    const auto &events = trace().events;
    CHECK(!trace().lost && loc.before_free && loc.after_free < events.size());
    std::printf("serial=%zu free=%s address=%zu between orders %zu and %zu target=%zu\n", size_t(serial),
                recipe.raw_first ? "H5Dset_extent(c,64)" : "H5Ldelete(g1)", size_t(loc.freed),
                size_t(events[loc.before_free - 1].order), size_t(events[loc.after_free].order),
                size_t(loc.reused));
    const nt::event_t               *first = nullptr, *later = nullptr;
    std::vector<const nt::event_t *> writes;
    for (size_t i = 0; i < events.size(); ++i) {
        const auto &e = events[i];
        if (e.serial != serial || e.op != "write" || !e.length)
            continue;
        CHECK(!e.result && !e.discarded && e.type > H5FD_MEM_DEFAULT && e.type < H5FD_MEM_NTYPES);
        writes.push_back(&e);
        std::printf("write order=%zu sequence=%zu phase=%s type=%d address=%zu length=%zu\n", size_t(e.order),
                    size_t(e.sequence), e.phase.c_str(), int(e.type), size_t(e.address), e.length);
        if (i < loc.before_free && e.address == loc.freed &&
            e.type == (recipe.raw_first ? H5FD_MEM_DRAW : H5FD_MEM_OHDR))
            first = &e;
        if (i >= loc.after_free && !later && e.address == loc.reused &&
            e.type == (recipe.raw_first ? H5FD_MEM_OHDR : H5FD_MEM_DRAW))
            later = &e;
    }
    CHECK(first && later && first->sequence < later->sequence);
    CHECK(recipe.raw_first ? first->length == chunk * 4 : later->length == 36 * 4);
    // replay::check rereads every submission after publication. Require a real
    // pre-free submission of the selected bytes, not just two writes in cache.
    CHECK(std::ranges::any_of(trace().requests, [&](const auto &r) {
        if (r.serial != serial || r.op != "put_immutable" || r.kind != immutable_kind_t::pack ||
            r.phase != "before-free" || r.order <= first->order || r.order >= later->order)
            return false;
        return std::ranges::any_of(r.slices, [&](const auto &s) { return s.page == first->address / page; });
    }));
    const auto lo = std::max(first->address, later->address);
    const auto hi = std::min(first->address + first->length, later->address + later->length);
    std::printf("first seq=%zu %s later seq=%zu %s intersection start=%zu bytes=%zu\n",
                size_t(first->sequence), recipe.raw_first ? "DRAW" : "OHDR", size_t(later->sequence),
                recipe.raw_first ? "OHDR" : "DRAW", size_t(lo), size_t(hi > lo ? hi - lo : 0));
    if (trace().dichotomy) {
        // Exclude *any* cross-class reuse, not just the two selected writes.
        for (auto a : writes)
            for (auto b : writes)
                if (a->type == H5FD_MEM_DRAW && b->type != H5FD_MEM_DRAW)
                    CHECK(a->address + a->length <= b->address || b->address + b->length <= a->address);
    }
    else {
        CHECK(lo < hi);
        if (recipe.raw_first)
            CHECK(hi - lo == later->length);
    }
}

// Close the opaque adapter before opening the same lineage for independent
// replay. Never have two local stores open on one lineage at once.
replay::result_t
inspect(const scratch_dir_t &dir, const os_info_t &i, const bytes_t &parent)
{
    auto       store = local_store_t::open({dir.lineage_root(), dir.external_root(), false}).value();
    const auto id    = read_ref(*store, "main").value().head.tip_commit_id;
    CHECK(format_hex64(id) == i.attempted);
    return replay::check(trace(), i.serial, *store, parse_hex64(i.pin).value(), parent, id);
}

bytes_t
physical(object_store_t &store, const node_slot_t &slot)
{
    bytes_t bytes(page);
    CHECK(read_pack_page(store, format_hex64(slot.object_id), slot.byte_offset, page, bytes));
    return bytes;
}

// Metadata shares this page. A fetch from opening the group or the dataset
// does not show that the pinned raw read actually used the old pack.
void
check_pin_read(uint64_t serial, haddr_t element, const node_slot_t &slot, const bytes_t &saved)
{
    for (const auto &e : trace().events) {
        if (e.serial != serial || e.phase != "reread-pin" || e.op != "read" || e.type != H5FD_MEM_DRAW ||
            e.address != element || e.length < sizeof(int32_t))
            continue;
        CHECK(!e.result && e.bytes.size() == e.length);
        CHECK(std::equal(e.bytes.begin(), e.bytes.begin() + sizeof(int32_t), saved.begin() + element % page));
        for (const auto &r : trace().requests) {
            if (r.serial != serial || r.sequence != e.sequence || r.order <= e.order ||
                r.op != "get_immutable_range" || r.kind != immutable_kind_t::pack ||
                r.key != format_hex64(slot.object_id) || r.offset != slot.byte_offset)
                continue;
            CHECK(!r.threw && r.error == errc_t::ok && r.length == page && r.bytes == saved);
            std::printf(
                "pin serial=%zu DRAW sequence=%zu order=%zu range request=%zu pack=%s+%zu bytes=%zu\n",
                size_t(serial), size_t(e.sequence), size_t(e.order), size_t(r.order), r.key.c_str(),
                size_t(r.offset), r.bytes.size());
            return;
        }
    }
    CHECK(false && "missing pinned DRAW read from saved pack slice");
}

void
run(recipe_t recipe, bool control)
{
    scratch_dir_t dir("native_n2");
    bytes_t       base;
    const auto    root = setup(dir, base);
    const auto    path = dir.external_root() / "base.h5";
    const auto    copy = path.parent_path().parent_path() / "reference.h5";
    CHECK(fs::copy_file(path, copy));
    const auto expected = reference(copy, recipe, false);
    trace().enabled     = true;
    trace().dichotomy   = control;
    os_store_t *store{};
    CHECK(os_store_open(dir.lineage_root().c_str(), dir.external_root().c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, dir.lineage_root().parent_path()) == OS_OK);
    session_t  writer(store, OS_UPDATE, root);
    const auto loc  = recipe.edit(writer.file);
    const auto edit = writer.publish(recipe.raw_first ? 128 * 4 + 4 : 36 * 4);
    CHECK(os_store_free(&store) == OS_OK);
    check_reuse(edit.serial, recipe, loc);
    const auto parent = inspect(dir, edit, base);
    const auto id     = parse_hex64(edit.attempted).value();
    const auto index  = loc.element / page;
    const auto slot   = parent.slots.at(index);
    bytes_t    saved;
    if (!control) {
        auto backend = local_store_t::open({dir.lineage_root(), dir.external_root(), false}).value();
        saved        = physical(*backend, slot);
        CHECK(loc.element % page + 4 <= page);
    }
    CHECK(os_store_open(dir.lineage_root().c_str(), dir.external_root().c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, dir.lineage_root().parent_path()) == OS_OK);
    session_t pin(store, OS_COMMIT, id);
    trace().phase = "verify-parent";
    CHECK(recipe.verify(pin.file, false) == expected);
    std::printf("sec2 logical match: sentinel, links, types, extents, %s[%zu] first=%d %s\n", recipe.name(),
                expected.size(), int(expected.front()), recipe.raw_first ? "g/a=4711" : "g1 absent");
    if (!control) {
        const auto updated = reference(copy, recipe, true);
        session_t  next(store, OS_UPDATE, id);
        recipe.update(next.file);
        const auto child = next.publish(4);
        session_t  fresh(store, OS_BRANCH, parse_hex64(child.attempted).value());
        trace().phase = "verify-child";
        CHECK(recipe.verify(fresh.file, true) == updated);
        fresh.close_reader();
        trace().phase = "reread-pin";
        CHECK(pin.info().pin == format_hex64(id) && recipe.verify(pin.file, false) == expected);
        check_pin_read(pin.serial, loc.element, slot, saved);
        pin.close_reader();
        CHECK(os_store_free(&store) == OS_OK);
        const auto  result  = inspect(dir, child, parent.image);
        const auto &changed = result.slots.at(index);
        CHECK(changed.object_id != slot.object_id || changed.byte_offset != slot.byte_offset);
        auto backend = local_store_t::open({dir.lineage_root(), dir.external_root(), false}).value();
        CHECK(replay::exported(*backend, id) == parent.image && physical(*backend, slot) == saved);
        std::printf("pin serial=%zu %s[0] address=%zu old=%d child=%d page=%zu old=%s+%zu new=%s+%zu "
                    "unchanged export=%zu sha256=%s unchanged slice=%zu sha256=%s\n",
                    size_t(pin.serial), recipe.name(), size_t(loc.element), int(expected.front()),
                    int(updated.front()), size_t(index), format_hex64(slot.object_id).c_str(),
                    size_t(slot.byte_offset), format_hex64(changed.object_id).c_str(),
                    size_t(changed.byte_offset), parent.image.size(),
                    sha256_hex(parent.image).value().c_str(), saved.size(),
                    sha256_hex(saved).value().c_str());
    }
    else {
        pin.close_reader();
        CHECK(os_store_free(&store) == OS_OK);
    }
    CHECK(!trace().lost && restart::contents(path.c_str()) == base);
}
} // namespace
} // namespace reuse

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 3);
        const std::string_view direction = argv[1], map = argv[2];
        CHECK(direction == "raw_to_meta" || direction == "meta_to_raw");
        CHECK(map == "single" || map == "dichotomy");
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        CHECK(H5open() >= 0);
        std::printf("N2 %s %s %s block sizes=0 raw cache=off page=%zu\n", argv[1], argv[2], H5_VERS_INFO,
                    size_t(restart::page));
        reuse::run({direction == "raw_to_meta"}, map == "dichotomy");
        CHECK(H5close() >= 0);
    });
}
