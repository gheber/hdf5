#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#include <utility>

#include "objstore/format.hpp"
#include "objstore/s3_store.hpp"
#include "format_internal.hpp"
#include "s3_transport.hpp"
#include "head_trace.hpp"

namespace objstore {
namespace {

std::unexpected<error_t>
fail(errc_t code, const char *message)
{
    return std::unexpected(error_t{code, message});
}

std::uint64_t
class_max(immutable_kind_t kind)
{
    switch (kind) {
        case immutable_kind_t::pack:
            return k_max_pack_bytes;
        case immutable_kind_t::node:
            return k_max_node_bytes;
        case immutable_kind_t::commit:
            return k_max_commit_bytes;
    }
    return 0;
}

result_t<std::uint64_t>
response_length(const m7_s3::response_t &response, int status, const std::string &version)
{
    if (response.status == 404)
        return fail(errc_t::not_found, "S3 object not found");
    if (response.status == 416 && status == 206)
        return fail(errc_t::short_object, "S3 range no longer available");
    if (response.status < 200 || response.status >= 300)
        return fail(errc_t::io_error, "S3 request failed");
    if (response.status != status || (status == 200 && !response.range.empty()))
        return fail(errc_t::corrupt, "unexpected S3 response type");
    if (!version.empty() && response.version != version)
        return fail(errc_t::corrupt, "S3 version mismatch");
    std::uint64_t length;
    const auto   &text = response.length;
    const auto    end  = text.data() + text.size();
    auto [ptr, ec]     = std::from_chars(text.data(), end, length);
    if (ec != std::errc{} || ptr != end)
        return fail(errc_t::corrupt, "invalid S3 Content-Length");
    return length;
}

} // namespace

struct s3_store_t::impl_t {
    s3_store_config_t                   cfg;
    std::unique_ptr<m7_s3::transport_t> transport;
    m7_s3::transport_t                 *slot_client; // Borrowed from the enclosing loopback slot store.

    m7_s3::response_t
    request(bool head, const external_ref_t &ref, const std::string &range, std::size_t limit) const
    {
        if (slot_client)
            return slot_client->slot_read(head, ref.key, ref.version, range, limit);
        // open_impl rejects overlapping prefixes. Immutable external keys can have no version.
        const auto &prefix       = cfg.external_prefix;
        const bool  external_key = ref.key.starts_with(prefix) && ref.key[prefix.size()] == '/';
        const auto  kind         = external_key ? m7_s3::read_kind_t::external : m7_s3::read_kind_t::lineage;
        return transport->request(head, ref.key, ref.version, range, limit, kind);
    }

    result_t<external_ref_t>
    immutable(immutable_kind_t kind, std::string_view id) const
    {
        if (kind_prefix(kind).empty() || !validate_object_id(id))
            return fail(errc_t::invalid_argument, "invalid immutable kind or ID");
        return external_ref_t{
            cfg.lineage_prefix + "/" + std::string(kind_prefix(kind)) + "/" + std::string(id), {}};
    }

    result_t<external_ref_t>
    external(const external_ref_t &ext) const
    {
        if (!validate_external_key(ext.key) || cfg.external_prefix.size() + 1 + ext.key.size() > 1024 ||
            !format_detail::valid_version_text(ext.version))
            return fail(errc_t::invalid_argument, "invalid S3 external binding");
        // S3's null version can be overwritten when bucket versioning is suspended.
        if (ext.version == "null" || (ext.version.empty() && !cfg.immutable_external_keys.contains(ext.key)))
            return fail(errc_t::unsupported, "S3 external key requires a retained version");
        return external_ref_t{cfg.external_prefix + "/" + ext.key, ext.version, ext.checked_size};
    }

    result_t<object_meta_t>
    head(const result_t<external_ref_t> &ref) const
    {
        if (!ref)
            return std::unexpected(ref.error());
        const auto response = request(true, *ref, {}, 0);
        auto       size     = response_length(response, 200, ref->version);
        OBJSTORE_HT_HEAD("head", ref->key, response.ok, size.has_value(), size ? *size : OBJSTORE_HT_NONE);
        if (!size)
            return std::unexpected(size.error());
        if (!response.ok || !response.body.empty())
            return fail(errc_t::io_error, "S3 HEAD failed");
        // The logical version of an explicitly immutable external key stays empty.
        return object_meta_t{*size, ref->version};
    }

