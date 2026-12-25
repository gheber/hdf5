#include <algorithm>
#include <cerrno>
#include <fstream>
#include <set>

#include <sys/stat.h>

#include "journal_test_hooks.hpp"
#include "objstore/local_store.hpp"
#include "objstore/publication_recovery.hpp"
#include "store_test_process.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
namespace fs = std::filesystem;
using kind_t = immutable_kind_t;

const journal_binding_t binding{"fixture/store", {1}};
constexpr id128_t       op{2};
const loaded_ref_t      prior{{sha256_t{4}, id128_t{5}, id128_t{6}}, std::string("\"E\0tag\"", 7)};
std::string
final_name(id128_t operation = op)
{
    return "intent-" + format_hex32(binding.lineage) + '-' + format_hex32(operation);
}

auto
open_store(const fs::path &root, bool create = false)
{
    auto store = local_store_t::open({root / "lineage", root / "external", create});
    CHECK(store);
    return std::move(*store);
}

auto
open_journal(const fs::path &root)
{
    auto journal = local_journal_t::open(root / "journal", binding);
    CHECK(journal);
    return std::move(*journal);
}

fs::path
setup(const scratch_dir_t &scratch)
{
    auto root = scratch.lineage_root().parent_path();
    CHECK(::mkdir((root / "journal").c_str(), 0700) == 0);
    return root;
}

struct staged_t {
    frozen_ref_request_t request;
    staged_ledger_t      ledger;
};

staged_t
stage(const fs::path &root)
{
    auto                         store = open_store(root, true);
    staged_ledger_t              ledger;
    const std::vector<std::byte> page(4096, std::byte{0x5a});
    auto                         pack = write_pack(*store, 12, page);
    CHECK(pack && pack->receipt.created);
    CHECK(ledger.record(*store, kind_t::pack, pack->id, k_pack_header_bytes + 4096 + 4, pack->receipt));
    pack = write_pack(*store, 12, page);
    CHECK(pack && !pack->receipt.created);
    CHECK(ledger.record(*store, kind_t::pack, pack->id, k_pack_header_bytes + 4096 + 4, pack->receipt));

    node_t node;
    node.slots[0] = {slot_kind_t::page, pack->id, k_pack_header_bytes};
    auto leaf     = write_node(*store, node);
    CHECK(leaf && leaf->encoded_size == 112);
    CHECK(ledger.record(*store, kind_t::node, leaf->id, leaf->encoded_size, leaf->receipt));
    // Share the pack page across a dense sibling and the one-entry bitmap leaf.
    node.slots.fill(node.slots[0]);
    auto dense = write_node(*store, node);
    CHECK(dense && dense->encoded_size == k_node_total_bytes_m1);
    CHECK(ledger.record(*store, kind_t::node, dense->id, dense->encoded_size, dense->receipt));
    node_t parent;
    parent.level    = 1;
    parent.slots[0] = {slot_kind_t::child, leaf->id, 0};
    parent.slots[1] = {slot_kind_t::child, dense->id, 0};
    auto top        = write_node(*store, parent);
    CHECK(top && top->encoded_size == 160);
    CHECK(ledger.record(*store, kind_t::node, top->id, top->encoded_size, top->receipt));
    commit_t commit;
    commit.branch       = "main";
    commit.op_id        = op;
    commit.parent_id    = prior.head.tip_commit_id;
    commit.eof          = 512 * 4096;
    commit.root_node_id = top->id;
    commit.height       = 2;
    auto written        = write_commit(*store, commit);
    auto encoded        = encode_commit(commit);
    CHECK(written && encoded &&
          ledger.record(*store, kind_t::commit, written->id, encoded->size(), written->receipt));
    auto request = prepare_advance_ref(commit.branch, prior, written->id);
    CHECK(request);
    return {*request, std::move(ledger)};
}

