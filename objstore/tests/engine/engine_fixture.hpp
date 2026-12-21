#pragma once

#include "observed_store.hpp"
#include "session_target.hpp"
#include "t1_trace.hpp"

namespace objstore_test {

// Reconstruct both reference files without consulting any stored objects.
inline std::vector<std::vector<std::byte>>
reference_snapshots()
{
    const auto   t = t1_trace(true);
    flat_model_t model(t.initial, t.max_bytes);
    for (const auto &op : t.ops)
        apply_to_model(model, op);
    CHECK(model.snapshots().size() == 2);
    CHECK(objstore::sha256_hex(model.snapshots()[0]).value() == k_c1);
    CHECK(objstore::sha256_hex(model.snapshots()[1]).value() == k_c2);
    return model.snapshots();
}

inline void
check_reader(objstore::session_t &reader, const objstore::sha256_t &pin,
             const std::vector<std::byte> &expected, std::uint64_t base_limit = 5000)
{
    CHECK(reader.pinned_commit() == pin && reader.eoa() == 0);
    CHECK(reader.eof() == expected.size() && reader.base_limit() == base_limit);
    CHECK(reader.set_eoa(expected.size()));
    std::vector<std::byte> actual(expected.size(), std::byte{0xa5});
    CHECK(reader.read(0, actual) && actual == expected);
}

inline void
check_ref(objstore::object_store_t &store, std::string_view branch, const objstore::loaded_ref_t &expected)
{
    const auto current = objstore::read_ref(store, branch).value();
    CHECK(current.head == expected.head && current.version_token == expected.version_token);
}

// Stop at the process boundary, before the trace's reopen operation.
inline objstore::sha256_t
write_c1(objstore::object_store_t &store, const objstore::sha256_t &genesis, char *discard_exe = nullptr)
{
    using namespace objstore;
    t1_marks_t marks;
    auto       t = t1_trace(false, &marks);
    t.ops.resize(marks.reopen_c1);
    if (discard_exe)
        t.ops.pop_back(); // No publish.
    const auto       prior = read_ref(store, "main").value();
    observed_store_t calls(store);
    session_target_t target(calls, genesis);
    CHECK(target.writer().base_limit() == t1_base_size);
    std::string step5, step9;
    const auto  r = run_trace(t, target, [&](std::size_t i, std::uint64_t, std::span<const std::byte> bytes) {
        if (i == marks.step5_read)
            step5 = sha256_hex(bytes).value();
        if (i == marks.step9_read)
            step9 = sha256_hex(bytes).value();
    });
    if (!r.ok)
        throw std::runtime_error(r.message);
    CHECK(step5 == k_step5 && step9 == k_step9);
    CHECK(calls.packs == 2);
    if (discard_exe) {
        CHECK(target.writer().stats().staged == 3 && target.writer().stats().dirty == 0);
        CHECK(calls.nodes == 0 && calls.commits == 0 && calls.refs == 0);
        check_ref(store, "main", prior);
        // Replace the live writer without abort or destructors. The store FDs are close-on-exec.
        char  mode[] = "--discard";
        char *args[]{discard_exe, mode, nullptr};
        ::execv(discard_exe, args);
        throw std::system_error(errno, std::generic_category(), "execv --discard");
    }
    CHECK(calls.nodes == 1 && calls.commits == 1 && calls.refs == 1);
    CHECK(std::get<if_match_t>(calls.last_condition).expected_token == prior.version_token);
    CHECK(target.commits().size() == 1);
    const auto id = target.commits().front();
    CHECK(read_ref(store, "main").value().head.tip_commit_id == id);
    CHECK(read_commit(store, format_hex64(id)).value().parent_id == genesis);
    return id;
}

struct base_fixture_t {
    scratch_dir_t                            dir{"engine_base"};
    std::unique_ptr<objstore::local_store_t> store =
        objstore::local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    objstore::sha256_t genesis = init_trace(*store, dir.external_root(), t1_trace(false));
};

struct c1_fixture_t : base_fixture_t {
    objstore::sha256_t c1 = write_c1(*store, genesis);
};

inline void
check_bytes(objstore::session_t &session, std::uint64_t addr, std::span<const std::byte> expected)
{
    std::vector<std::byte> actual(expected.size(), std::byte{0xa5});
    CHECK(session.read(addr, actual));
    CHECK(std::ranges::equal(actual, expected));
}

template <class T>
void
check_error(const objstore::eresult_t<T> &result, objstore::errc_t code,
            objstore::reason_t reason = objstore::reason_t::none)
{
    CHECK(!result && result.error().code == code && result.error().reason == reason);
}

inline objstore::sha256_t
write_c2(objstore::session_t &writer)
{
    CHECK(writer.eoa() == 0 && writer.eof() == 16384 && writer.base_limit() == 5000);
    CHECK(writer.set_eoa(6000) && writer.truncate());
    CHECK(writer.set_eoa(16384) && writer.eof() == 6000);
    auto check_gap = [&] {
        std::vector<std::byte> actual(17, std::byte{0xa5});
        CHECK(writer.read(9000, actual));
        CHECK(actual == std::vector<std::byte>(17));
    };
    check_gap();
    CHECK(writer.truncate() && writer.eof() == 16384);
    check_gap(); // Only the mask can hide the inherited nonzero mapping now.
    const auto result = writer.publish();
    CHECK(result.status == objstore::publish_status_t::published &&
          result.head.tip_commit_id == result.commit_id);
    return result.commit_id;
}

} // namespace objstore_test
