#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

#include <openssl/evp.h>

#include "objstore/store_io.hpp"

namespace objstore {
namespace {

using bytes_t = std::span<const std::byte>;

std::unexpected<error_t>
fail(errc_t code, const char *message)
{
    return std::unexpected(error_t{code, message});
}

result_t<write_object_result_t>
write_object(object_store_t &store, immutable_kind_t kind, result_t<std::vector<std::byte>> encoded)
{
    if (!encoded)
        return std::unexpected(std::move(encoded.error()));
    auto digest = sha256(*encoded);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    auto id      = format_hex64(*digest);
    auto receipt = store.put_immutable(kind, id, *encoded);
    if (!receipt)
        return std::unexpected(std::move(receipt.error()));
    if (receipt->key != std::string(kind_prefix(kind)) + '/' + id || receipt->size != encoded->size() ||
        receipt->sha256 != *digest)
        return fail(errc_t::corrupt, "immutable upload receipt mismatch");
    return write_object_result_t{*digest, std::move(id), std::move(*receipt)};
}

result_t<void>
check_size(std::uint64_t actual, std::uint64_t expected)
{
    if (actual < expected)
        return fail(errc_t::short_object, "object shorter than expected");
    if (actual > expected)
        return fail(errc_t::corrupt, "object longer than expected");
    return {};
}

// Only a validated header may determine the length. In particular, a truncated
// body must report short_object, not a digest mismatch.
result_t<std::vector<std::byte>>
read_object(object_store_t &store, immutable_kind_t kind, std::string_view id, std::uint64_t ceiling,
            auto expected_size)
{
    auto expected_id = parse_hex64(id);
    if (!expected_id)
        return std::unexpected(std::move(expected_id.error()));
    auto bytes = store.get_immutable(kind, id, ceiling);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    auto size = expected_size(bytes_t(*bytes));
    if (!size)
        return std::unexpected(std::move(size.error()));
    if (auto checked = check_size(bytes->size(), *size); !checked)
        return std::unexpected(std::move(checked.error()));
    auto digest = sha256(*bytes);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    if (*digest != *expected_id)
        return fail(errc_t::corrupt, "immutable object digest mismatch");
    return bytes;
}

template <std::unsigned_integral T>
T
read_le(bytes_t bytes, std::size_t offset = 0)
{
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= std::to_integer<T>(bytes[offset + i]) << (8 * i);
    return value;
}

// The node and commit codecs decode complete records, including the body.
// Check only the fixed headers here, before the whole-object SHA-256 pass.
bool
valid_header(bytes_t header, std::string_view magic)
{
    const auto end = header.size() - 4;
    return std::memcmp(header.data(), magic.data(), magic.size()) == 0 &&
           crc32c(header.first(end)) == read_le<std::uint32_t>(header, end) &&
           read_le<std::uint16_t>(header, 8) == k_format_version_v1;
}

bool
zero_padding(bytes_t bytes)
{
    return std::ranges::all_of(bytes, [](std::byte b) { return b == std::byte{}; });
}

result_t<std::size_t>
node_size(bytes_t bytes)
{
    if (bytes.size() < k_node_header_bytes)
        return fail(errc_t::short_object, "short node header");
    const auto header = bytes.first(k_node_header_bytes);
    if (!valid_header(header, "H5OSNOD1") || std::to_integer<unsigned>(header[10]) >= k_max_tree_height ||
        header[11] != std::byte{1} || read_le<std::uint16_t>(header, 12) != k_node_fanout_m1 ||
        !zero_padding(header.subspan(14, 14)))
        return fail(errc_t::corrupt, "invalid node header");
    return k_node_total_bytes_m1;
}

result_t<std::size_t>
commit_size(bytes_t bytes)
{
    if (bytes.size() < k_commit_header_bytes)
        return fail(errc_t::short_object, "short commit header");
    const auto header = bytes.first(k_commit_header_bytes);
    if (!valid_header(header, "H5OSCOM1"))
        return fail(errc_t::corrupt, "invalid commit header");
    constexpr auto known_flags = k_commit_has_parent | k_commit_has_base | k_commit_has_base_digest;
    const auto     log2        = std::to_integer<unsigned>(header[10]);
    const auto     flags       = read_le<std::uint32_t>(header, 12);
    const auto     var_bytes   = read_le<std::uint32_t>(header, 156);
    if (log2 < k_min_page_log2 || log2 > k_max_page_log2 ||
        std::to_integer<unsigned>(header[11]) > k_max_tree_height || (flags & ~known_flags) ||
        !zero_padding(header.subspan(160, 12)) || read_le<std::uint32_t>(header, 152) != 0 ||
        var_bytes < k_min_commit_var_bytes || var_bytes > k_max_commit_var_bytes)
        return fail(errc_t::corrupt, "invalid commit header fields");
    return k_commit_header_bytes + var_bytes + k_commit_crc_bytes;
}

std::uint64_t
pack_size(const pack_header_t &header)
{
    return k_pack_header_bytes + header.page_count * ((1ULL << header.page_log2) + 4);
}

result_t<pack_header_t>
read_header(object_store_t &store, std::string_view id, pack_header_cache_t *cache)
{
    std::string key;
    if (cache) {
        key = id;
        if (auto it = cache->by_pack_id.find(key); it != cache->by_pack_id.end())
            return it->second;
    }
    std::array<std::byte, k_pack_header_bytes> bytes;
    if (auto read = store.get_immutable_range(immutable_kind_t::pack, id, 0, bytes); !read)
        return std::unexpected(std::move(read.error()));
    auto header = decode_pack_header(bytes);
    if (header && cache)
        cache->by_pack_id.emplace(std::move(key), *header);
    return header;
}

write_ref_result_t
pre_cas(error_t error)
{
    return {cas_outcome_t::failed_pre_cas, error.code, {}, {}, std::move(error.message)};
}

write_ref_result_t
write_ref(object_store_t &store, std::string_view branch, const ref_head_t &head, const ref_condition_t &cond)
{
    auto bytes = encode_ref(head);
    if (!bytes)
        return pre_cas(std::move(bytes.error()));
    auto result = store.put_ref(branch, *bytes, cond);
    return {result.outcome, result.err, head, std::move(result.version_token), std::move(result.message)};
}

// A second range read after hashing could observe a different unversioned file.
result_t<sha256_t>
hash_and_capture(object_store_t &store, const external_ref_t &ext, std::uint64_t size, std::uint64_t offset,
                 std::span<std::byte> captured)
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const EVP_MD                                           *md = EVP_sha256();
    if (!ctx || !md || EVP_DigestInit_ex(ctx.get(), md, nullptr) != 1)
        return fail(errc_t::io_error, "cannot initialize base SHA-256");

