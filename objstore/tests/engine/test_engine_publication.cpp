#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

enum class fault_t { none, second_pack, conflict, upload, lookup, pre_cas, unknown_before, unknown_after };

// Count attempts outside this decorator, including calls which never reach the local store.
struct faults_t : observed_store_t {
    using observed_store_t::observed_store_t;
    fault_t fault = fault_t::none;

    result_t<put_receipt_t>
    put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> data) override
    {
        if (fault == fault_t::second_pack && kind == immutable_kind_t::pack && packs == 1)
            return std::unexpected(objstore::error_t{errc_t::io_error, "second pack"});
        if (fault == fault_t::conflict && kind == immutable_kind_t::pack)
            return std::unexpected(objstore::error_t{errc_t::conflict, "pack conflict"});
        if (fault == fault_t::upload && kind == immutable_kind_t::node)
            return std::unexpected(objstore::error_t{errc_t::io_error, "node upload"});
        return observed_store_t::put_immutable(kind, id, data);
    }

    result_t<std::vector<std::byte>>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        if (fault == fault_t::lookup && kind == immutable_kind_t::node)
            return std::unexpected(objstore::error_t{errc_t::not_found, "missing leaf"});
        return observed_store_t::get_immutable(kind, id, limit);
    }

    put_ref_result_t
    put_ref(std::string_view name, std::span<const std::byte> body, const ref_condition_t &cond) override
    {
        if (fault == fault_t::pre_cas)
            return {cas_outcome_t::failed_pre_cas, errc_t::unsupported, {}, "before CAS"};
        if (fault != fault_t::unknown_before) {
            auto result = observed_store_t::put_ref(name, body, cond);
            if (fault != fault_t::unknown_after)
                return result;
            CHECK(result.outcome == cas_outcome_t::ok);
        }
        return {cas_outcome_t::unknown, errc_t::uncertain, {}, "no reply"};
    }
};

struct fixture_t : c1_fixture_t {
    faults_t        faults{*store};
    counted_store_t calls{faults};
    loaded_ref_t    prior = read_ref(*store, "main").value();
};

void
refused(const publish_result_t &result, reason_t reason, errc_t code = errc_t::invalid_argument)
{
    CHECK(result.status == publish_status_t::refused && result.error.reason == reason &&
          result.error.code == code);
    CHECK(is_all_zero(result.commit_id) && result.head == ref_head_t{});
}

void
no_mutation(session_t &session, reason_t reason)
{
    const auto state = session.state();
    check_error(session.write(0, t1_write_payload(1, 1)), errc_t::invalid_argument, reason);
    check_error(session.truncate(), errc_t::invalid_argument, reason);
    check_error(session.flush(), errc_t::invalid_argument, reason);
    refused(session.publish(), reason);
    CHECK(session.state() == state);
}

void
terminal(session_t &session, session_state_t state, const counted_store_t &calls)
{
    CHECK(session.state() == state);
    const auto reads = calls.reads, writes = calls.writes();
    no_mutation(session, reason_t::bad_state);
    std::byte out{0xa5};
    check_error(session.set_eoa(1), errc_t::invalid_argument, reason_t::bad_state);
    check_error(session.read(0, {&out, 1}), errc_t::invalid_argument, reason_t::bad_state);
    check_error(session.abort(), errc_t::invalid_argument, reason_t::bad_state);
    CHECK(session.state() == state && out == std::byte{0xa5});
    CHECK(calls.reads == reads && calls.writes() == writes);
}

void
inspect_and_abort(fixture_t &f, session_t &writer, std::span<const std::byte> expected)
{
    CHECK(writer.state() == session_state_t::refused && writer.pinned_commit() == f.c1);
    CHECK(writer.eof() == 16384 && writer.base_limit() == 5000);
    const auto writes = f.calls.writes();
    CHECK(writer.set_eoa(16384));
    check_bytes(writer, 0, expected);
    no_mutation(writer, reason_t::bad_state); // Matching EOA now must not permit a retry.
    const auto reads = f.calls.reads;
    CHECK(writer.abort() && !writer.stats().dirty && !writer.stats().staged);
    terminal(writer, session_state_t::aborted, f.calls);
    CHECK(f.calls.writes() == writes && f.calls.reads == reads);
    check_ref(*f.store, "main", f.prior);
}

