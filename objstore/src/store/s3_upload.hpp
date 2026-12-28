#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "objstore/format.hpp"
#include "objstore/hash.hpp"
#include "objstore/s3_store.hpp"
#include "s3_transport.hpp"

namespace m7_s3 {

inline objstore::s3_store_config_t
run_reader(const live_write_config_t &run)
{
    return {run.bucket, run.region, run.prefix + "/lineage", run.prefix + "/external", {}, run.loopback_port};
}

inline std::optional<objstore::put_receipt_t>
upload(transport_t &client, objstore::immutable_kind_t kind, std::span<const std::byte> bytes,
       immutable_readback_t readback = immutable_readback_t::full)
{
    using namespace objstore;
    const auto digest = sha256(bytes);
    if (!digest || bytes.empty() || kind_prefix(kind).empty())
        return {};
    const auto        key  = std::string(kind_prefix(kind)) + "/" + format_hex64(*digest);
    const auto        path = "lineage/" + key;
    const std::string body(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    const auto        put = client.ref_request("PUT", path, "*", {}, body, 4096);
    if (!put.ok || (put.status != 200 && put.status != 412) ||
        (!put.length.empty() && put.length != std::to_string(put.body.size())) ||
        (put.status == 200 && !put.body.empty()))
        return {};

    // In the trusted cases the receipt comes from the local digest and size: the server only
    // acknowledged the PUT. A 200 must carry an ETag, so a bare proxy reply is not accepted.
    const bool trusted = put.status == 200 ? (readback != immutable_readback_t::full && !put.etag.empty())
                                           : readback == immutable_readback_t::trust_200_and_412;
    if (trusted)
        return put_receipt_t{key, {}, bytes.size(), *digest, put.status == 200};

    // Neither a successful PUT nor a precondition failure establishes what is stored.
    const auto get    = client.request(false, path, {}, {}, bytes.size());
    const auto actual = std::as_bytes(std::span(get.body));
    if (!get.ok || get.status != 200 || get.length != std::to_string(bytes.size()) || !get.range.empty() ||
        !std::ranges::equal(actual, bytes))
        return {};
    const auto verified = sha256(actual);
    if (!verified || *verified != *digest)
        return {};
    return put_receipt_t{key, {}, actual.size(), *verified, put.status == 200};
}

inline objstore::result_t<objstore::put_receipt_t>
upload_checked(transport_t &client, objstore::immutable_kind_t kind, std::string_view id,
               std::span<const std::byte> bytes, immutable_readback_t readback)
{
    using namespace objstore;
    if (sha256_hex(bytes) != id)
        return std::unexpected(objstore::error_t{errc_t::invalid_argument, "immutable ID mismatch"});
    if (auto receipt = upload(client, kind, bytes, readback))
        return *receipt;
    return std::unexpected(objstore::error_t{errc_t::io_error, "upload verification failed"});
}

// Fixed signature for function-pointer users: always full verification.
inline objstore::result_t<objstore::put_receipt_t>
upload_checked(transport_t &client, objstore::immutable_kind_t kind, std::string_view id,
               std::span<const std::byte> bytes)
{
    return upload_checked(client, kind, id, bytes, immutable_readback_t::full);
}

} // namespace m7_s3