    constexpr std::uint64_t chunk_size = 256 * 1024;
    std::vector<std::byte>  buffer(std::min(size, chunk_size));
    const std::uint64_t     end = offset + captured.size();
    for (std::uint64_t pos = 0; pos < size;) {
        auto chunk = std::span(buffer).first(std::min(size - pos, chunk_size));
        if (auto read = store.get_external_range(ext, pos, chunk); !read)
            return std::unexpected(std::move(read.error()));
        if (EVP_DigestUpdate(ctx.get(), chunk.data(), chunk.size()) != 1)
            return fail(errc_t::io_error, "cannot update base SHA-256");
        const auto first = std::max(pos, offset);
        const auto last  = std::min<std::uint64_t>(pos + chunk.size(), end);
        if (first < last)
            std::ranges::copy(chunk.subspan(first - pos, last - first),
                              captured.subspan(first - offset).begin());
        pos += chunk.size();
    }
    sha256_t     digest{};
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest.data(), &length) != 1 || length != digest.size())
        return fail(errc_t::io_error, "cannot finalize base SHA-256");
    return digest;
}

} // namespace

result_t<write_object_result_t>
write_pack(object_store_t &store, std::uint8_t page_log2, bytes_t contiguous_pages)
{
    return write_object(store, immutable_kind_t::pack, encode_pack(page_log2, contiguous_pages));
}

