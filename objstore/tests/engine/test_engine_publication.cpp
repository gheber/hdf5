#include <cerrno>

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
#include "journal_test_hooks.hpp"
#endif
#include "test_journal.hpp"
#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

enum class fault_t { none, second_pack, conflict, upload, lookup, pre_cas, unknown_before, unknown_after };

// Count attempts outside this decorator, including calls which never reach the local store.
struct faults_t : observed_store_t {
    using observed_store_t::observed_store_t;
    session_t *preparing  = nullptr;
    session_t *publishing = nullptr;
    fault_t    fault      = fault_t::none;

    result_t<put_receipt_t>
    put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> data) override
    {
        if (preparing && kind == immutable_kind_t::pack) {
            check_error(preparing->abort(), errc_t::invalid_argument, reason_t::bad_state);
            check_error(preparing->set_eoa(0), errc_t::invalid_argument, reason_t::bad_state);
            preparing = nullptr;
        }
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
        if (publishing) {
            CHECK(publishing->state() == session_state_t::unknown);
            CHECK(!publishing->detach() && !publishing->abort());
            CHECK(!publishing->reconcile(1) && !publishing->retry_exact());
            publishing = nullptr;
        }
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
    if (state != session_state_t::unknown)
        CHECK(!session.reconcile(1) && !session.retry_exact());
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
    test_journal_t owner;
    fixture_t      f;
    auto           writer = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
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
    test_journal_t owner;
    fixture_t      f;
    auto           writer = session_t::open_branch_write(f.calls, *owner.journal, "main", {4164}).value();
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
    test_journal_t owner;
    fixture_t      f;
    auto           writer = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
    const auto     data   = t1_write_payload(3, 4096);
    CHECK(writer->set_eoa(16384) && writer->write(0, data));
    f.faults.fault    = fault;
    const auto result = writer->publish();
    CHECK(result.error.message == message && f.calls.writes() == writes);
    if (fault == fault_t::pre_cas) {
        CHECK(result.status == publish_status_t::unknown && result.error.reason == reason &&
              result.error.code == code && f.calls.refs == 1);
        CHECK(owner.journal->load(result.op).value().request.head() == result.head);
        terminal(*writer, session_state_t::unknown, f.calls);
        check_ref(*f.store, "main", f.prior);
        return;
    }
    refused(result, reason, code);
    CHECK(!f.calls.refs);
    CHECK(writer->sticky_error().has_value() == (fault == fault_t::conflict));
    inspect_and_abort(f, *writer, data);
}

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
using journal_test::step;
step fail_at;
bool injected;

int
journal_fault(step at) noexcept
{
    if (at == step::directory_sync && (fail_at == step::rollback_unlink || fail_at == step::rollback_sync))
        return EIO; // Enter rollback after a successful rename.
    if (at != fail_at)
        return 0;
    injected = true;
    return at == step::install ? ENOSPC : EIO;
}

void
detach_faults()
{
    test_journal_t owner;
    fixture_t      f;
    auto           writer = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
    CHECK(writer->set_eoa(writer->eof()));
    f.faults.fault = fault_t::unknown_before;
    auto result    = writer->publish();
    CHECK(result.status == publish_status_t::unknown && result.intent_digest);
    for (auto fault : {step::load_file_sync, step::load_dir_sync}) {
        fail_at             = fault;
        injected            = false;
        journal_test::fault = journal_fault;
        CHECK(!writer->detach() && injected);
        journal_test::fault = nullptr;
        terminal(*writer, session_state_t::unknown, f.calls);
    }
    // Fence this owner with a different operation after the original send.
    fail_at             = step::install_after_rename;
    journal_test::fault = journal_fault;
    auto other          = fork_branch(f.calls, *owner.journal, f.c1, "other");
    journal_test::fault = nullptr;
    CHECK(other.status == publish_status_t::journal_uncertain && owner.journal->fenced());
    CHECK(!writer->detach() && f.calls.refs == 1);
    terminal(*writer, session_state_t::unknown, f.calls);
}