void
mismatch(std::uint64_t eoa, bool dirty = false)
{
    fixture_t f;
    auto      writer = session_t::open_branch_write(f.calls, "main", {}).value();
    CHECK(writer->set_eoa(eoa));
    auto expected = reference_snapshots().front();
    if (dirty) {
        expected[0] = std::byte{0xee};
        CHECK(writer->write(0, std::span(expected).first(1)));
    }
    refused(writer->publish(), reason_t::eoa_ne_eof);
    CHECK(!writer->sticky_error() && writer->eoa() == eoa && !f.calls.writes());
    inspect_and_abort(f, *writer, expected);
}

void
sticky_flush(bool mismatch)
{
    fixture_t              f;
    auto                   writer = session_t::open_branch_write(f.calls, "main", {4164}).value();
    std::vector<std::byte> data;
    for (unsigned k : {3, 4, 5}) {
        const auto page = t1_write_payload(k, 4096);
        data.insert(data.end(), page.begin(), page.end());
    }
    auto check_pages = [&](unsigned staged) {
        for (unsigned i = 0; i < 3; ++i) {
            const auto before = f.calls.pack_stats;
            check_bytes(*writer, i * 4096, std::span(data).subspan(i * 4096, 4096));
            CHECK(f.calls.pack_stats == before + (i < staged));
        }
    };
    CHECK(writer->set_eoa(16384) && writer->write(0, data));
    f.faults.fault = fault_t::second_pack;
    check_error(writer->flush(), errc_t::io_error, reason_t::upload_failed);
    CHECK(f.calls.packs == 2 && writer->stats().dirty == 2 && writer->stats().staged == 1);
    CHECK(writer->state() == session_state_t::open && writer->sticky_error());
    check_pages(1); // Only the first page may resolve through a pack after the failed group.
    f.faults.fault = fault_t::conflict;
    check_error(writer->flush(), errc_t::conflict, reason_t::conflict);
    f.faults.fault = fault_t::none;
    CHECK(writer->flush() && !writer->stats().dirty && writer->stats().staged == 3);
    check_pages(3);
    CHECK(writer->sticky_error() && writer->sticky_error()->code == errc_t::io_error);
    CHECK(writer->sticky_error()->message == "second pack");
    if (mismatch)
        CHECK(writer->set_eoa(8000));
    refused(writer->publish(), reason_t::sticky_error, errc_t::io_error);
    CHECK(f.calls.writes() == 5 && f.calls.packs == 5);
    inspect_and_abort(f, *writer, data);
}

void
publication_error(fault_t fault, reason_t reason, errc_t code, std::string_view message, unsigned writes)
{
    fixture_t  f;
    auto       writer = session_t::open_branch_write(f.calls, "main", {}).value();
    const auto data   = t1_write_payload(3, 4096);
    CHECK(writer->set_eoa(16384) && writer->write(0, data));
    f.faults.fault    = fault;
    const auto result = writer->publish();
    refused(result, reason, code);
    CHECK(result.error.message == message && f.calls.writes() == writes);
    CHECK(f.calls.refs == (fault == fault_t::pre_cas ? 1u : 0u));
    CHECK(writer->sticky_error().has_value() == (fault == fault_t::conflict));
    inspect_and_abort(f, *writer, data);
}