void
check_graph(object_store_t &store, const journal_intent_t &intent)
{
    std::set<std::pair<kind_t, sha256_t>> expected, actual;
    auto                                  walk = [&](auto &&self, const sha256_t &id) -> void {
        if (!expected.emplace(kind_t::node, id).second)
            return;
        auto node = read_node(store, format_hex64(id));
        CHECK(node);
        for (const auto &slot : node->slots) {
            if (slot.kind == slot_kind_t::child)
                self(self, slot.object_id);
            else if (slot.kind == slot_kind_t::page) {
                expected.emplace(kind_t::pack, slot.object_id);
                CHECK(read_pack(store, format_hex64(slot.object_id)));
            }
        }
    };
    const auto tip = intent.request.head().tip_commit_id;
    expected.emplace(kind_t::commit, tip);
    auto commit = read_commit(store, format_hex64(tip));
    CHECK(commit && commit->op_id == intent.op && commit->branch == intent.request.branch() &&
          commit->parent_id == prior.head.tip_commit_id);
    walk(walk, commit->root_node_id);
    std::set<std::uint64_t> node_sizes;
    for (const auto &object : intent.staged) {
        if (object.kind == kind_t::node)
            node_sizes.insert(object.size);
        CHECK(actual.emplace(object.kind, object.id).second);
        auto meta = store.stat_immutable(object.kind, format_hex64(object.id));
        CHECK(meta && meta->size == object.size && meta->version == object.version);
    }
    CHECK(expected.size() == 5 && expected == actual);
    CHECK((node_sizes == std::set<std::uint64_t>{112, 160, k_node_total_bytes_m1}));
}

void
recover(const fs::path &root, std::string_view expected_head)
{
    auto journal = open_journal(root);
    auto scan    = journal->scan();
    CHECK(scan.complete() && scan.intents.size() == 2);
    auto store = open_store(root);
    for (const auto &intent : scan.intents) {
        if (intent.kind == publication_kind_t::advance) {
            CHECK(intent.op == op && intent.request.branch() == "main");
            auto expected = parse_hex32(expected_head);
            CHECK(expected && intent.request.head().generation == *expected);
            CHECK(intent.request.prior() && intent.request.prior()->head == prior.head);
            CHECK(intent.request.prior()->version_token == prior.version_token);
            CHECK(std::get<if_match_t>(intent.request.condition()).expected_token == prior.version_token);
            CHECK(journal->load(op).value().staged == intent.staged);
            check_graph(*store, intent);
        }
        else {
            CHECK(intent.op == id128_t{3} && intent.kind == publication_kind_t::fork);
            CHECK(intent.request.branch() == "fork" && !intent.request.prior() && intent.staged.empty());
            CHECK(std::holds_alternative<if_none_match_star_t>(intent.request.condition()));
        }
    }
    for (const auto branch : {"main", "fork"}) {
        auto ref = store->get_ref(branch);
        CHECK(!ref && ref.error().code == errc_t::not_found);
    }
}

void
restart(const char *self)
{
    scratch_dir_t scratch("journal_restart");
    const auto    root    = setup(scratch);
    const auto    staged  = stage(root);
    const auto   &request = staged.request;
    CHECK(!frozen_ref_request_t::restore("main", request.body(), if_match_t{"different"}, prior));
    CHECK(!frozen_ref_request_t::restore("main", request.body(), if_none_match_star_t{}, prior));
    CHECK(!frozen_ref_request_t::restore("main", request.body().first(79), request.condition(), prior));
    auto fork = prepare_create_ref("fork", request.head().tip_commit_id);
    CHECK(fork);
    children_t children;
    children.start([&] {
        auto       journal       = open_journal(root);
        const auto previous_mask = ::umask(0400);
        auto       persisted     = journal->persist(op, publication_kind_t::advance, request, staged.ledger);
        ::umask(previous_mask);
        CHECK(persisted);
        struct stat st {};
        CHECK(::stat((root / "journal" / final_name()).c_str(), &st) == 0);
        CHECK((st.st_mode & 07777) == 0600);
        auto second = local_journal_t::open(root / "journal", binding);
        CHECK(!second && second.error().code == errc_t::io_error);
        children_t competitor;
        competitor.start([&] { CHECK(!local_journal_t::open(root / "journal", binding)); });
        competitor.wait_last();
        auto collision = journal->persist(op, publication_kind_t::fork, *fork, {});
        CHECK(!collision && collision.error().code == errc_t::conflict);
        CHECK(journal->persist({3}, publication_kind_t::fork, *fork, {}));
        ::_exit(0);
    });
    children.wait_last();
    children.start([&] {
        ::execl(self, self, "recover", root.c_str(), format_hex32(request.head().generation).c_str(),
                static_cast<char *>(nullptr));
        ::_exit(127);
    });
    children.wait_last();
    auto journal = open_journal(root);
    auto scan    = journal->scan();
    CHECK(scan.complete() && scan.intents.size() == 2);
    for (const auto &intent : scan.intents) {
        const auto &original = intent.op == op ? request : *fork;
        CHECK(std::ranges::equal(intent.request.body(), original.body()));
    }
    CHECK(journal->scan().intents.size() == 2); // The second scan starts from the beginning.
    auto       store     = open_store(root);
    const auto submitted = submit_ref(*store, *fork);
    auto       raw       = store->get_ref("fork");
    CHECK(submitted.outcome == cas_outcome_t::ok && raw && std::ranges::equal(raw->body, fork->body()));
}

