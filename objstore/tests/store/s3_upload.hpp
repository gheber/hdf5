#pragma once

#include <algorithm>
#include <optional>

#include "objstore/format.hpp"
#include "objstore/hash.hpp"
#include "s3_transport.hpp"

namespace objstore_test {
inline std::optional<objstore::put_receipt_t>
upload(m7_s3::transport_t &client, objstore::immutable_kind_t kind,
       std::span<const std::byte> bytes)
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
        put.length != std::to_string(put.body.size()) || (put.status == 200 && !put.body.empty()))
        return {};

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

} // namespace objstore_test