result_t<pack_object_t>
read_pack(object_store_t &store, std::string_view pack_id_hex)
{
    pack_header_t header;
    auto          expected_size = [&](bytes_t bytes) -> result_t<std::uint64_t> {
        auto decoded = decode_pack_header(bytes);
        if (!decoded)
            return std::unexpected(std::move(decoded.error()));
        header = *decoded;
        return pack_size(header);
    };
    auto bytes = read_object(store, immutable_kind_t::pack, pack_id_hex, k_max_pack_bytes, expected_size);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    const auto stride = std::size_t{1} << header.page_log2;
    const auto table  = k_pack_header_bytes + header.page_count * stride;
    const auto data   = bytes_t(*bytes);
    for (std::size_t i = 0; i < header.page_count; ++i) {
        auto page = data.subspan(k_pack_header_bytes + i * stride, stride);
        if (crc32c(page) != read_le<std::uint32_t>(data, table + 4 * i))
            return fail(errc_t::corrupt, "pack page checksum mismatch");
    }
    // Reuse the bounded read allocation rather than allocating another full pack.
    bytes->resize(table);
    bytes->erase(bytes->begin(), bytes->begin() + k_pack_header_bytes);
    return pack_object_t{header, std::move(*bytes)};
}

result_t<void>
read_pack_page(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
               std::size_t page_size, std::span<std::byte> out, pack_header_cache_t *hdr_cache)
{
    if (auto valid = validate_object_id(pack_id_hex); !valid)
        return valid;
    if (!std::has_single_bit(page_size) || page_size < (1ULL << k_min_page_log2) ||
        page_size > (1ULL << k_max_page_log2) || out.size() != page_size)
        return fail(errc_t::invalid_argument, "invalid page or output size");

    auto header = read_header(store, pack_id_hex, hdr_cache);
    if (!header)
        return std::unexpected(std::move(header.error()));
    constexpr auto kind = immutable_kind_t::pack;
    auto           meta = store.stat_immutable(kind, pack_id_hex);
    if (!meta)
        return std::unexpected(std::move(meta.error()));
    // The public cache can also be populated by callers. Guard the shift and product.
    if (header->page_log2 < k_min_page_log2 || header->page_log2 > k_max_page_log2 ||
        header->page_count == 0 || header->page_count > (k_max_pack_payload_bytes >> header->page_log2))
        return fail(errc_t::corrupt, "invalid cached pack geometry");
    if (auto checked = check_size(meta->size, pack_size(*header)); !checked)
        return checked;
    if ((1ULL << header->page_log2) != page_size)
        return fail(errc_t::corrupt, "pack page size mismatch");
    if (byte_offset < k_pack_header_bytes || (byte_offset - k_pack_header_bytes) % page_size != 0)
        return fail(errc_t::corrupt, "misaligned pack page offset");
    const auto index = (byte_offset - k_pack_header_bytes) / page_size;
    if (index >= header->page_count)
        return fail(errc_t::corrupt, "pack page index out of range");

    std::vector<std::byte>   page(page_size);
    std::array<std::byte, 4> crc;
    const auto crc_offset = k_pack_header_bytes + std::uint64_t{header->page_count} * page_size + 4 * index;
    if (auto read = store.get_immutable_range(kind, pack_id_hex, byte_offset, page); !read)
        return read;
    if (auto read = store.get_immutable_range(kind, pack_id_hex, crc_offset, crc); !read)
        return read;
    if (crc32c(page) != read_le<std::uint32_t>(crc))
        return fail(errc_t::corrupt, "pack page checksum mismatch");
    std::ranges::copy(page, out.begin());
    return {};
}

result_t<write_object_result_t>
write_node(object_store_t &store, const node_t &node)
{
    return write_object(store, immutable_kind_t::node, encode_node(node));
}

result_t<node_t>
read_node(object_store_t &store, std::string_view node_id_hex)
{
    auto bytes = read_object(store, immutable_kind_t::node, node_id_hex, k_max_node_bytes, node_size);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    return decode_node(*bytes);
}

result_t<write_object_result_t>
write_commit(object_store_t &store, const commit_t &commit)
{
    return write_object(store, immutable_kind_t::commit, encode_commit(commit));
}

