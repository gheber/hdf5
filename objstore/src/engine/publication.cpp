#include <algorithm>
#include <set>
#include <utility>
#include <vector>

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

eresult_t<sha256_t>
store_commit(object_store_t &store, commit_t &commit)
{
    auto op = mint_id128();
    if (!op)
        return std::unexpected(store_error(std::move(op.error())));
    commit.op_id = *op;
    auto written = write_commit(store, commit);
    if (!written) {
        // M1 rejects malformed commit fields before issuing an immutable put.
        if (written.error().code == errc_t::invalid_argument)
            return std::unexpected(store_error(std::move(written.error())));
        return std::unexpected(upload_error(std::move(written.error())));
    }
    return written->id;
}

} // namespace

publish_result_t
create_genesis(object_store_t &store, const genesis_spec_t &spec)
{
    if (!page_geometry_t::make(spec.page_log2))
        return refused(argument_error(reason_t::bad_config));
    if (auto valid = validate_branch_name(spec.branch); !valid)
        return refused(store_error(std::move(valid.error())));
    commit_t commit;
    commit.page_log2  = spec.page_log2;
    commit.branch     = spec.branch;
    commit.provenance = spec.provenance;
    if (spec.base) {
        // An empty version is the caller's guarantee that this key stays immutable.
        const auto &base = *spec.base;
        auto        meta = store.stat_external({base.key, base.version});
        if (!meta)
            return refused(store_error(std::move(meta.error())));
        if (!base.version.empty() && meta->version != base.version)
            return refused({errc_t::corrupt, reason_t::none, "base version mismatch"});
        if (meta->size != base.size) {
            const auto code = meta->size < base.size ? errc_t::short_object : errc_t::corrupt;
            return refused({code, reason_t::none, "base size mismatch"});
        }
        commit.base       = base;
        commit.eof        = base.size;
        commit.base_limit = base.size;
    }
    auto id = store_commit(store, commit);
    if (!id)
        return refused(std::move(id.error()));
    return ref_result(create_ref(store, spec.branch, *id));
}

publish_result_t
fork_branch(object_store_t &store, const sha256_t &commit, std::string_view new_branch)
{
    auto source = read_commit(store, format_hex64(commit));
    if (!source)
        return refused(store_error(std::move(source.error())));
    return ref_result(create_ref(store, new_branch, commit));
}

publish_result_t
session_t::publish()
{
    auto &s = *impl_;
    if (auto allowed = s.writable(); !allowed)
        return refused(std::move(allowed.error()));
    auto reject = [&](engine_error_t error) {
        s.state = session_state_t::refused;
        return refused(std::move(error));
    };
    if (s.sticky)
        return reject({s.sticky->code, reason_t::sticky_error, s.sticky->message});
    if (s.eoa != s.eof)
        return reject(argument_error(reason_t::eoa_ne_eof));
    if (auto staged = flush(); !staged)
        return reject(std::move(staged.error()));

    std::vector<radix_edit_t> edits;
    if (s.staged.size() > edits.max_size())
        return reject(argument_error(reason_t::overflow));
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
            auto read = read_pack_page(s.store, format_hex64(slot.object_id), slot.byte_offset,
                                       s.geometry.size(), scratch, &s.headers);
            if (!read)
                return reject(store_error(std::move(read.error())));
        }
        edits.push_back({page, slot});
    }
    auto root = s.radix.rebuild(s.root(), s.mask_from, edits);
    if (!root)
        return reject(std::move(root.error()));

    commit_t commit;
    commit.parent_id = s.pin;
    commit.branch    = s.branch;
    commit.page_log2 = s.geometry.log2();
    commit.base      = s.snapshot.base;
    if (s.snapshot.onion_v1) {
        commit.onion_v1            = s.snapshot.onion_v1;
        commit.external_pack_count = 1;
        commit.provenance          = s.snapshot.provenance;
    }
    commit.base_limit   = s.base_limit;
    commit.eof          = s.eof;
    commit.root_node_id = root->root_node_id;
    commit.height       = root->height;
    auto id             = store_commit(s.store, commit);
    if (!id)
        return reject(std::move(id.error()));

    auto result = ref_result(advance_ref(s.store, s.branch, *s.prior, *id));
    switch (result.status) {
        case publish_status_t::published:
            s.state = session_state_t::published;
            break;
        case publish_status_t::lost:
            s.state = session_state_t::lost;
            break;
        case publish_status_t::unknown:
            s.state = session_state_t::unknown;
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
    auto opened = session_t::open_commit(store, commit, config);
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

} // namespace objstore