std::vector<char>
read_file(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    CHECK(in);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void
write_file(const fs::path &file, std::span<const char> bytes)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), bytes.size());
    out.close();
    CHECK(out && ::chmod(file.c_str(), 0600) == 0);
}

void
resign(std::vector<char> &bytes)
{
    auto payload = std::span(bytes).first(bytes.size() - sha256_t{}.size());
    auto digest  = sha256(std::as_bytes(payload));
    CHECK(digest);
    std::ranges::copy(*digest, payload.end());
}

void
corruption()
{
    scratch_dir_t scratch("journal_corruption");
    const auto    root    = setup(scratch);
    const auto    dir     = root / "journal";
    const auto    file    = dir / final_name();
    auto          request = prepare_create_ref("main", {9});
    CHECK(request);
    {
        auto journal = open_journal(root);
        CHECK(journal->persist(op, publication_kind_t::fork, *request, {}));
        CHECK(journal->persist({3}, publication_kind_t::fork, *request, {}));
    }
    for (const auto &wrong :
         {journal_binding_t{"different", binding.lineage}, journal_binding_t{binding.store_namespace, {2}}}) {
        auto journal = local_journal_t::open(dir, wrong);
        CHECK(journal);
        auto scan = (*journal)->scan();
        CHECK(!scan.complete() && scan.intents.empty() && scan.issues.size() == 2);
    }
    auto journal  = open_journal(root);
    auto original = read_file(file);
    auto reject   = [&](std::vector<char> damaged) {
        write_file(file, damaged);
        auto scan = journal->scan();
        CHECK(!scan.complete() && scan.issues.size() == 1 && scan.issues.front().name == final_name());
        CHECK(scan.intents.size() == 1 && scan.intents.front().op == id128_t{3});
        CHECK(!journal->load(op));
        CHECK(read_file(file) == damaged);
    };
    auto bytes = original;
    bytes[0] ^= 1;
    reject(bytes); // Checksum independent of decoding.
    bytes = original;
    bytes.pop_back();
    reject(bytes);
    bytes    = original;
    bytes[8] = 2;
    resign(bytes);
    reject(bytes); // Checksum-valid unknown version.
    bytes     = original;
    bytes[15] = static_cast<char>(0xff);
    resign(bytes);
    reject(bytes); // Oversized length field, not a checksum error.
    bytes                       = original;
    const auto condition_offset = bytes.size() - sha256_t{}.size() - 4 - 1;
    bytes[condition_offset]     = 2;
    resign(bytes);
    reject(bytes);
    bytes = original;
    bytes[condition_offset - 1] ^= 1;
    resign(bytes);
    reject(bytes); // Invalid inner head with a correct outer checksum.
    bytes = original;
    bytes.insert(bytes.end() - sha256_t{}.size(), 'x');
    resign(bytes);
    reject(bytes);
    fs::resize_file(file, 4 * 1024 * 1024 + 1);
    CHECK(!journal->scan().complete());
    write_file(file, original);
    fs::rename(file, dir / "intent-bad-name");
    CHECK(!journal->scan().complete());
    fs::rename(dir / "intent-bad-name", file);
    // A valid outer checksum must not admit a length between two possible bitmap sizes.
    CHECK(fs::remove(file));
    const auto staged = stage(root);
    CHECK(journal->persist(op, publication_kind_t::advance, staged.request, staged.ledger));
    const auto intent = journal->load(op).value();
    const auto leaf   = std::ranges::find_if(
        intent.staged, [](const auto &object) { return object.kind == kind_t::node && object.size == 112; });
    CHECK(leaf != intent.staged.end());
    original         = read_file(file);
    bytes            = original;
    const auto id    = std::as_bytes(std::span(leaf->id));
    const auto match = std::ranges::search(std::as_bytes(std::span(bytes)), id);
    CHECK(!match.empty());
    const auto size_offset = match.end() - std::as_bytes(std::span(bytes)).begin();
    CHECK(bytes.at(size_offset) == 112); // Little-endian size immediately follows the object ID.
    bytes[size_offset] = 113;
    resign(bytes);
    reject(bytes);
    write_file(file, original);
    fs::create_symlink(file.filename(), dir / final_name({5}));
    CHECK(!journal->scan().complete());
    CHECK(fs::is_symlink(dir / final_name({5})));
}

