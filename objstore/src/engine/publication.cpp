#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef OBJSTORE_WITH_S3
#include "objstore/s3_store.hpp"
#endif
#include "session_impl.hpp"

namespace objstore {
namespace {

publish_result_t
refused(engine_error_t error)
{
    return {publish_status_t::refused, {}, {}, std::move(error)};
}

// M1 owns the conditional operation and supplies the exact head it sent. In particular,
// neither a lost nor an uncertain attempt is followed by a second write or a ref read.
publish_result_t
ref_result(write_ref_result_t result)
{
    const auto &head = result.attempted_head;
    switch (result.outcome) {
        case cas_outcome_t::ok:
            return {publish_status_t::published, head.tip_commit_id, head, {}};
        case cas_outcome_t::lost:
            return {publish_status_t::lost,
                    head.tip_commit_id,
                    head,
                    {errc_t::precondition_failed, reason_t::cas_lost, std::move(result.message)}};
        case cas_outcome_t::unknown:
            return {publish_status_t::unknown,
                    head.tip_commit_id,
                    head,
                    {errc_t::uncertain, reason_t::cas_unknown, std::move(result.message)}};
        case cas_outcome_t::failed_pre_cas:
            return refused({result.err, reason_t::ref_pre_cas, std::move(result.message)});
    }
    std::unreachable();
}

using preparation_t = eresult_t<prepared_publication_t>;

preparation_t
freeze(id128_t op, publication_kind_t kind, result_t<frozen_ref_request_t> request, staged_ledger_t &&ledger)
{
    if (!request)
        return std::unexpected(
            engine_error_t{request.error().code, reason_t::ref_pre_cas, std::move(request.error().message)});
    return prepared_publication_t{op, kind, *request, std::move(ledger)};
}

eresult_t<sha256_t>
store_commit(object_store_t &store, commit_t &commit, staged_ledger_t &ledger)
{
    auto op = mint_id128();
    if (!op)
        return std::unexpected(store_error(std::move(op.error())));
    commit.op_id = *op;
    return staged_writer_t::commit(store, ledger, commit);
}

preparation_t
prepare_genesis(object_store_t &store, const genesis_spec_t &spec)
{
    if (!page_geometry_t::make(spec.page_log2))
        return std::unexpected(argument_error(reason_t::bad_config));
    if (auto valid = validate_branch_name(spec.branch); !valid)
        return std::unexpected(store_error(std::move(valid.error())));
    commit_t commit;
    commit.page_log2  = spec.page_log2;
    commit.branch     = spec.branch;
    commit.provenance = spec.provenance;
    if (spec.base) {
        // An empty version is the caller's guarantee that this key stays immutable.
        const auto &base = *spec.base;
        auto        meta = store.stat_external({base.key, base.version});
        if (!meta)
            return std::unexpected(store_error(std::move(meta.error())));
        if (!base.version.empty() && meta->version != base.version)
            return std::unexpected(engine_error_t{errc_t::corrupt, reason_t::none, "base version mismatch"});
        if (meta->size != base.size) {
            const auto code = meta->size < base.size ? errc_t::short_object : errc_t::corrupt;
            return std::unexpected(engine_error_t{code, reason_t::none, "base size mismatch"});
        }
        commit.base       = base;
        commit.eof        = base.size;
        commit.base_limit = base.size;
    }
    staged_ledger_t ledger;
    auto            id = store_commit(store, commit, ledger);
    if (!id)
        return std::unexpected(std::move(id.error()));
    return freeze(commit.op_id, publication_kind_t::genesis, prepare_create_ref(commit.branch, *id),
                  std::move(ledger));
}

preparation_t
prepare_fork(object_store_t &store, const sha256_t &commit, std::string_view new_branch)
{
    auto source = read_commit(store, format_hex64(commit));
    if (!source)
        return std::unexpected(store_error(std::move(source.error())));
    auto op = mint_id128();
    while (op && *op == source->op_id)
        op = mint_id128();
    if (!op)
        return std::unexpected(store_error(std::move(op.error())));
    return freeze(*op, publication_kind_t::fork, prepare_create_ref(new_branch, commit), {});
}

preparation_t
prepare_advance(session_impl_t &s)
{
    if (s.sticky)
        return std::unexpected(engine_error_t{s.sticky->code, reason_t::sticky_error, s.sticky->message});
    if (s.eoa != s.eof)
        return std::unexpected(argument_error(reason_t::eoa_ne_eof));
    if (auto staged = s.stage_packs(); !staged)
        return std::unexpected(std::move(staged.error()));

    const bool                scoped = is_scoped(s.config.map_policy);
    std::vector<radix_edit_t> edits;
    if (s.staged.size() > edits.max_size())
        return std::unexpected(argument_error(reason_t::overflow));
    edits.reserve(s.staged.size());
    // A refused session remains inspectable; do not leave stale headers behind.
    if (!s.suspect_packs.empty())
        s.headers.by_pack_id.clear();
    // Only the final overlay determines which physical slices still need verification.
    std::set<std::pair<sha256_t, std::uint64_t>> checked;
    session_impl_t::bytes_t                      scratch;
    for (const auto &[page, slot] : s.staged) {
        if (s.suspect_packs.contains(slot.object_id) &&
            checked.emplace(slot.object_id, slot.byte_offset).second) {
            scratch.resize(s.geometry.size());
            auto read =
                read_pack_page(s.store, format_hex64(slot.object_id), slot.byte_offset, s.geometry.size(),
                               scratch, &s.headers, 1, scoped ? slot.pack.get() : nullptr);
            if (!read)
                return std::unexpected(store_error(std::move(read.error())));
        }
        edits.push_back({page, slot, slot.pack.get()});
    }
    const scoped_rebuild_t bounds{s.geometry.ceil_page(s.snapshot.eof), s.geometry.ceil_page(s.eof),
                                  s.scoped_claims};
    auto root = s.radix.rebuild(s.root(), s.mask_from, edits, &s.ledger, s.config.map_policy,
                                scoped ? &bounds : nullptr);
    if (!root)
        return std::unexpected(std::move(root.error()));

    commit_t commit;
    // Version 3 has no empty tree. A conventional empty map can be reopened with either policy.
    commit.dense_root = root->dense_root;
    commit.scoped     = scoped && root->height;
    commit.parent_id  = s.pin;
    commit.branch     = s.branch;
    commit.page_log2  = s.geometry.log2();
    commit.base       = s.snapshot.base;
    if (s.snapshot.onion_v1) {
        commit.onion_v1            = s.snapshot.onion_v1;
        commit.external_pack_count = 1;
        commit.provenance          = s.snapshot.provenance;
    }
    commit.base_limit   = s.base_limit;
    commit.eof          = s.eof;
    commit.root_node_id = root->root_node_id;
    commit.height       = root->height;
    auto id             = store_commit(s.store, commit, s.ledger);
    if (!id)
        return std::unexpected(std::move(id.error()));
    return freeze(commit.op_id, publication_kind_t::advance, prepare_advance_ref(s.branch, *s.prior, *id),
                  std::move(s.ledger));
}

// Sole engine send boundary. The exact prepared request is made durable in the caller's locked
// journal first; only then is it sent, once. There is no path around the journal. After persist
// succeeds nothing may be reported as cancelled: recovery can replay the record.
publish_result_t
submit(object_store_t &store, local_journal_t &journal, const prepared_publication_t &publication)
{
    const auto &head = publication.request.head();
    const auto &op   = publication.op;
    auto        stop = [&](publish_status_t status, errc_t code, reason_t reason, std::string message) {
        const bool keep_target = status != publish_status_t::refused;
        return publish_result_t{status,
                                keep_target ? head.tip_commit_id : sha256_t{},
                                keep_target ? head : ref_head_t{},
                                {code, reason, std::move(message)},
                                op};
    };
    const auto caps = store.capabilities();
    if (!caps.writable_refs || !caps.non_reusable_tokens)
        return stop(publish_status_t::refused, errc_t::unsupported, reason_t::ref_pre_cas,
                    "unsafe conditional ref semantics");
    // A fenced journal refuses before touching the directory, so this intent cannot exist.
    if (journal.fenced())
        return stop(publish_status_t::refused, errc_t::uncertain, reason_t::journal_failed,
                    "journal fenced by an earlier uncertain directory update");
    sha256_t       digest;
    result_t<void> persisted;
    try {
        persisted = journal.persist(op, publication.kind, publication.request, publication.ledger, &digest);
    }
    catch (...) {
        // The record may exist. Nothing was sent, but this is not an abort.
        return stop(publish_status_t::journal_uncertain, errc_t::uncertain, reason_t::journal_uncertain, {});
    }
    if (!persisted) {
        auto &error = persisted.error();
        // The journal proves absence for every failure except an uncertain one.
        if (error.code == errc_t::uncertain)
            return stop(publish_status_t::journal_uncertain, error.code, reason_t::journal_uncertain,
                        std::move(error.message));
        return stop(publish_status_t::refused, error.code, reason_t::journal_failed,
                    std::move(error.message));
    }
    try {
        auto result = ref_result(submit_ref(store, publication.request));
        result.op   = op;
        // A refusal before the conditional write still leaves a replayable record behind.
        if (result.status == publish_status_t::refused) {
            result.status    = publish_status_t::unknown;
            result.commit_id = head.tip_commit_id;
            result.head      = head;
        }
        if (result.status == publish_status_t::unknown)
            result.intent_digest = digest;
        return result;
    }
    catch (...) {
        auto result          = stop(publish_status_t::unknown, errc_t::uncertain, reason_t::exception, {});
        result.intent_digest = digest;
        return result;
    }
}

} // namespace

eresult_t<sha256_t>
staged_writer_t::commit(object_store_t &store, staged_ledger_t &ledger, const commit_t &value)
{
    auto written = write_commit(store, value);
    // M1 rejects malformed commit fields before issuing an immutable put.
    if (!written && written.error().code == errc_t::invalid_argument)
        return std::unexpected(store_error(std::move(written.error())));
    return finish(store, &ledger, immutable_kind_t::commit, std::move(written));
}

publish_result_t
create_genesis(object_store_t &store, local_journal_t &journal, const genesis_spec_t &spec)
{
    if (!store.capabilities().writable_refs)
        return refused({errc_t::unsupported, reason_t::ref_pre_cas, "read-only store"});
    auto prepared = prepare_genesis(store, spec);
    return prepared ? submit(store, journal, *prepared) : refused(std::move(prepared.error()));
}

publish_result_t
fork_branch(object_store_t &store, local_journal_t &journal, const sha256_t &commit,
            std::string_view new_branch)
{
    if (!store.capabilities().writable_refs)
        return refused({errc_t::unsupported, reason_t::ref_pre_cas, "read-only store"});
    auto prepared = prepare_fork(store, commit, new_branch);
    return prepared ? submit(store, journal, *prepared) : refused(std::move(prepared.error()));
}

publish_result_t
session_t::publish()
{
    auto &s = *impl_;
    OBJSTORE_HT_CALL(s, "publish", OBJSTORE_HT_NONE, OBJSTORE_HT_NONE);
    if (auto allowed = s.writable(); !allowed)
        return refused(std::move(allowed.error()));
    if (!s.journal)
        return refused(argument_error(reason_t::read_only));
    // Upload callbacks must not abort or change EOA. Recovery stays disabled until submit
    // returns an intent digest. Preparation alone cannot leave a durable intent.
    s.state       = session_state_t::unknown;
    auto prepared = [&] {
        try {
            return prepare_advance(s);
        }
        catch (...) {
            s.state = session_state_t::refused;
            throw;
        }
    }();
    if (!prepared) {
        s.state = session_state_t::refused;
        return refused(std::move(prepared.error()));
    }
    auto result = submit(s.store, *s.journal, *prepared);
    switch (result.status) {
        case publish_status_t::published:
            s.state = session_state_t::published;
            break;
        case publish_status_t::lost:
            s.state = session_state_t::lost;
            break;
        case publish_status_t::journal_uncertain:
            break;
        case publish_status_t::unknown:
            // State alone also covers the in-flight sender. Arm detach only on return.
            s.pending_op    = result.op;
            s.intent_digest = result.intent_digest;
            break;
        case publish_status_t::refused:
            s.state = session_state_t::refused;
            break;
    }
    return result;
}

eresult_t<void>
export_commit(object_store_t &store, const sha256_t &commit, const engine_config_t &config,
              const sink_t &sink)
{
    if (!sink)
        return std::unexpected(
            engine_error_t{errc_t::invalid_argument, reason_t::none, "missing export sink"});
    // A shared hit could hide same-size node corruption from the export.
    auto export_config              = config;
    export_config.shared_node_cache = nullptr;
    auto opened                     = session_t::open_commit(store, commit, export_config);
    if (!opened)
        return std::unexpected(std::move(opened.error()));
    auto &reader = **opened;
    if (auto set = reader.set_eoa(reader.eof()); !set)
        return set;
    constexpr std::uint64_t chunk_size = 1ULL << 20;
    std::vector<std::byte>  buffer(std::min(chunk_size, reader.eof()));
    for (std::uint64_t pos = 0; pos < reader.eof();) {
        auto chunk = std::span(buffer).first(std::min(chunk_size, reader.eof() - pos));
        if (auto read = reader.read(pos, chunk); !read)
            return read;
        if (auto sent = sink(chunk); !sent)
            return std::unexpected(store_error(std::move(sent.error())));
        pos += chunk.size();
    }
    return {};
}

eresult_t<void>
export_commit_parallel(object_store_t &store, const sha256_t &commit, const engine_config_t &config,
                       std::size_t width, const positional_sink_t &sink, std::uint64_t segment_bytes)
{
    if (!sink)
        return std::unexpected(
            engine_error_t{errc_t::invalid_argument, reason_t::none, "missing export sink"});
    auto export_config              = config;
    export_config.shared_node_cache = nullptr;
    auto opened                     = session_t::open_commit(store, commit, export_config);
    if (!opened)
        return std::unexpected(std::move(opened.error()));
    auto &first = **opened;
    if (auto set = first.set_eoa(first.eof()); !set)
        return set;
    const std::uint64_t     eof = first.eof(), page = first.page_size();
    constexpr std::uint64_t chunk_size = 1ULL << 20;
    if (segment_bytes == 0)
        segment_bytes = 8ULL << 20;
    segment_bytes                = (segment_bytes + page - 1) / page * page;
    const std::uint64_t segments = (eof + segment_bytes - 1) / segment_bytes;
    bool                serial   = width <= 1 || segments <= 1;
#ifdef OBJSTORE_WITH_S3
    // Worker threads do not inherit the caller's thread-local HTTP test sink.
    if (const auto *s3 = dynamic_cast<const s3_store_t *>(&store); s3 && !s3->allows_parallel_pack_reads())
        serial = true;
#endif
    // One segment is read by one reader, in chunks. The first reader is reused by worker 0.
    std::atomic<std::uint64_t>    next{0};
    std::atomic<bool>             stop{false};
    std::mutex                    failure_lock;
    std::optional<engine_error_t> failure;
    auto                          fail = [&](engine_error_t error) {
        std::lock_guard lock(failure_lock);
        if (!failure)
            failure = std::move(error);
        stop.store(true, std::memory_order_release);
    };
    auto work = [&](session_t &reader) {
        std::vector<std::byte> buffer;
        try {
            buffer.resize(std::min(chunk_size, eof));
            while (!stop.load(std::memory_order_acquire)) {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= segments)
                    return;
                const auto end = std::min(eof, (index + 1) * segment_bytes);
                for (auto pos = index * segment_bytes; pos < end;) {
                    if (stop.load(std::memory_order_acquire))
                        return;
                    auto chunk = std::span(buffer).first(std::min(chunk_size, end - pos));
                    if (auto read = reader.read(pos, chunk); !read)
                        return fail(std::move(read.error()));
                    if (auto sent = sink(pos, chunk); !sent)
                        return fail(store_error(std::move(sent.error())));
                    pos += chunk.size();
                }
            }
        }
        catch (const std::exception &e) {
            fail({errc_t::io_error, reason_t::none, e.what()});
        }
    };
    if (serial) {
        work(first);
        if (failure)
            return std::unexpected(std::move(*failure));
        return {};
    }
    const std::size_t workers = static_cast<std::size_t>(std::min<std::uint64_t>(width, segments));
    // Open every extra reader before starting any thread, so a failure here leaves nothing to join.
    std::vector<std::unique_ptr<session_t>> readers;
    for (std::size_t i = 1; i < workers; ++i) {
        auto extra = session_t::open_commit(store, commit, export_config);
        if (!extra)
            return std::unexpected(std::move(extra.error()));
        if (auto set = (*extra)->set_eoa(eof); !set)
            return set;
        readers.push_back(std::move(*extra));
    }
    std::vector<std::thread> threads;
    threads.reserve(readers.size());
    try {
        for (auto &reader : readers)
            threads.emplace_back(work, std::ref(*reader));
    }
    catch (const std::system_error &) {
        // Thread launch failed: the launched threads and this one finish the remaining segments.
        // Nothing is lost, because every segment is taken from the shared counter.
    }
    work(first);
    for (auto &t : threads)
        t.join();
    if (failure)
        return std::unexpected(std::move(*failure));
    return {};
}

} // namespace objstore