    result_t<void>
    fetch(const external_ref_t &ref, std::uint64_t total, std::uint64_t offset, std::span<std::byte> out,
          bool ranged) const
    {
        std::string interval;
        if (ranged) {
            if (offset > total || out.size() > total - offset)
                return fail(errc_t::short_object, "S3 range exceeds object size");
            if (out.empty())
                return {};
            interval = std::to_string(offset) + "-" + std::to_string(offset + out.size() - 1);
        }
        const auto response = request(false, ref, ranged ? "bytes=" + interval : "", out.size());
        auto       length   = response_length(response, ranged ? 206 : 200, ref.version);
        if (!length)
            return std::unexpected(length.error());
        if (ranged && response.range != "bytes " + interval + "/" + std::to_string(total))
            return fail(errc_t::corrupt, "S3 Content-Range mismatch");
        if (*length > out.size() || response.body.size() > out.size())
            return fail(errc_t::corrupt, "excess S3 data");
        if (*length < out.size() || response.body.size() < out.size())
            return fail(errc_t::short_object, "short S3 read");
        if (!response.ok)
            return fail(errc_t::io_error, "S3 GET failed");
        OBJSTORE_HT_GET(ranged ? "fetch_range" : "fetch_full", ref.key, total, offset, out.size());
        if (!out.empty())
            std::memcpy(out.data(), response.body.data(), out.size());
        return {};
    }

    result_t<void>
    range(const result_t<external_ref_t> &ref, std::uint64_t offset, std::span<std::byte> out) const
    {
        if (out.size() > std::numeric_limits<std::uint64_t>::max() - offset)
            return fail(errc_t::invalid_argument, "S3 range overflow");
        // Only a nonempty GET can confirm the checked total via Content-Range.
        if (ref && ref->checked_size && !out.empty())
            return fetch(*ref, *ref->checked_size, offset, out, true);
        // Raw and empty ranges still require a fresh HEAD.
        auto meta = head(ref);
        if (!meta)
            return std::unexpected(meta.error());
        return fetch(*ref, meta->size, offset, out, true);
    }
};

s3_store_t::s3_store_t(std::unique_ptr<impl_t> impl) noexcept : impl_(std::move(impl))
{
}

s3_store_t::~s3_store_t() = default;

result_t<std::unique_ptr<s3_store_t>>
s3_store_t::open(const s3_store_config_t &cfg)
{
    return open_impl(cfg, nullptr);
}

result_t<std::unique_ptr<s3_store_t>>
s3_store_t::open_impl(const s3_store_config_t &cfg, m7_s3::transport_t *slot_client)
{
    if (!validate_external_key(cfg.lineage_prefix) || !validate_external_key(cfg.external_prefix) ||
        cfg.lineage_prefix.size() + sizeof("/commits/") - 1 + 64 > 1024 ||
        cfg.external_prefix.size() + 2 > 1024 || cfg.lineage_prefix == cfg.external_prefix ||
        cfg.lineage_prefix.starts_with(cfg.external_prefix + "/") ||
        cfg.external_prefix.starts_with(cfg.lineage_prefix + "/"))
        return fail(errc_t::invalid_argument, "invalid or overlapping S3 prefixes");
    for (const auto &key : cfg.immutable_external_keys)
        if (!validate_external_key(key) || cfg.external_prefix.size() + 1 + key.size() > 1024)
            return fail(errc_t::invalid_argument, "invalid immutable external key");
    if (cfg.endpoint.has_value() != (cfg.region == "auto") ||
        (cfg.endpoint && (slot_client || cfg.loopback_port)))
        return fail(errc_t::invalid_argument, "invalid S3 endpoint configuration");
    std::unique_ptr<m7_s3::transport_t> transport;
    if (!slot_client) {
        transport = cfg.endpoint
                        ? m7_s3::connect_endpoint(cfg.bucket, *cfg.endpoint, cfg.max_connections)
                        : m7_s3::connect(cfg.bucket, cfg.region, cfg.loopback_port, cfg.max_connections);
        if (!transport)
            return fail(errc_t::io_error, "cannot initialize S3 transport");
    }
    return std::unique_ptr<s3_store_t>(
        new s3_store_t(std::make_unique<impl_t>(cfg, std::move(transport), slot_client)));
}

store_capabilities_t
s3_store_t::capabilities() const noexcept
{
    return {.supports_external_versions = true};
}

bool
s3_store_t::checks_pack_size_on_get() const noexcept
{
    return impl_->cfg.check_pack_size_on_get;
}

result_t<object_meta_t>
s3_store_t::stat_immutable(immutable_kind_t kind, std::string_view id)
{
    return impl_->head(impl_->immutable(kind, id));
}

result_t<std::vector<std::byte>>
s3_store_t::get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t max_size)
{
    auto ref = impl_->immutable(kind, id);
    if (!ref)
        return std::unexpected(ref.error());
    const auto limit = std::min(max_size, class_max(kind));
    // The transport decides before dispatch whether it admits a sizing-free GET. Once sent, the
    // outcome is final: status zero is an attempted failure, not a reason to retry with HEAD.
    const bool slot_bounded = kind != immutable_kind_t::pack && impl_->slot_client &&
                              impl_->slot_client->slot_bounded_get_admitted(ref->key);
    if (slot_bounded ||
        (kind != immutable_kind_t::pack && checks_pack_size_on_get() && !impl_->slot_client)) {
        const auto response = slot_bounded ? impl_->slot_client->slot_bounded_get(ref->key, limit)
                                           : impl_->transport->bounded_get(ref->key, limit);
        auto       length   = response_length(response, 200, {});
        if (!length)
            return std::unexpected(length.error());
        if (*length > limit || response.body.size() > *length)
            return fail(errc_t::corrupt, "S3 object exceeds size limit");
        if (response.body.size() < *length)
            return fail(errc_t::short_object, "short S3 read");
        if (!response.ok)
            return fail(errc_t::io_error, "S3 GET failed");
        auto bytes = std::as_bytes(std::span(response.body));
        return std::vector<std::byte>(bytes.begin(), bytes.end());
    }
    auto meta = [&] {
        OBJSTORE_HT_STAT(OBJSTORE_HT_NO_IDS, "sizing",
                         kind == immutable_kind_t::pack ? id : std::string_view{}, 0);
        return impl_->head(ref);
    }();
    if (!meta)
        return std::unexpected(meta.error());
    if (meta->size > limit)
        return fail(errc_t::corrupt, "S3 object exceeds size limit");
    std::vector<std::byte> bytes(meta->size);
    if (auto read = impl_->fetch(*ref, meta->size, 0, bytes, false); !read)
        return std::unexpected(read.error());
    return bytes;
}