void
receipts()
{
    scratch_dir_t                scratch("journal_receipts");
    const auto                   root    = setup(scratch);
    auto                         store   = open_store(root, true);
    auto                         journal = open_journal(root);
    const std::vector<std::byte> page(32, std::byte{3});
    auto                         pack = write_pack(*store, 5, page);
    CHECK(pack);
    auto request = prepare_create_ref("main", {5});
    CHECK(request);
    CHECK(!journal->persist(op, publication_kind_t::genesis, *request, {})); // No commit receipt.
    CHECK(!journal->persist(op, publication_kind_t::advance, *request, {})); // Wrong condition.
    const auto size    = k_pack_header_bytes + 32 + 4;
    auto       rejects = [&](const put_receipt_t &bad) {
        staged_ledger_t ledger;
        auto            result = ledger.record(*store, kind_t::pack, pack->id, size, bad);
        CHECK(!result && result.error().code == errc_t::corrupt);
        CHECK(!ledger.record(*store, kind_t::pack, pack->id, size, pack->receipt));
        CHECK(!journal->persist(op, publication_kind_t::fork, *request, ledger));
    };
    auto bad = pack->receipt;
    bad.size++;
    rejects(bad);
    bad = pack->receipt;
    bad.sha256[0] ^= 1;
    rejects(bad);
    bad        = pack->receipt;
    bad.key[0] = 'X';
    rejects(bad);
    bad         = pack->receipt;
    bad.version = "wrong-version";
    rejects(bad);
    bad                = pack->receipt;
    bad.created        = false;
    const auto path    = root / "lineage" / bad.key;
    auto       damaged = read_file(path);
    damaged.back() ^= 1;
    write_file(path, damaged);
    rejects(bad); // Size matches; verify the content of a reuse.
    CHECK(journal->scan().complete() && journal->scan().intents.empty());
}

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
using journal_test::step;
std::optional<step> fault_at;
unsigned            writes;
bool                sync_fault;
bool                stop;

int
fault(step at) noexcept
{
    if (at == step::write && ++writes == 1)
        return 0; // Leave a partial file before failing (or dying on) the next write.
    if (at == fault_at) {
        if (stop) {
            ::kill(::getpid(), SIGKILL);
            ::_exit(127);
        }
        return at == step::install ? ENOSPC : EIO;
    }
    return sync_fault && at == step::directory_sync ? EIO : 0;
}

void
retirement_failure(step point, bool crash)
{
    scratch_dir_t     scratch("journal_retire");
    auto              root    = setup(scratch);
    auto              request = prepare_create_ref("fork", stage(root).request.head().tip_commit_id);
    constexpr id128_t fork_op{3};
    CHECK(request && open_journal(root)->persist(fork_op, publication_kind_t::fork, *request, {}));
    CHECK(submit_ref(*open_store(root), *request).outcome == cas_outcome_t::ok);
    const auto child = ::fork();
    CHECK(child >= 0);
    if (!child) {
        auto journal        = open_journal(root);
        auto store          = open_store(root);
        stop                = crash;
        fault_at            = point;
        journal_test::fault = fault;
        auto result         = retire(*store, binding, *journal, fork_op, 0);
        CHECK(result.proof.outcome == recovery_outcome_t::ok && result.cleanup == cleanup_t::failed);
        CHECK(!journal->scan().complete());
        CHECK(retire(*store, binding, *journal, fork_op, 0).cleanup == cleanup_t::refused);
        ::_exit(0);
    }
    int status;
    CHECK(::waitpid(child, &status, 0) == child);
    CHECK(crash ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL
                : WIFEXITED(status) && WEXITSTATUS(status) == 0);
    auto journal = open_journal(root);
    auto scan    = journal->scan();
    CHECK(scan.complete() && scan.intents.size() == (point == step::retire_unlink ? 1u : 0u));
    if (!scan.intents.empty()) {
        auto result = retire(*open_store(root), binding, *journal, fork_op, 0);
        CHECK(result.proof.outcome == recovery_outcome_t::ok && result.cleanup == cleanup_t::retired);
    }
    CHECK(!fs::exists(root / "journal" / final_name(fork_op)));
}

