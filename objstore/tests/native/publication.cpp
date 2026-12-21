#include <unistd.h>

#include "gates.hpp"
#include "native.hpp"
#include "test_binding.hpp"

namespace gates {
namespace {
using kind_t = immutable_kind_t;

void
sticky(const fixture_t &s, string_view test)
{
    auto t = s.begin();
    open_file(t);
    auto [c, f] = nt::callbacks(t);
    CHECK(c && f);
    unsigned char byte   = 0x89;
    auto          flush  = [&] { return c->flush(f, H5P_DEFAULT, false); };
    auto          write  = [&](haddr_t a) { return c->write(f, H5FD_MEM_SUPER, H5P_DEFAULT, a, 1, &byte); };
    bool          range  = test == "n7_range";
    bool          hidden = test.ends_with("_untraced");
    string_view   op     = test.starts_with("n7_flush")      ? "flush"
                           : test.starts_with("n7_truncate") ? "truncate"
                                                             : "write";
    CHECK(flush() >= 0);
    auto seq        = last("flush").sequence + 1;
    auto events     = trace().events.size();
    trace().enabled = !hidden;
    if (!range)
        trace().fault = op == "flush" ? fault_t::flush : op == "write" ? fault_t::write : fault_t::truncate;
    auto rc = op == "flush"      ? flush()
              : op == "truncate" ? c->truncate(f, 0, false)
                                 : write(range ? info(t).eoa : 0);
    CHECK(rc < 0 && trace().fault == fault_t::none);
    auto check_first = [&] {
        auto i = info(t);
        CHECK(i.veto && i.first_failure == seq && i.callback == op);
        CHECK(string_view(i.reason) == (range ? "beyond_eoa" : "injected"));
    };
    check_first();
    barred(t);
    CHECK(flush() >= 0);
    trace().fault = op == "flush" ? fault_t::truncate : fault_t::flush;
    CHECK((op == "flush" ? c->truncate(f, 0, false) : flush()) < 0 && trace().fault == fault_t::none);
    check_first();
    CHECK(trace().events.size() == events + (hidden ? 0 : 3));
    trace().enabled = true;
    if (!hidden) {
        const auto &first = trace().events[events];
        CHECK(first.sequence == seq && first.op == op && first.result < 0);
        CHECK(trace().events[events + 1].result == 0 && trace().events[events + 2].result < 0);
    }
    CHECK(os_close(t) == OS_ERROR && last("H5Fclose").result >= 0 && count("close") == 1);
    CHECK(info(t).state == OS_FAILED && !info(t).attachments && !info(t).owns_file);
    check_first();
    barred(t);
    cleanup(t);
}

void
closing(const fixture_t &s, bool flush)
{
    auto t        = s.begin();
    auto f        = open_file(t);
    trace().fault = flush ? fault_t::closing_flush : fault_t::closing_truncate;
    CHECK(os_close(t) == OS_ERROR && trace().fault == fault_t::none);
    CHECK(count("H5Fclose") == 1 && last("H5Fclose").result < 0 && count("close") == 1);
    auto i = info(t);
    CHECK(i.state == OS_FAILED && i.veto && i.owns_file && !i.attachments && !i.borrows);
    CHECK(i.first_failure && string_view(i.callback) == (flush ? "flush" : "truncate"));
    bool found = false;
    for (const auto &e : trace().events)
        if (e.op == i.callback && e.sequence == i.first_failure)
            found = e.closing && e.result < 0 && e.order < last("close").order;
    CHECK(found && H5Iis_valid(f) > 0 && os_abort(t) == OS_BUSY);
    barred(t);
    cleanup(t);
    CHECK(count("H5Fclose") == 2 && last("H5Fclose").result >= 0 && count("close") == 1);
}

void
library(const fixture_t &s)
{
    auto t      = s.begin();
    auto f      = open_file(t);
    auto events = trace().events.size();
    CHECK(H5Gopen2(f, "", H5P_DEFAULT) < 0 && trace().events.size() == events);
    CHECK(!info(t).veto && !info(t).first_failure && os_decide(t, 0) == OS_OK);
    CHECK(info(t).veto && info(t).state == OS_FAILED);
    barred(t);
    cleanup(t);
    CHECK(count("close") == 1 && last("H5Fclose").result >= 0);
}

void
engine_exception(const fixture_t &s)
{
    auto t = s.begin();
    open_file(t);
    auto [c, f]        = nt::callbacks(t);
    unsigned char byte = 0x89;
    CHECK(c && f && c->write(f, H5FD_MEM_SUPER, 0, 0, 1, &byte) >= 0);
    trace().fault = fault_t::engine_throw;
    CHECK(c->flush(f, 0, false) < 0 && trace().fault == fault_t::none);
    auto i = info(t);
    CHECK(i.first_failure == last("flush").sequence && i.veto && string_view(i.callback) == "flush");
    CHECK(string_view(i.code) == "exception" && trace().requests.back().threw);
    CHECK(trace().requests.back().op == "put_immutable" && trace().requests.back().kind == kind_t::pack);
    auto requests = trace().requests.size();
    CHECK(c->flush(f, 0, false) < 0 && c->read(f, H5FD_MEM_DRAW, 0, 0, 1, &byte) < 0);
    CHECK(c->write(f, H5FD_MEM_SUPER, 0, 0, 1, &byte) < 0);
    barred(t);
    CHECK(os_close(t) == OS_ERROR && info(t).state == OS_FAILED);
    CHECK(info(t).first_failure == i.first_failure && string_view(info(t).callback) == "flush");
    CHECK(count("close") == 1 && last("H5Fclose").result < 0 && !info(t).attachments);
    CHECK(last("write").result == 0 && last("write").discarded);
    CHECK(last("write").order > last("H5Fclose").order && last("write").order < last("close").order);
    barred(t);
    cleanup(t);
    CHECK(trace().requests.size() == requests);
}

void
late_write(const fixture_t &s, bool throws)
{
    auto t = s.begin();
    open_file(t);
    CHECK(!info(t).first_failure && !count("write"));
    // The partial superblock write needs the rest of the page from the base.
    trace().fault = throws ? fault_t::base_throw : fault_t::base_error;
    CHECK(os_close(t) == OS_ERROR && trace().fault == fault_t::none);
    const auto &w = last("write");
    const auto &r = trace().requests.back();
    auto        i = info(t);
    CHECK(last("H5Fclose").order < last("flush").order && last("flush").closing);
    CHECK(last("flush").order < w.order && w.order < r.order && r.order < last("close").order);
    CHECK(w.type == H5FD_MEM_SUPER && !w.address && w.length && w.length < s.length);
    CHECK(w.before.state == OS_CLOSING && !w.before.veto && !w.before.first_failure);
    CHECK(r.op == "get_external_range" && r.sequence == w.sequence && r.threw == throws);
    CHECK(throws || r.error == errc_t::io_error);
    CHECK(i.state == OS_FAILED && i.veto && i.first_failure == w.sequence && w.after.veto);
    CHECK(string_view(i.callback) == "write" && string_view(i.code) == (throws ? "exception" : "io_error"));
    CHECK(string_view(i.reason) == (throws ? "exception" : "none"));
    CHECK(w.result == 0 && w.discarded && w.after.first_failure == w.sequence);
    CHECK(last("H5Fclose").result >= 0 && !i.owns_file);
    CHECK(!i.attachments && !i.borrows && count("close") == 1);
    CHECK(os_close(t) == OS_INVALID);
    barred(t);
    cleanup(t);
    CHECK(traffic() == traffic_t{});

    // The same engine failure outside close must return negative.
    t = s.begin();
    open_file(t);
    auto [c, f]        = nt::callbacks(t);
    unsigned char byte = 0x89;
    trace().fault      = throws ? fault_t::base_throw : fault_t::base_error;
    CHECK(c && f && c->write(f, H5FD_MEM_SUPER, 0, 0, 1, &byte) < 0);
    CHECK(trace().fault == fault_t::none && last("write").result < 0 && !last("write").discarded);
    CHECK(info(t).first_failure == last("write").sequence && string_view(info(t).code) == i.code);
    CHECK(os_close(t) == OS_ERROR);
    barred(t);
    cleanup(t);
}

void
mismatch(const fixture_t &s, bool high)
{
    auto t = s.begin();
    auto f = open_file(t);
    auto g = H5Gcreate2(f, "edit", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(g >= 0 && H5Gclose(g) >= 0 && H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
    trace().fault = high ? fault_t::eoa_high : fault_t::eoa_low;
    CHECK(os_close(t) == OS_OK && trace().fault == fault_t::none);
    auto i = info(t);
    CHECK(i.state == OS_CLOSED && !i.veto && !i.first_failure && !i.owns_file && !i.attachments);
    CHECK(count("H5Fclose") == 1 && last("H5Fclose").result >= 0 && last("close").result >= 0);
    const auto &e = last("set_eoa");
    CHECK(e.result == 0 && e.before.eoa == e.before.eof && e.before.eof == i.eof);
    CHECK(e.address == i.eoa && i.eoa == (high ? i.eof + 1 : i.eof - 1));
    CHECK(last("write").order < e.order && last("truncate").order < e.order && e.order < last("close").order);
    s.unchanged();
    auto staged = traffic();
    CHECK(staged.puts[0].count && staged.puts[0].bytes && !staged.puts[1].count && !staged.puts[2].count);
    std::printf("prior staging: %llu packs, %llu bytes\n", (unsigned long long)staged.puts[0].count,
                (unsigned long long)staged.puts[0].bytes);
    for (bool approve : {true, false}) {
        auto before = traffic();
        CHECK((approve ? os_decide(t, 1) : os_publish(t)) == OS_REFUSED);
        CHECK(traffic() == before && info(t).state == OS_FAILED && info(t).veto);
        CHECK(info(t).eoa == i.eoa && info(t).eof == i.eof && !info(t).first_failure);
        CHECK(string_view(info(t).reason) == "eoa_ne_eof");
        s.unchanged();
    }
    cleanup(t);
    CHECK(traffic() == staged);
}

os_txn_t *
eligible(const fixture_t &s, bool fork, hid_t *borrow = nullptr)
{
    auto t = s.begin(fork ? OS_FORK : OS_UPDATE);
    CHECK(os_publish(t) == OS_REFUSED && info(t).state == OS_READY);
    if (!fork) {
        if (borrow)
            *borrow = fapl(t);
        open_file(t);
        CHECK(os_detach(t) == OS_BUSY);
        barred(t);
        CHECK(os_close(t) == OS_OK && info(t).state == OS_CLOSED);
        auto i = info(t);
        CHECK(!i.veto && !i.first_failure && !i.attachments && !i.owns_file && i.eoa == i.eof);
        CHECK(os_publish(t) == OS_REFUSED && info(t).state == OS_CLOSED);
    }
    s.unchanged();
    auto before = traffic();
    CHECK(os_decide(t, 1) == OS_OK && info(t).state == OS_ELIGIBLE && traffic() == before);
    s.unchanged();
    return t;
}

void
upload(const fixture_t &s, string_view test)
{
    auto t    = eligible(s, false);
    auto kind = kind_t::pack;
    if (test == "n7_node") {
        kind          = kind_t::node;
        trace().fault = fault_t::node;
    }
    else if (test == "n7_commit") {
        kind          = kind_t::commit;
        trace().fault = fault_t::commit;
    }
    else if (test == "n7_receipt_digest")
        trace().fault = fault_t::receipt_digest;
    else if (test == "n7_receipt_size")
        trace().fault = fault_t::receipt_size;
    else {
        CHECK(test == "n7_pack");
        trace().fault = fault_t::pack;
    }
    auto before = trace().requests.size();
    CHECK(os_publish(t) == OS_REFUSED && trace().fault == fault_t::none);
    CHECK(info(t).state == OS_FAILED && info(t).veto && trace().requests.size() > before);
    const auto &r = trace().requests.back();
    CHECK(r.op == "put_immutable" && r.kind == kind && !r.threw);
    if (test.starts_with("n7_receipt")) {
        auto digest = sha256(r.bytes);
        CHECK(digest && r.receipt && r.error == errc_t::ok);
        CHECK((r.receipt->size != r.length) == test.ends_with("size"));
        CHECK((r.receipt->sha256 != *digest) == test.ends_with("digest"));
    }
    else
        CHECK(!r.receipt && r.error == errc_t::io_error);
    barred(t);
    cleanup(t);
}

unsigned probes;

void
check_busy(os_txn_t *t)
{
    ++probes;
    os_recovery_t proof{};
    CHECK(info(t).state == OS_UNRESOLVED);
    CHECK(os_reconcile(t, 1, &proof) == OS_BUSY && os_retry_exact(t, &proof) == OS_BUSY);
    CHECK(os_detach(t) == OS_BUSY && os_free(&t) == OS_BUSY && !proof.attempted);
}

void
live(const fixture_t &s, string_view test)
{
    bool          fork   = test.starts_with("n7_live_fork");
    bool          lost   = test.ends_with("lost");
    bool          retry  = test.ends_with("retry");
    hid_t         borrow = H5I_INVALID_HID;
    auto          t      = eligible(s, fork, retry ? &borrow : nullptr);
    os_recovery_t proof{};
    auto          before = trace().requests.size();
    CHECK(os_reconcile(t, 1, &proof) == OS_REFUSED && os_retry_exact(t, &proof) == OS_REFUSED);
    CHECK(trace().requests.size() == before);
    trace().before_ref = check_busy;
    trace().fault      = lost || retry ? fault_t::ref_drop : fault_t::ref_unknown;
    CHECK(os_publish(t) == OS_UNKNOWN && probes == 1 && traffic().refs == 1);
    auto  first   = trace().requests.back();
    auto  i       = info(t);
    auto  op      = parse_hex32(i.operation).value();
    auto &journal = *s.store->journal;
    auto  saved   = journal.load(op).value();
    auto  puts    = traffic().puts;
    CHECK(saved.staged.empty() == fork && first.condition && first.op == "put_ref");
    before = trace().requests.size();
    CHECK(os_reconcile(t, 0, &proof) == OS_INVALID && os_retry_exact(t, nullptr) == OS_INVALID);
    CHECK(os_reconcile(nullptr, 1, &proof) == OS_INVALID && os_reconcile(t, 1, nullptr) == OS_INVALID);
    const auto path = std::filesystem::path("journal") /
                      ("intent-" + format_hex32(journal.binding().lineage) + "-" + i.operation);
    std::filesystem::rename(path, "saved");
    CHECK(os_retry_exact(t, &proof) == OS_UNKNOWN && !proof.attempted);
    CHECK(os_reconcile(t, 1, &proof) == OS_UNKNOWN && !proof.retryable);
    CHECK(trace().requests.size() == before && info(t).state == OS_UNRESOLVED);
    std::filesystem::rename("saved", path);
    if (lost || retry) {
        CHECK(os_reconcile(t, 1, &proof) == OS_UNKNOWN && proof.retryable && !proof.attempted);
        CHECK(proof.outcome == OS_PROOF_UNKNOWN && !proof.backend_violation && probes == 2);
        CHECK(os_publish(t) == OS_BUSY && os_abort(t) == OS_BUSY && os_release(t) == OS_BUSY);
    }
    if (lost) {
        // Compete outside the observer. Both forks deliberately name the same commit.
        if (fork)
            CHECK(fork_branch(*s.store->backend, journal, s.original.head.tip_commit_id, "new").status ==
                  publish_status_t::published);
        else {
            auto other = session_t::open_branch_write(*s.store->backend, journal, "main", {}).value();
            CHECK(other->set_eoa(other->eof()) && other->publish().status == publish_status_t::published);
        }
    }
    if (retry) {
        CHECK(os_retry_exact(t, &proof) == OS_OK && proof.attempted && probes == 4);
        auto &second = trace().requests.back();
        CHECK(second.op == "put_ref" && second.key == first.key && second.bytes == first.bytes);
        CHECK(second.condition && first.condition->index() == second.condition->index());
        if (fork)
            CHECK(std::holds_alternative<if_none_match_star_t>(*second.condition));
        else
            CHECK(std::get<if_match_t>(*second.condition).expected_token == s.original.version_token);
    }
    else {
        CHECK(os_retry_exact(t, &proof) == OS_UNKNOWN && !proof.attempted);
        CHECK(os_reconcile(t, 2, &proof) == (lost ? OS_LOST : OS_OK) && !proof.attempted);
    }
    trace().before_ref = nullptr;
    CHECK(proof.outcome == (lost ? OS_PROOF_LOST : OS_PROOF_OK));
    CHECK(!proof.backend_violation && !proof.retryable);
    auto after = info(t);
    CHECK(after.state == (lost ? OS_DEFEATED : OS_PUBLISHED));
    CHECK(after.serial == i.serial && string_view(after.pin) == i.pin && string_view(after.code) == i.code);
    CHECK(string_view(after.operation) == i.operation && string_view(after.attempted) == i.attempted);
    CHECK(string_view(after.reason) == i.reason && traffic().puts == puts &&
          traffic().refs == (retry ? 2u : 1u));
    CHECK((read_ref(*s.store->backend, first.key).value().head == saved.request.head()) == !lost);
    before = trace().requests.size();
    CHECK(os_retry_exact(t, &proof) == OS_REFUSED && os_reconcile(t, 1, &proof) == OS_REFUSED);
    CHECK(trace().requests.size() == before);
    if (borrow >= 0)
        CHECK(os_free(&t) == OS_BUSY && H5Pclose(borrow) >= 0);
    CHECK(os_free(&t) == OS_OK && !t);
    auto retained = journal.load(op).value();
    CHECK(retained.staged == saved.staged && std::ranges::equal(retained.request.body(), first.bytes));
}

void
attempt(const fixture_t &s, string_view test, const char *self)
{
    bool  fork   = test.starts_with("n7_fork");
    hid_t borrow = H5I_INVALID_HID;
    auto  t      = eligible(s, fork, test == "n7_ref_unknown" ? &borrow : nullptr);
    CHECK(os_detach(t) != OS_OK);
    bool success = test == "n7_publish";
    bool throws  = test.ends_with("throw");
    if (!success)
        trace().fault = throws ? fault_t::ref_throw : fault_t::ref_unknown;
    CHECK(os_publish(t) == (success ? OS_OK : OS_UNKNOWN));
    CHECK(trace().fault == fault_t::none && traffic().refs == 1);
    auto        i = info(t);
    const auto &r = trace().requests.back();
    CHECK(r.op == "put_ref" && r.serial == i.serial && r.condition && r.threw == throws);
    auto sent = decode_ref(r.bytes);
    auto op   = parse_hex32(i.operation);
    CHECK(sent && op && !is_all_zero(*op) && format_hex64(sent->tip_commit_id) == i.attempted);
    if (fork) {
        CHECK(r.key == "new" && std::holds_alternative<if_none_match_star_t>(*r.condition));
        CHECK(sent->tip_commit_id == s.original.head.tip_commit_id && traffic().puts == traffic_t{}.puts);
    }
    else {
        CHECK(r.key == "main" &&
              std::get<if_match_t>(*r.condition).expected_token == s.original.version_token);
        CHECK(sent->tip_commit_id != s.original.head.tip_commit_id &&
              sent->incarnation == s.original.head.incarnation);
    }
    auto requests = trace().requests.size();
    if (success) {
        auto ref = s.current();
        CHECK(i.state == OS_PUBLISHED && r.outcome == cas_outcome_t::ok && ref.head == *sent);
        CHECK(ref.version_token == r.version && r.version != s.original.version_token);
        CHECK(traffic().puts[2].count == 1);
        bool child = false;
        for (const auto &put : trace().requests)
            if (put.op == "put_immutable" && put.kind == kind_t::commit && put.key == i.attempted) {
                auto commit = decode_commit(put.bytes);
                child = commit && commit->op_id == *op && commit->parent_id == s.original.head.tip_commit_id;
            }
        CHECK(child && os_publish(t) == OS_REFUSED && os_free(&t) == OS_OK && !t);
        CHECK(trace().requests.size() == requests && s.current().version_token == ref.version_token);
        return;
    }
    CHECK(i.state == OS_UNRESOLVED && (throws ? !r.outcome : r.outcome == cas_outcome_t::unknown));
    auto store = s.store;
    CHECK(os_decide(t, 0) == OS_INVALID && os_decide(t, 1) == OS_INVALID);
    CHECK(os_publish(t) == OS_BUSY && os_release(t) == OS_BUSY && os_abort(t) == OS_BUSY);
    CHECK(os_free(&t) == OS_BUSY && t && os_store_free(&store) == OS_BUSY && store == s.store);
    CHECK(info(t).state == OS_UNRESOLVED && info(t).serial == i.serial &&
          string_view(info(t).attempted) == i.attempted && string_view(info(t).operation) == i.operation);
    CHECK(trace().enabled && trace().requests.size() == requests && traffic().refs == 1);
    if (borrow >= 0) {
        CHECK(info(t).borrows && os_detach(t) == OS_BUSY && os_free(&t) == OS_BUSY);
        CHECK(H5Pclose(borrow) >= 0 && !info(t).borrows);
    }
    auto saved = store->journal->load(*op).value();
    CHECK(saved.staged.empty() == fork && saved.request.head() == *sent);
    const auto path = std::filesystem::path("journal") /
                      ("intent-" + format_hex32(store->journal->binding().lineage) + "-" + i.operation);
    std::filesystem::rename(path, "saved");
    CHECK(os_detach(t) == OS_BUSY && os_free(&t) == OS_BUSY);
    std::filesystem::copy_file("saved", path);
    std::filesystem::resize_file(path, 1);
    CHECK(os_detach(t) == OS_BUSY && os_abort(t) == OS_BUSY && os_release(t) == OS_BUSY);
    CHECK(info(t).state == OS_UNRESOLVED && os_free(&t) == OS_BUSY);
    std::filesystem::rename("saved", path);
    CHECK(os_detach(t) == OS_OK && !t->session);
    auto          after = info(t);
    os_recovery_t proof{};
    CHECK(os_reconcile(t, 1, &proof) == OS_REFUSED && os_retry_exact(t, &proof) == OS_REFUSED);
    CHECK(after.state == OS_DETACHED && after.serial == i.serial && string_view(after.pin) == i.pin);
    CHECK(string_view(after.operation) == i.operation && string_view(after.attempted) == i.attempted);
    CHECK(string_view(after.reason) == i.reason && string_view(after.code) == i.code);
    CHECK(os_abort(t) == OS_INVALID && os_publish(t) == OS_REFUSED && os_release(t) == OS_INVALID);
    CHECK(os_free(&t) == OS_OK && !t && os_store_free(&store) == OS_OK);
    auto reopened = objstore_test::native_journal(".");
    auto retained = reopened->load(*op).value();
    CHECK(reopened->scan().complete() && retained.staged == saved.staged);
    CHECK(retained.kind == saved.kind && std::ranges::equal(retained.request.body(), r.bytes));
    CHECK(trace().requests.size() == requests && traffic().refs == 1);
    reopened.reset();
    CHECK(H5close() >= 0);
    execl(self, self, "discard", nullptr);
    _exit(127);
}
} // namespace

void
publication(const fixture_t &s, string_view test, const char *self)
{
    if (test.starts_with("n7_live_"))
        live(s, test);
    else if (test.starts_with("n5_n7_"))
        mismatch(s, test.ends_with("high"));
    else if (test.starts_with("n7_closing"))
        closing(s, test.ends_with("flush"));
    else if (test == "n7_library")
        library(s);
    else if (test.starts_with("n7_late_"))
        late_write(s, test.ends_with("throw"));
    else if (test == "n7_engine_throw")
        engine_exception(s);
    else if (test == "n7_publish" || test.starts_with("n7_ref_") || test.starts_with("n7_fork_"))
        attempt(s, test, self);
    else if (test.starts_with("n7_write") || test.starts_with("n7_flush") ||
             test.starts_with("n7_truncate") || test == "n7_range")
        sticky(s, test);
    else
        upload(s, test);
}
} // namespace gates