result_t<void>
s3_store_t::get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                                std::span<std::byte> out)
{
    return impl_->range(impl_->immutable(kind, id), offset, out);
}

result_t<void>
s3_store_t::get_checked_pack_range(std::string_view id, std::uint64_t checked_size, std::uint64_t offset,
                                   std::span<std::byte> out)
{
    auto ref = impl_->immutable(immutable_kind_t::pack, id);
    if (ref)
        ref->checked_size = checked_size;
    return impl_->range(ref, offset, out);
}

result_t<std::uint64_t>
s3_store_t::get_pack_prefix(std::string_view id, std::span<std::byte> out)
{
    if (out.empty() || out.size() > k_max_pack_bytes)
        return fail(errc_t::invalid_argument, "invalid pack prefix size");
    auto ref = impl_->immutable(immutable_kind_t::pack, id);
    if (!ref)
        return std::unexpected(ref.error());
    const auto interval = "0-" + std::to_string(out.size() - 1);
    const auto response = impl_->request(false, *ref, "bytes=" + interval, out.size());
    auto       length   = response_length(response, 206, {});
    if (!length)
        return std::unexpected(length.error());
    if (*length > out.size() || response.body.size() > out.size())
        return fail(errc_t::corrupt, "excess S3 data");
    if (*length < out.size() || response.body.size() < out.size())
        return fail(errc_t::short_object, "short S3 read");
    if (!response.ok)
        return fail(errc_t::io_error, "S3 GET failed");
    const auto prefix = "bytes " + interval + "/";
    if (!response.range.starts_with(prefix))
        return fail(errc_t::corrupt, "S3 Content-Range mismatch");
    const auto    end = response.range.data() + response.range.size();
    std::uint64_t total;
    auto [ptr, ec] = std::from_chars(response.range.data() + prefix.size(), end, total);
    if (ec != std::errc{} || ptr != end || total < out.size() || total > k_max_pack_bytes ||
        response.range != prefix + std::to_string(total))
        return fail(errc_t::corrupt, "S3 Content-Range mismatch");
    OBJSTORE_HT_GET("pack_prefix", ref->key, total, 0, out.size());
    std::memcpy(out.data(), response.body.data(), out.size());
    return total;
}

result_t<object_meta_t>
s3_store_t::stat_external(const external_ref_t &ext)
{
    return impl_->head(impl_->external(ext));
}

result_t<void>
s3_store_t::get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out)
{
    return impl_->range(impl_->external(ext), offset, out);
}

result_t<put_receipt_t>
s3_store_t::put_immutable(immutable_kind_t, std::string_view, std::span<const std::byte>)
{
    return fail(errc_t::unsupported, "read-only S3 store");
}

result_t<ref_object_t>
s3_store_t::get_ref(std::string_view)
{
    return fail(errc_t::unsupported, "S3 requires an exact commit");
}

put_ref_result_t
s3_store_t::put_ref(std::string_view, std::span<const std::byte>, const ref_condition_t &)
{
    return {cas_outcome_t::failed_pre_cas, errc_t::unsupported, {}, "read-only S3 store"};
}

} // namespace objstore