void
installation(step fault)
{
    test_journal_t owner;
    fixture_t      f;
    auto           writer = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
    const auto     data   = t1_write_payload(3, 4096);
    CHECK(writer->set_eoa(16384) && writer->write(0, data) && writer->flush());
    fail_at             = fault;
    injected            = false;
    journal_test::fault = journal_fault;
    const auto result   = writer->publish();
    journal_test::fault = nullptr;
    CHECK(injected && !is_all_zero(result.op));
    CHECK(f.calls.packs == 1 && f.calls.nodes == 1 && f.calls.commits == 1 && !f.calls.refs);
    check_ref(*f.store, "main", f.prior);

    if (fault == step::install || fault == step::directory_sync) {
        refused(result, reason_t::journal_failed, errc_t::io_error);
        CHECK(!owner.journal->fenced());
        inspect_and_abort(f, *writer, data);
    }
    else {
        CHECK(result.status == publish_status_t::journal_uncertain && result.error.code == errc_t::uncertain);
        CHECK(result.error.reason == reason_t::journal_uncertain && owner.journal->fenced());
        CHECK(!writer->detach() && !result.intent_digest);
        auto reads = f.calls.reads;
        CHECK(!writer->reconcile(1) && !writer->retry_exact() && f.calls.reads == reads);
        CHECK(!owner.journal->scan().complete());
        terminal(*writer, session_state_t::unknown, f.calls);
    }
    writer.reset();
    auto binding = owner.journal->binding();
    owner.journal.reset();
    auto reopened = local_journal_t::open(owner.scratch.lineage_root().parent_path(), binding).value();
    auto scan     = reopened->scan();
    CHECK(scan.complete() && !f.calls.refs);
    if (fault != step::install_after_rename && fault != step::rollback_unlink) {
        // Failed rollback sync leaves no visible name, but could not justify abort above.
        CHECK(scan.intents.empty());
        return;
    }
    CHECK(scan.intents.size() == 1 && scan.intents.front().op == result.op);
    auto record = reopened->load(result.op).value();
    CHECK(record.kind == publication_kind_t::advance && record.request.branch() == "main");
    CHECK(record.request.head() == result.head && result.head.tip_commit_id == result.commit_id);
    CHECK(record.request.prior() && record.request.prior()->head == f.prior.head &&
          record.request.prior()->version_token == f.prior.version_token);
    CHECK(read_commit(*f.store, format_hex64(result.commit_id)).value().op_id == result.op);
    CHECK(record.staged.size() == f.calls.puts.size());
    for (const auto &put : f.calls.puts)
        CHECK(std::ranges::any_of(record.staged, [&](const auto &object) {
            return object.kind == put.kind && format_hex64(object.id) == put.id;
        }));
}
#endif