result_t<commit_t>
read_commit(object_store_t &store, std::string_view commit_id_hex)
{
    auto bytes = read_object(store, immutable_kind_t::commit, commit_id_hex, k_max_commit_bytes, commit_size);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    return decode_commit(*bytes);
}

result_t<loaded_ref_t>
read_ref(object_store_t &store, std::string_view branch)
{
    if (auto valid = validate_branch_name(branch); !valid)
        return std::unexpected(std::move(valid.error()));
    auto raw = store.get_ref(branch);
    if (!raw)
        return std::unexpected(std::move(raw.error()));
    if (raw->version_token.empty())
        return fail(errc_t::corrupt, "missing ref version token");
    auto head = decode_ref(raw->body);
    if (!head)
        return std::unexpected(std::move(head.error()));
    return loaded_ref_t{*head, std::move(raw->version_token)};
}

write_ref_result_t
create_ref(object_store_t &store, std::string_view branch, const sha256_t &tip_commit_id)
{
    if (auto valid = validate_branch_name(branch); !valid)
        return pre_cas(std::move(valid.error()));
    auto generation = mint_id128();
    if (!generation)
        return pre_cas(std::move(generation.error()));
    auto incarnation = mint_id128();
    if (!incarnation)
        return pre_cas(std::move(incarnation.error()));
    return write_ref(store, branch, {tip_commit_id, *generation, *incarnation}, if_none_match_star_t{});
}

write_ref_result_t
advance_ref(object_store_t &store, std::string_view branch, const loaded_ref_t &prior,
            const sha256_t &new_tip_commit_id)
{
    if (auto valid = validate_branch_name(branch); !valid)
        return pre_cas(std::move(valid.error()));
    if (is_all_zero(prior.head.incarnation) || prior.version_token.empty())
        return pre_cas({errc_t::invalid_argument, "invalid prior incarnation or token"});
    auto generation = mint_id128();
    while (generation && *generation == prior.head.generation)
        generation = mint_id128();
    if (!generation)
        return pre_cas(std::move(generation.error()));
    return write_ref(store, branch, {new_tip_commit_id, *generation, prior.head.incarnation},
                     if_match_t{prior.version_token});
}

result_t<void>
read_base_range(object_store_t &store, const commit_base_binding_t &binding, std::uint64_t offset,
                std::span<std::byte> out, base_verify_t verify, base_verify_state_t *verify_state)
{
    if (auto valid = validate_external_key(binding.key); !valid)
        return valid;
    if (binding.sha256 && is_all_zero(*binding.sha256))
        return fail(errc_t::invalid_argument, "zero base digest");
    if (out.size() > std::numeric_limits<std::uint64_t>::max() - offset)
        return fail(errc_t::invalid_argument, "base range overflow");
    const external_ref_t ext{binding.key, binding.version};
    auto                 meta = store.stat_external(ext);
    if (!meta)
        return std::unexpected(std::move(meta.error()));
    if (auto checked = check_size(meta->size, binding.size); !checked)
        return checked;
    if (offset > binding.size || out.size() > binding.size - offset)
        return fail(errc_t::short_object, "range exceeds bound base size");

    std::vector<std::byte> scratch(out.size());
    const bool             check_digest = verify == base_verify_t::on && binding.sha256.has_value();
    if (!check_digest || binding.version.empty() || !store.capabilities().supports_external_versions)
        verify_state = nullptr;
    const bool cached = verify_state && verify_state->digest_verified && verify_state->key == binding.key &&
                        verify_state->version == binding.version && verify_state->size == binding.size &&
                        verify_state->sha256 == *binding.sha256;
    if (check_digest && !cached) {
        auto digest = hash_and_capture(store, ext, binding.size, offset, scratch);
        if (!digest)
            return std::unexpected(std::move(digest.error()));
        if (*digest != *binding.sha256) {
            if (verify_state)
                verify_state->digest_verified = false;
            return fail(errc_t::corrupt, "base digest mismatch");
        }
        if (verify_state)
            *verify_state = {true, binding.key, binding.version, binding.size, *digest};
    }
    else if (auto read = store.get_external_range(ext, offset, scratch); !read)
        return read;
    std::ranges::copy(scratch, out.begin());
    return {};
}

} // namespace objstore