void
reader_and_cas_states()
{
    fixture_t f;
    auto      reader = session_t::open_commit(f.calls, f.c1, {}).value();
    CHECK(reader->set_eoa(16384));
    no_mutation(*reader, reason_t::read_only);
    check_bytes(*reader, 0, reference_snapshots().front());
    CHECK(reader->abort() && !f.calls.writes());
    terminal(*reader, session_state_t::aborted, f.calls);

    auto stale  = session_t::open_branch_write(f.calls, "main", {}).value();
    auto winner = session_t::open_branch_write(f.calls, "main", {}).value();
    CHECK(winner->set_eoa(16384) && stale->set_eoa(16384));
    const auto ok = winner->publish();
    CHECK(ok.status == publish_status_t::published && ok.error.reason == reason_t::none &&
          ok.error.code == errc_t::ok);
    CHECK(ok.head == decode_ref(f.calls.last_body).value() && ok.commit_id == ok.head.tip_commit_id);
    terminal(*winner, session_state_t::published, f.calls);
    const auto lost = stale->publish();
    CHECK(lost.status == publish_status_t::lost && lost.error.reason == reason_t::cas_lost);
    CHECK(lost.error.code == errc_t::precondition_failed && lost.commit_id == lost.head.tip_commit_id);
    CHECK(lost.head == decode_ref(f.calls.last_body).value() && f.calls.refs == 2);
    terminal(*stale, session_state_t::lost, f.calls);
}

enum class operation_t { fork, genesis, advance };

void
unknown(operation_t op, fault_t fault)
{
    fixture_t f;
    f.faults.fault = fault;
    publish_result_t result;
    if (op == operation_t::advance) {
        auto writer = session_t::open_branch_write(f.calls, "main", {}).value();
        CHECK(writer->set_eoa(16384) && writer->write(0, t1_write_payload(3, 32)));
        result = writer->publish();
        terminal(*writer, session_state_t::unknown, f.calls);
        CHECK(std::get<if_match_t>(f.calls.last_condition).expected_token == f.prior.version_token);
        CHECK(read_commit(*f.store, format_hex64(result.commit_id)).value().parent_id == f.c1);
    }
    else {
        result = op == operation_t::fork ? fork_branch(f.calls, f.c1, "side")
                                         : create_genesis(f.calls, {"side", 12, {}, {}});
        CHECK(std::holds_alternative<if_none_match_star_t>(f.calls.last_condition));
        if (op == operation_t::fork)
            CHECK(f.calls.writes() == 1 && result.commit_id == f.c1);
        else
            CHECK(f.calls.writes() == 2 && f.calls.commits == 1);
        check_ref(*f.store, "main", f.prior);
    }
    CHECK(result.status == publish_status_t::unknown && result.error.reason == reason_t::cas_unknown);
    CHECK(result.error.code == errc_t::uncertain && result.error.message == "no reply");
    CHECK(result.head == decode_ref(f.calls.last_body).value() &&
          result.commit_id == result.head.tip_commit_id);
    CHECK(f.calls.refs == 1 && f.calls.ref_reads == (op == operation_t::advance ? 1u : 0u));
    // Inspect only through the underlying store, after destruction. Both outcomes must remain possible.
    if (fault == fault_t::unknown_after)
        CHECK(read_ref(*f.store, op == operation_t::advance ? "main" : "side").value().head == result.head);
    else if (op == operation_t::advance)
        check_ref(*f.store, "main", f.prior);
    else {
        const auto side = read_ref(*f.store, "side");
        CHECK(!side && side.error().code == errc_t::not_found);
    }
}

} // namespace

int
main()
{
    return run_test_main([] {
        mismatch(8000);
        mismatch(16385);
        mismatch(8000, true);
        sticky_flush(false);
        sticky_flush(true);
        publication_error(fault_t::conflict, reason_t::conflict, errc_t::conflict, "pack conflict", 1);
        publication_error(fault_t::lookup, reason_t::none, errc_t::not_found, "missing leaf", 1);
        publication_error(fault_t::upload, reason_t::upload_failed, errc_t::io_error, "node upload", 2);
        publication_error(fault_t::pre_cas, reason_t::ref_pre_cas, errc_t::unsupported, "before CAS", 4);
        reader_and_cas_states();
        for (auto op : {operation_t::fork, operation_t::genesis, operation_t::advance}) {
            unknown(op, fault_t::unknown_before);
            unknown(op, fault_t::unknown_after);
        }
    });
}