void
reader_and_cas_states()
{
    test_journal_t owner;
    fixture_t      f;
    auto           reader = session_t::open_commit(f.calls, f.c1, {}).value();
    CHECK(reader->set_eoa(16384));
    no_mutation(*reader, reason_t::read_only);
    check_bytes(*reader, 0, reference_snapshots().front());
    CHECK(reader->abort() && !f.calls.writes());
    terminal(*reader, session_state_t::aborted, f.calls);

    auto stale  = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
    auto winner = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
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

void
live_recovery(bool delivered, bool compete)
{
    test_journal_t owner;
    fixture_t      f;
    auto           writer = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
    CHECK(!writer->reconcile(1) && !writer->retry_exact());
    CHECK(writer->set_eoa(16384) && writer->write(0, t1_write_payload(3, 32)));
    f.faults.fault = delivered ? fault_t::unknown_after : fault_t::unknown_before;
    auto result    = writer->publish();
    CHECK(result.status == publish_status_t::unknown && result.intent_digest);
    auto body   = f.calls.last_body;
    auto writes = f.calls.writes();
    auto reads  = f.calls.reads;
    CHECK(!writer->reconcile(0) && f.calls.reads == reads);
    auto proof = writer->reconcile(1).value();
    CHECK(!proof.attempted && !proof.backend_violation && proof.retryable == !delivered);
    CHECK(f.calls.writes() == writes && f.calls.refs == 1);
    if (delivered)
        CHECK(proof.outcome == recovery_outcome_t::ok);
    else {
        CHECK(proof.outcome == recovery_outcome_t::unknown && writer->stats().staged);
        if (compete) {
            auto other = session_t::open_branch_write(*f.store, *owner.journal, "main", {}).value();
            CHECK(other->set_eoa(other->eof()) && other->publish().status == publish_status_t::published);
            CHECK(!writer->retry_exact().value().attempted);
            CHECK(writer->reconcile(1).value().outcome == recovery_outcome_t::unknown);
            CHECK(writer->reconcile(2).value().outcome == recovery_outcome_t::lost);
            CHECK(f.calls.writes() == writes);
        }
        else {
            f.faults.publishing = writer.get();
            f.faults.fault      = fault_t::none;
            proof               = writer->retry_exact().value();
            CHECK(!f.faults.publishing && proof.attempted && proof.outcome == recovery_outcome_t::ok);
            CHECK(f.calls.writes() == writes + 1 && f.calls.refs == 2 && f.calls.last_body == body);
            CHECK(std::get<if_match_t>(f.calls.last_condition).expected_token == f.prior.version_token);
        }
    }
    terminal(*writer, compete ? session_state_t::lost : session_state_t::published, f.calls);
    CHECK(!writer->detach() && writer->pinned_commit() == f.c1);
    writer.reset();
    CHECK(owner.journal->matches(result.op, *result.intent_digest));
}

enum class operation_t { fork, genesis, advance };

void
unknown(operation_t op, fault_t fault)
{
    test_journal_t owner;
    fixture_t      f;
    f.faults.fault = fault;
    publish_result_t result;
    if (op == operation_t::advance) {
        auto writer = session_t::open_branch_write(f.calls, *owner.journal, "main", {}).value();
        CHECK(writer->set_eoa(16384) && writer->write(0, t1_write_payload(3, 32)));
        CHECK(!writer->detach());
        f.faults.preparing  = writer.get();
        f.faults.publishing = writer.get();
        result              = writer->publish();
        CHECK(!f.faults.preparing && !f.faults.publishing && result.intent_digest);
        terminal(*writer, session_state_t::unknown, f.calls);
        const auto reads = f.calls.reads, writes = f.calls.writes();
        const auto saved = owner.journal->load(result.op).value();
        CHECK(saved.staged.size() > 1 && writer->stats().staged);
        const auto binding = owner.journal->binding();
        const auto dir     = owner.scratch.lineage_root().parent_path();
        const auto path = dir / ("intent-" + format_hex32(binding.lineage) + "-" + format_hex32(result.op));
        std::filesystem::rename(path, dir / "saved");
        CHECK(!writer->detach() && writer->stats().staged);
        // Same valid request and operation, but omit the pack and node evidence.
        staged_ledger_t reduced;
        for (const auto &entry : saved.staged)
            if (entry.kind == immutable_kind_t::commit)
                CHECK(reduced.record_reuse(*f.store, entry.kind, entry.id, entry.size));
        CHECK(owner.journal->persist(result.op, saved.kind, saved.request, reduced));
        CHECK(owner.journal->load(result.op).value().staged.size() == 1);
        auto proof = writer->reconcile(1).value();
        CHECK(proof.outcome == recovery_outcome_t::unknown && !proof.retryable);
        CHECK(!writer->retry_exact().value().attempted);
        CHECK(!writer->detach() && writer->stats().staged);
        terminal(*writer, session_state_t::unknown, f.calls);
        std::filesystem::rename(dir / "saved", path);
        CHECK(writer->detach() && !writer->stats().staged && writer->pinned_commit() == f.c1);
        terminal(*writer, session_state_t::detached, f.calls);
        CHECK(f.calls.reads == reads && f.calls.writes() == writes);
        writer.reset();
        owner.journal.reset();
        owner.journal = local_journal_t::open(dir, binding).value();
        CHECK(owner.journal->load(result.op).value().staged == saved.staged);
        CHECK(std::get<if_match_t>(f.calls.last_condition).expected_token == f.prior.version_token);
        CHECK(read_commit(*f.store, format_hex64(result.commit_id)).value().parent_id == f.c1);
    }
    else {
        result = op == operation_t::fork ? fork_branch(f.calls, *owner.journal, f.c1, "side")
                                         : create_genesis(f.calls, *owner.journal, {"side", 12, {}, {}});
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
    auto record = owner.journal->load(result.op).value();
    CHECK(record.request.head() == result.head &&
          std::ranges::equal(record.request.body(), f.calls.last_body));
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
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        detach_faults();
        for (auto fault : {step::install, step::directory_sync, step::install_after_rename,
                           step::rollback_unlink, step::rollback_sync})
            installation(fault);
#endif
        reader_and_cas_states();
        live_recovery(true, false);
        live_recovery(false, true);
        live_recovery(false, false);
        for (auto op : {operation_t::fork, operation_t::genesis, operation_t::advance}) {
            unknown(op, fault_t::unknown_before);
            unknown(op, fault_t::unknown_after);
        }
    });
}