void
failures()
{
    for (auto point : {step::retire_unlink, step::retire_sync})
        retirement_failure(point, false);
    for (auto at : {step::write, step::file_sync, step::close, step::install, step::install_after_rename,
                    step::directory_sync, step::rollback_unlink, step::rollback_sync}) {
        scratch_dir_t scratch("journal_failure");
        auto          root    = setup(scratch);
        auto          journal = open_journal(root);
        auto          request = prepare_create_ref("main", {8});
        CHECK(request);
        CHECK(journal->persist({7}, publication_kind_t::fork, *request, {}));
        fault_at                  = at;
        writes                    = 0;
        sync_fault                = at == step::rollback_unlink || at == step::rollback_sync;
        const bool uncertain      = sync_fault || at == step::install_after_rename;
        journal_test::write_limit = 11;
        journal_test::fault       = fault;
        auto result               = journal->persist(op, publication_kind_t::fork, *request, {});
        journal_test::fault       = nullptr;
        journal_test::write_limit = 0;
        CHECK(!result && result.error().code == (uncertain ? errc_t::uncertain : errc_t::io_error));
        auto scan = journal->scan();
        CHECK(scan.complete() == !uncertain);
        const bool installed = at == step::install_after_rename || at == step::rollback_unlink;
        const auto surviving = installed ? 2u : 1u;
        CHECK(scan.intents.size() == surviving);
        CHECK(fs::exists(root / "journal" / final_name()) == installed);
        CHECK(fs::exists(root / "journal" / final_name({7})));
        if (uncertain) {
            CHECK(scan.issues.size() == 1 && scan.issues.front().error.code == errc_t::uncertain);
            CHECK(!journal->load({7}));
            auto blocked = journal->persist({4}, publication_kind_t::fork, *request, {});
            CHECK(!blocked && blocked.error().code == errc_t::uncertain);
        }
        journal.reset();
        journal = open_journal(root);
        for (auto point : {step::load_file_sync, step::load_dir_sync}) {
            fault_at            = point;
            journal_test::fault = fault;
            auto failed         = journal->load({7});
            journal_test::fault = nullptr;
            CHECK(!failed && failed.error().code == errc_t::io_error);
            CHECK(journal->load({7}));
        }
        auto missing = journal->load({9});
        CHECK(!missing && missing.error().code == errc_t::not_found);
        fault_at            = step::scan_sync;
        journal_test::fault = fault;
        scan                = journal->scan();
        journal_test::fault = nullptr;
        CHECK(!scan.complete() && scan.issues.size() == 1 && scan.issues.front().name.empty());
        CHECK(scan.intents.size() == surviving);
        scan = journal->scan();
        CHECK(scan.complete() && scan.intents.size() == surviving);
        if (installed) {
            const auto recovered = std::ranges::find(scan.intents, op, &journal_intent_t::op);
            CHECK(recovered != scan.intents.end() &&
                  std::ranges::equal(recovered->request.body(), request->body()));
        }
    }
}

void
crash()
{
    for (auto point : {step::retire_unlink, step::retire_sync})
        retirement_failure(point, true);
    for (auto at : {step::write, step::file_sync, step::close, step::install, step::directory_sync,
                    step::rollback_unlink, step::rollback_sync, step::durable}) {
        scratch_dir_t scratch("journal_crash");
        auto          root    = setup(scratch);
        auto          request = prepare_create_ref("main", {8});
        CHECK(request);
        const auto child = ::fork();
        CHECK(child >= 0);
        if (!child) {
            auto journal              = open_journal(root);
            fault_at                  = at;
            stop                      = true;
            sync_fault                = at == step::rollback_unlink || at == step::rollback_sync;
            journal_test::write_limit = 11;
            journal_test::fault       = fault;
            (void)journal->persist(op, publication_kind_t::fork, *request, {});
            ::_exit(1);
        }
        int status;
        CHECK(::waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        auto scan = open_journal(root)->scan();
        CHECK(scan.complete());
        const bool installed =
            at == step::directory_sync || at == step::rollback_unlink || at == step::durable;
        CHECK(scan.intents.size() == static_cast<unsigned>(installed));
        if (installed)
            CHECK(std::ranges::equal(scan.intents.front().request.body(), request->body()));
        if (at == step::write) {
            auto entry = *fs::directory_iterator(root / "journal");
            CHECK(entry.path().filename().string().starts_with(".intent-tmp-") && entry.file_size() == 11);
        }
    }
}
#endif
} // namespace

int
main(int argc, char **argv)
{
    return run_test_main([&] {
        if (argc == 4 && std::string_view(argv[1]) == "recover")
            return recover(argv[2], argv[3]);
        CHECK(argc == 2);
        const std::string_view test = argv[1];
        if (test == "restart")
            return restart(argv[0]);
        if (test == "corruption")
            return corruption();
        if (test == "receipts")
            return receipts();
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        if (test == "failures")
            return failures();
        if (test == "crash")
            return crash();
#endif
        CHECK(false);
    });
}
