#include <algorithm>
#include <bit>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

#include "objstore/onion.hpp"
#include "parser.hpp"
#include "radix.hpp"

namespace objstore {
namespace {

constexpr onion_location_t origin{onion_structure_t::header, 12};

std::unexpected<onion_import_error_t>
failure(auto cause, onion_location_t where = {onion_structure_t::import, 0})
{
    return std::unexpected(onion_import_error_t{where, std::move(cause)});
}

// The canonical size is a pairing constraint, not just a transport bound.
// Trusted import must not issue even an empty range request against the base.
std::expected<void, onion_import_error_t>
check_base(object_store_t &store, const commit_base_binding_t &base, base_verify_t verify)
{
    if (!base.version.empty() && !store.capabilities().supports_external_versions)
        return failure(error_t{errc_t::unsupported, "external versions not supported"}, origin);
    auto meta = store.stat_external({base.key, base.version});
    if (!meta)
        return failure(std::move(meta.error()), origin);
    if (meta->version != base.version)
        return failure(error_t{errc_t::corrupt, "base version mismatch"}, origin);
    if (meta->size != base.size)
        return failure(onion_rejection_t::inconsistent, origin);
    if (verify == base_verify_t::on) {
        // Capture nothing, but verify the whole stream before creating any nodes.
        if (auto read = read_base_range(store, base, 0, {}, verify); !read)
            return failure(std::move(read.error()), origin);
    }
    return {};
}

} // namespace

std::expected<sha256_t, onion_import_error_t>
import_onion(object_store_t &store, const onion_import_spec_t &spec)
try {
    if (auto valid = validate_branch_name(spec.branch); !valid)
        return failure(std::move(valid.error()));
    if (spec.verify != base_verify_t::off && spec.verify != base_verify_t::on)
        return failure(error_t{errc_t::invalid_argument, "invalid verification mode"});
    if (spec.map_policy != map_policy_t::fixed && spec.map_policy != map_policy_t::hybrid)
        return failure(error_t{errc_t::invalid_argument, "invalid map policy"});
    const auto &sidecar = spec.sidecar;
    if ((spec.verify == base_verify_t::on && !sidecar.sha256) ||
        (spec.base && spec.base->sha256.has_value() != sidecar.sha256.has_value()))
        return failure(error_t{errc_t::invalid_argument, "incomplete Onion digests"});

    // Each unversioned metadata request captures bytes from its own verified scan.
    base_verify_state_t verification;
    auto                read = [&](std::uint64_t offset, std::span<std::byte> out) -> result_t<std::size_t> {
        auto result = read_base_range(store, sidecar, offset, out, spec.verify, &verification);
        if (!result)
            return std::unexpected(std::move(result.error()));
        return out.size();
    };
    auto parsed = parse_onion(sidecar.size, read, spec.public_revision);
    if (!parsed)
        return std::unexpected(std::move(parsed.error()));
    if (spec.base.has_value() != (parsed->origin_eof != 0) ||
        (spec.base && (spec.base->size != parsed->origin_eof || spec.base->size <= 8)))
        return failure(onion_rejection_t::inconsistent, origin);

    auto binding = onion_binding_id(sidecar);
    if (!binding)
        return failure(std::move(binding.error()));
    auto op = mint_id128();
    if (!op)
        return failure(std::move(op.error()));
    const auto &record = parsed->selected;
    commit_t    commit;
    commit.op_id               = *op;
    commit.branch              = spec.branch;
    commit.page_log2           = std::countr_zero(parsed->page_size);
    commit.eof                 = record ? record->logical_eof : parsed->origin_eof;
    commit.base_limit          = std::min(commit.eof, parsed->origin_eof);
    commit.base                = spec.base;
    commit.onion_v1            = sidecar;
    commit.external_pack_count = 1;
    commit.provenance          = "onion-v1;public=" + std::to_string(spec.public_revision) +
                        ";raw-parent=" + (record ? std::to_string(record->parent_revision_num) : "none") +
                        ";pair=" + (spec.base ? "canonical" : "base-free");

    // Preflight all caller-controlled fields with the same codec as write_commit.
    if (auto valid = encode_commit(commit); !valid)
        return failure(std::move(valid.error()));
    if (spec.base) {
        if (auto checked = check_base(store, *spec.base, spec.verify); !checked)
            return std::unexpected(std::move(checked.error()));
    }

    const auto                geometry = *page_geometry_t::make(commit.page_log2);
    std::vector<radix_edit_t> edits;
    if (record) {
        edits.reserve(record->entries.size());
        for (const auto &entry : record->entries)
            edits.push_back({geometry.page_of(entry.logical_address),
                             {slot_kind_t::external_page, *binding, entry.physical_offset}});
    }
    // The selected archival index is cumulative. Neither ancestors nor refs participate.
    radix_t radix(store, geometry, 0, radix_binding_t{*binding, sidecar.size});
    auto    root = radix.rebuild({}, geometry.page_limit(), edits, nullptr, spec.map_policy);
    if (!root)
        return failure(std::move(root.error()));
    commit.height       = root->height;
    commit.root_node_id = root->root_node_id;
    auto written        = write_commit(store, commit);
    if (!written)
        return failure(std::move(written.error()));
    return written->id;
}
catch (const std::bad_alloc &) {
    return failure(error_t{errc_t::io_error, {}});
}
catch (const std::length_error &) {
    return failure(error_t{errc_t::io_error, {}});
}

} // namespace objstore
