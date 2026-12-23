#pragma once

// Test-only writable ref path over the real CRT HTTP client. Refs go through m7_s3::transport_t::ref_request
// (conditional PUT and GET). The scoped qualifier binds reads to the reserved run, while the older
// loopback tests supply their own immutable store. The production s3_store_t stays read-only.

#include <memory>
#include <string>

#include "objstore/object_store.hpp"
#include "objstore/s3_store.hpp"
#include "s3_upload.hpp"

namespace objstore_test {

inline objstore::s3_store_config_t
run_reader(const m7_s3::live_write_config_t &run)
{
    return {run.bucket, run.region, run.prefix + "/lineage", run.prefix + "/external", {}, run.loopback_port};
}

class s3_ref_store_t final : public objstore::object_store_t {
  public:
    // Only the loopback emulator may model a non-reusable token guarantee.
    using uploader_t = objstore::result_t<objstore::put_receipt_t> (*)(m7_s3::transport_t &,
                                                                       objstore::immutable_kind_t,
                                                                       std::string_view,
                                                                       std::span<const std::byte>);
    s3_ref_store_t(unsigned port, objstore::object_store_t &immutables, bool claim_non_reusable,
                   uploader_t uploader = nullptr)
        : transport_(port ? m7_s3::connect("bucket", "us-west-2", port) : nullptr), imm_(immutables),
          claim_(claim_non_reusable), uploader_(uploader)
    {
    }
    static std::unique_ptr<s3_ref_store_t>
    reserve(const m7_s3::live_write_config_t &run)
    {
        auto writer = m7_s3::connect_live_write(run);
        if (!writer)
            return {};
        auto reader = objstore::s3_store_t::open(run_reader(run));
        if (!reader)
            return {};
        return std::unique_ptr<s3_ref_store_t>(new s3_ref_store_t(std::move(writer), std::move(*reader)));
    }
    bool
    usable() const noexcept
    {
        return transport_ != nullptr;
    }

    objstore::store_capabilities_t
    capabilities() const noexcept override
    {
        return {.writable_refs              = usable(),
                .non_reusable_tokens        = usable() && claim_,
                .supports_external_versions = false};
    }
    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t k, std::string_view id, std::span<const std::byte> d) override
    {
        if (!usable())
            return std::unexpected(objstore::error_t{objstore::errc_t::io_error, "no transport"});
        if (uploader_)
            return uploader_(*transport_, k, id, d);
        return imm_.put_immutable(k, id, d);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_immutable(objstore::immutable_kind_t k, std::string_view id) override
    {
        return imm_.stat_immutable(k, id);
    }
    objstore::result_t<std::vector<std::byte>>
    get_immutable(objstore::immutable_kind_t k, std::string_view id, std::uint64_t max) override
    {
        return imm_.get_immutable(k, id, max);
    }
    objstore::result_t<void>
    get_immutable_range(objstore::immutable_kind_t k, std::string_view id, std::uint64_t off,
                        std::span<std::byte> out) override
    {
        return imm_.get_immutable_range(k, id, off, out);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_external(const objstore::external_ref_t &e) override
    {
        return imm_.stat_external(e);
    }
    objstore::result_t<void>
    get_external_range(const objstore::external_ref_t &e, std::uint64_t off,
                       std::span<std::byte> out) override
    {
        return imm_.get_external_range(e, off, out);
    }

    objstore::result_t<objstore::ref_object_t>
    get_ref(std::string_view branch) override
    {
        using namespace objstore;
        if (auto v = validate_branch_name(branch); !v)
            return std::unexpected(v.error());
        if (!usable())
            return std::unexpected(objstore::error_t{errc_t::io_error, "no transport"});
        auto r = transport_->ref_request("GET", key(branch), {}, {}, {}, 4096);
        if (r.ok && r.status == 404)
            return std::unexpected(objstore::error_t{errc_t::not_found, "no such ref"});
        if (!r.ok || r.status != 200 || r.etag.empty())
            return std::unexpected(objstore::error_t{errc_t::io_error, "ref read failed"});
        if (r.body.empty() || r.body.size() > 80)
            return std::unexpected(objstore::error_t{errc_t::corrupt, "ref body size"});
        ref_object_t out;
        out.body.assign(reinterpret_cast<const std::byte *>(r.body.data()),
                        reinterpret_cast<const std::byte *>(r.body.data()) + r.body.size());
        out.version_token = r.etag;
        return out;
    }

    // One send, never retried. 200 is ok, a complete first-send 412 is lost, every other outcome (409, 5xx,
    // no reply, unparsable reply) is unknown and needs readback.
    objstore::put_ref_result_t
    put_ref(std::string_view branch, std::span<const std::byte> body,
            const objstore::ref_condition_t &cond) override
    {
        using namespace objstore;
        if (!usable() || !validate_branch_name(branch) || body.empty() || body.size() > 80)
            return {cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, {}, "bad ref write"};
        std::string inm, im;
        if (std::holds_alternative<if_none_match_star_t>(cond))
            inm = "*";
        else {
            im = std::get<if_match_t>(cond).expected_token;
            if (im.empty())
                return {cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, {}, "empty token"};
        }
        auto r = transport_->ref_request(
            "PUT", key(branch), inm, im,
            std::string(reinterpret_cast<const char *>(body.data()), body.size()), 4096);
        if (r.status == 200 && r.ok && !r.etag.empty() && r.body.empty())
            return {cas_outcome_t::ok, errc_t::ok, r.etag, {}};
        if (r.ok && r.status == 412)
            return {cas_outcome_t::lost, errc_t::precondition_failed, {}, "412"};
        return {cas_outcome_t::unknown, errc_t::uncertain, {}, "status " + std::to_string(r.status)};
    }

  private:
    static std::string
    key(std::string_view branch)
    {
        return "lineage/refs/" + std::string(branch);
    }
    s3_ref_store_t(std::unique_ptr<m7_s3::transport_t> writer, std::unique_ptr<objstore::s3_store_t> reader)
        : transport_(std::move(writer)), owned_(std::move(reader)), imm_(*owned_), claim_(false),
          uploader_(upload_checked)
    {
    }
    std::unique_ptr<m7_s3::transport_t>   transport_;
    std::unique_ptr<objstore::s3_store_t> owned_;
    objstore::object_store_t             &imm_;
    bool                                  claim_;
    uploader_t                            uploader_;
};

} // namespace objstore_test
