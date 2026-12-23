#pragma once

// M7.8d only. The reservation, strong consistency, exclusive conditional creation
// and permanent retention of every slot are prerequisites, not measured properties.
#include <map>
#include <mutex>

#include "s3_ref_store.hpp"

namespace objstore_test {
inline std::string
slot_namespace(const m7_s3::live_write_config_t &run)
{
    const auto endpoint = run.loopback_port ? "loopback:" + std::to_string(run.loopback_port) : "s3";
    return "M7.8d/" + endpoint + "/" + run.region + "/" + run.bucket + "/" + run.prefix;
}

class s3_slot_store_t final : public objstore::object_store_t {
  public:
    static std::unique_ptr<s3_slot_store_t>
    open(const m7_s3::live_write_config_t &run)
    {
        auto client = m7_s3::connect_slots(run);
        if (!client)
            return {};
        auto reader = objstore::s3_store_t::open(run_reader(run));
        if (!reader)
            return {};
        return std::unique_ptr<s3_slot_store_t>(
            new s3_slot_store_t(run, std::move(client), std::move(*reader)));
    }

    objstore::store_capabilities_t
    capabilities() const noexcept override
    {
        return {.writable_refs = writer_, .non_reusable_tokens = true};
    }
    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t k, std::string_view id, std::span<const std::byte> d) override
    {
        if (!writer_)
            return reader_->put_immutable(k, id, d);
        return upload_checked(*client_, k, id, d);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_immutable(objstore::immutable_kind_t k, std::string_view id) override
    {
        return reader_->stat_immutable(k, id);
    }
    objstore::result_t<std::vector<std::byte>>
    get_immutable(objstore::immutable_kind_t k, std::string_view id, std::uint64_t max) override
    {
        return reader_->get_immutable(k, id, max);
    }
    objstore::result_t<void>
    get_immutable_range(objstore::immutable_kind_t k, std::string_view id, std::uint64_t off,
                        std::span<std::byte> out) override
    {
        return reader_->get_immutable_range(k, id, off, out);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_external(const objstore::external_ref_t &e) override
    {
        return reader_->stat_external(e);
    }
    objstore::result_t<void>
    get_external_range(const objstore::external_ref_t &e, std::uint64_t off,
                       std::span<std::byte> out) override
    {
        return reader_->get_external_range(e, off, out);
    }

    objstore::result_t<objstore::ref_object_t>
    get_ref(std::string_view branch) override
    {
        using namespace objstore;
        if (auto valid = validate_branch_name(branch); !valid)
            return std::unexpected(valid.error());
        auto chain = scan(directory(branch));
        if (!chain)
            return std::unexpected(chain.error());
        if (!chain->last)
            return std::unexpected(objstore::error_t{errc_t::not_found, "no first slot"});
        return std::move(chain->head);
    }

    // Serialized fixture hook. Never turn a genuine error or a 412 into a simulated success.
    bool drop_next_ack = false;

    objstore::put_ref_result_t
    put_ref(std::string_view branch, std::span<const std::byte> body,
            const objstore::ref_condition_t &condition) override
    {
        using namespace objstore;
        if (!writer_)
            return {cas_outcome_t::failed_pre_cas, errc_t::unsupported, {}, "read-only slot client"};
        if (!validate_branch_name(branch) || !decode_ref(body))
            return {cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, {}, "bad slot or ref"};
        const auto  dir   = directory(branch);
        const auto *match = std::get_if<if_match_t>(&condition);
        if (match && !match->expected_token.starts_with(namespace_ + "/" + dir))
            return {cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, {}, "wrong slot scope"};
        auto chain = scan(dir, match);
        if (!chain)
            return {cas_outcome_t::failed_pre_cas, chain.error().code, {}, chain.error().message};
        // The condition, NOT the latest observation, chooses the only permissible destination.
        // A delayed sender still contends for the occupied successor and receives 412.
        const auto        n   = chain->successor;
        const auto        key = dir + std::to_string(n);
        const std::string payload(reinterpret_cast<const char *>(body.data()), body.size());
        auto              reply = client_->ref_request("PUT", key, "*", {}, payload, 4096);
        if (reply.ok && reply.status == 412) {
            remember(dir, n);
            return {cas_outcome_t::lost, errc_t::precondition_failed, {}, "slot occupied"};
        }
        if (!reply.ok || reply.status != 200 || !reply.body.empty() || reply.etag.empty() ||
            !reply.range.empty() || n <= chain->last)
            return {cas_outcome_t::unknown, errc_t::uncertain, {}, "unexpected slot PUT response"};
        remember(dir, n);
        if (drop_next_ack) {
            drop_next_ack = false;
            return {cas_outcome_t::unknown, errc_t::uncertain, {}, "simulated lost slot acknowledgement"};
        }
        return {cas_outcome_t::ok, errc_t::ok, namespace_ + "/" + key, {}};
    }

  private:
    s3_slot_store_t(const m7_s3::live_write_config_t &run, std::unique_ptr<m7_s3::transport_t> client,
                    std::unique_ptr<objstore::s3_store_t> reader)
        : client_(std::move(client)), reader_(std::move(reader)), namespace_(slot_namespace(run)),
          writer_(run.allow_write)
    {
    }
    static std::string
    directory(std::string_view branch)
    {
        return "lineage/slots/" + std::string(branch) + "/";
    }
    void
    remember(const std::string &dir, uint64_t n)
    {
        std::lock_guard lock(mu_);
        auto           &last = seen_[dir];
        last                 = std::max(last, n);
    }
    // Accept only the expected S3 error envelope, not a generic HTTP 404 or a
    // NoSuchKey string embedded in a different error. Unknown shapes stop the scan.
    static bool
    missing(const m7_s3::response_t &r)
    {
        if (!r.version.empty() || !r.etag.empty())
            return false;
        const std::string          body(r.body.begin(), r.body.end());
        std::string_view           xml(body);
        constexpr std::string_view declaration = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
        if (xml.starts_with(declaration))
            xml.remove_prefix(declaration.size());
        while (!xml.empty() && (xml.front() == '\n' || xml.front() == '\r'))
            xml.remove_prefix(1);
        while (!xml.empty() && (xml.back() == '\n' || xml.back() == '\r'))
            xml.remove_suffix(1);
        constexpr std::string_view start = "<Error><Code>NoSuchKey</Code>";
        return xml.starts_with(start) && xml.ends_with("</Error>") &&
               !xml.substr(start.size()).contains("<Code>");
    }
    struct chain_t {
        objstore::ref_object_t head;
        uint64_t               last = 0, successor = 1;
    };
    objstore::result_t<chain_t>
    scan(const std::string &dir, const objstore::if_match_t *match = nullptr)
    {
        using namespace objstore;
        // Concurrent creates after scan start can legitimately race a missing GET.
        uint64_t floor;
        {
            std::lock_guard lock(mu_);
            floor = seen_[dir];
        }
        chain_t chain;
        if (match)
            chain.successor = 0;
        for (uint64_t i = 1; i; ++i) {
            const auto key = dir + std::to_string(i);
            const auto r   = client_->ref_request("GET", key, {}, {}, {}, 4096);
            if (!r.ok || !r.range.empty())
                return std::unexpected(objstore::error_t{errc_t::io_error, "incomplete slot GET"});
            if (r.status == 404) {
                if (!missing(r))
                    return std::unexpected(objstore::error_t{errc_t::io_error, "ambiguous slot absence"});
                if (chain.last < floor || !chain.successor)
                    return std::unexpected(objstore::error_t{errc_t::corrupt, "missing slot history"});
                return chain;
            }
            if (r.status != 200)
                return std::unexpected(objstore::error_t{errc_t::io_error, "unexpected slot GET status"});
            remember(dir, i);
            const auto bytes = std::as_bytes(std::span(r.body));
            if (!decode_ref(bytes))
                return std::unexpected(objstore::error_t{errc_t::corrupt, "invalid slot body"});
            chain.last = i;
            chain.head.body.assign(bytes.begin(), bytes.end());
            chain.head.version_token = namespace_ + "/" + key;
            if (match && match->expected_token == chain.head.version_token)
                chain.successor = i + 1;
        }
        return std::unexpected(objstore::error_t{errc_t::corrupt, "slot counter exhausted"});
    }
    std::unique_ptr<m7_s3::transport_t>   client_;
    std::unique_ptr<objstore::s3_store_t> reader_;
    std::string                           namespace_;
    bool                                  writer_;
    std::mutex                            mu_;
    std::map<std::string, uint64_t>       seen_;
};
} // namespace objstore_test
