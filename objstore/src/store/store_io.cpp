#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#ifdef OBJSTORE_WITH_S3
#include <future>
#endif
#include <limits>
#include <memory>
#include <utility>

#include <openssl/evp.h>

#include "format_internal.hpp"
#ifdef OBJSTORE_LIVE_S3_SLOTS
#include "node_bundle.hpp"
#endif
#include "objstore/store_io.hpp"
#include "head_trace.hpp"
#include "pack_read_policy.hpp"
#include "scoped_gap.hpp"
#ifdef OBJSTORE_WITH_S3
#include "objstore/s3_store.hpp"
#include "s3_transport.hpp"
#endif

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
    return write_object_result_t{*digest, std::move(id), std::move(*receipt), encoded->size()};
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

std::uint64_t
pack_size(const pack_header_t &header)
{
    return k_pack_header_bytes + header.page_count * ((1ULL << header.page_log2) + 4);
}

result_t<void>
pack_range(object_store_t &store, std::string_view id, std::optional<std::uint64_t> checked_size,
           std::uint64_t offset, std::span<std::byte> out)
{
    if (checked_size)
        return store.get_checked_pack_range(id, *checked_size, offset, out);
    return store.get_immutable_range(immutable_kind_t::pack, id, offset, out);
}

result_t<void>
read_pack_ranges(object_store_t &store, std::string_view id, std::optional<std::uint64_t> checked_size,
                 std::uint64_t offset, std::span<std::byte> payload, std::uint64_t crc_offset,
                 std::span<std::byte> crcs)
{
    auto read_crc = [&] { return pack_range(store, id, checked_size, crc_offset, crcs); };
#ifdef OBJSTORE_WITH_S3
    const auto sink = m7_s3::current_http_sink();
    if (sink.parallel_ranges && dynamic_cast<s3_store_t *>(&store)) {
        std::future<result_t<void>> job;
        try {
            job = std::async(std::launch::async, [&, sink] {
                struct restore_sink_t {
                    m7_s3::http_sink_t previous;
                    ~restore_sink_t()
                    {
                        m7_s3::set_http_sink(previous);
                    }
                } restore{m7_s3::set_http_sink({sink.admit, sink.record, sink.user})};
                return read_crc();
            });
        }
        catch (...) {
            // Only a failed launch leaves both ranges safe to read serially.
        }
        if (job.valid()) {
            try {
                auto data = pack_range(store, id, checked_size, offset, payload);
                auto crc  = job.get();
                return data ? std::move(crc) : std::move(data);
            }
            catch (...) {
                return fail(errc_t::io_error, "parallel pack range read failed");
            }
        }
    }
#endif
    if (auto data = pack_range(store, id, checked_size, offset, payload); !data)
        return data;
    return read_crc();
}

result_t<pack_header_t>
read_header(object_store_t &store, std::string_view id, pack_header_cache_t *cache,
            std::optional<std::uint64_t> checked_size, [[maybe_unused]] std::span<std::byte> &prefix)
{
    std::string key;
    if (cache) {
        key = id;
        if (auto it = cache->by_pack_id.find(key); it != cache->by_pack_id.end())
            return it->second;
    }
    std::array<std::byte, k_pack_header_bytes> bytes;
    std::optional<std::uint64_t>               observed;
#ifdef OBJSTORE_WITH_S3
    auto *s3 = dynamic_cast<s3_store_t *>(&store);
    if (!checked_size && cache && cache->reuse_page_stat && s3 &&
        pack_read_policy::checks_direct_s3_pack_size(*s3)) {
        // For a run starting at page zero, include its payload with the cold header. The
        // caller still checks the decoded geometry, range total and every CRC before admission.
        std::vector<std::byte> joined;
        if (!prefix.empty())
            joined.resize(k_pack_header_bytes + prefix.size());
        auto total =
            s3->get_pack_prefix(id, joined.empty() ? std::span<std::byte>(bytes) : std::span(joined));
        if (!total)
            return std::unexpected(std::move(total.error()));
        if (!joined.empty()) {
            std::ranges::copy_n(joined.begin(), bytes.size(), bytes.begin());
            std::ranges::copy(std::span(joined).subspan(bytes.size()), prefix.begin());
            prefix = {}; // No further payload GET needed.
        }
        observed = *total;
    }
    else
#endif
        if (auto read = pack_range(store, id, checked_size, 0, bytes); !read)
        return std::unexpected(std::move(read.error()));
    auto header = decode_pack_header(bytes);
    if (header && observed) {
        if (auto checked = check_size(*observed, pack_size(*header)); !checked)
            return std::unexpected(std::move(checked.error()));
    }
    if (header && cache)
        cache->by_pack_id.emplace(std::move(key), *header);
    return header;
}

write_ref_result_t
pre_cas(error_t error)
{
    return {cas_outcome_t::failed_pre_cas, error.code, {}, {}, std::move(error.message)};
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

namespace {
result_t<void>
verify_pack_pages(bytes_t data, const pack_header_t &header)
{
    const auto stride = std::size_t{1} << header.page_log2;
    const auto table  = k_pack_header_bytes + header.page_count * stride;
    for (std::size_t i = 0; i < header.page_count; ++i) {
        auto page = data.subspan(k_pack_header_bytes + i * stride, stride);
        if (crc32c(page) != read_le<std::uint32_t>(data, table + 4 * i))
            return fail(errc_t::corrupt, "pack page checksum mismatch");
    }
    return {};
}
} // namespace

result_t<bool>
prefetch_complete_pack(object_store_t &store, const sha256_t &pack, std::size_t page_size,
                       std::span<std::byte> out, pack_header_cache_t &headers)
{
    // A page multiple of at most one prefetch chunk: the whole padded payload of one complete pack.
    if (out.empty() || out.size() > k_prefetch_payload_bytes || !std::has_single_bit(page_size) ||
        page_size < (1ULL << k_min_page_log2) || page_size > (1ULL << k_max_page_log2) ||
        out.size() % page_size != 0)
        return fail(errc_t::invalid_argument, "invalid prefetch geometry");
    const auto             count = out.size() / page_size;
    const auto             total = k_pack_header_bytes + out.size() + 4 * count;
    const auto             id    = format_hex64(pack);
    std::vector<std::byte> bytes;
    std::uint64_t          observed = total;
#ifdef OBJSTORE_WITH_S3
    auto *s3 = dynamic_cast<s3_store_t *>(&store);
    if (out.size() < k_prefetch_payload_bytes && s3 && pack_read_policy::checks_direct_s3_pack_size(*s3)) {
        bytes.resize(total);
        auto size = s3->get_pack_prefix(id, bytes);
        if (!size)
            return std::unexpected(std::move(size.error()));
        observed = *size;
    }
    else
#endif
    {
        OBJSTORE_HT_STAT(OBJSTORE_HT_NO_IDS, "prefetch_stat", id, total);
        auto meta = store.stat_immutable(immutable_kind_t::pack, id);
        if (!meta)
            return std::unexpected(std::move(meta.error()));
        if (meta->size != total)
            return false;
        bytes.resize(total);
        if (auto read = store.get_checked_pack_range(id, total, 0, bytes); !read)
            return std::unexpected(std::move(read.error()));
    }
    auto header = decode_pack_header(bytes);
    if (!header)
        return std::unexpected(std::move(header.error()));
    // A prefix is not a complete object. Only independently confirmed larger geometry
    // can fall back to ordinary slice reads; a false range total is a hard error.
    if (observed > total) {
        if (observed != pack_size(*header))
            return fail(errc_t::corrupt, "S3 Content-Range mismatch");
        return false;
    }
    if (auto checked = check_size(total, pack_size(*header)); !checked)
        return std::unexpected(std::move(checked.error()));
    if ((1ULL << header->page_log2) != page_size || header->page_count != count)
        return fail(errc_t::corrupt, "prefetch pack geometry mismatch");
    auto digest = sha256(bytes);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    if (*digest != pack)
        return fail(errc_t::corrupt, "immutable object digest mismatch");
    if (auto verified = verify_pack_pages(bytes, *header); !verified)
        return std::unexpected(std::move(verified.error()));
    headers.by_pack_id.insert_or_assign(id, *header);
    std::ranges::copy(bytes_t(bytes).subspan(k_pack_header_bytes, out.size()), out.begin());
    return true;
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
    if (auto verified = verify_pack_pages(*bytes, header); !verified)
        return std::unexpected(std::move(verified.error()));
    // Reuse the bounded read allocation rather than allocating another full pack.
    bytes->resize(table);
    bytes->erase(bytes->begin(), bytes->begin() + k_pack_header_bytes);
    return pack_object_t{header, std::move(*bytes)};
}

namespace {

// Everything about a slice that a decoded header can prove without touching the store.
// The public cache can also be populated by callers. Guard the shift and product.
result_t<void>
check_header_range(const pack_header_t &header, std::uint64_t byte_offset, std::size_t page_size,
                   std::size_t required_pages)
{
    if (header.page_log2 < k_min_page_log2 || header.page_log2 > k_max_page_log2 || header.page_count == 0 ||
        header.page_count > (k_max_pack_payload_bytes >> header.page_log2))
        return fail(errc_t::corrupt, "invalid cached pack geometry");
    if ((1ULL << header.page_log2) != page_size)
        return fail(errc_t::corrupt, "pack page size mismatch");
    if (byte_offset < k_pack_header_bytes || (byte_offset - k_pack_header_bytes) % page_size != 0)
        return fail(errc_t::corrupt, "misaligned pack page offset");
    const auto index = (byte_offset - k_pack_header_bytes) / page_size;
    if (index >= header.page_count || required_pages > header.page_count - index)
        return fail(errc_t::corrupt, "pack page range outside payload");
    return {};
}

// Only page readers request a range total: they must pass it to every nonempty GET.
result_t<pack_header_t>
prepare_pack_range(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
                   std::size_t page_size, std::size_t required_pages, pack_header_cache_t *hdr_cache,
                   std::optional<std::uint64_t> *range_total, std::span<std::byte> &prefix,
                   const leaf_pack_t *leaf_pack = nullptr, bool reuse_validation = false)
{
    if (auto valid = validate_object_id(pack_id_hex); !valid)
        return std::unexpected(std::move(valid.error()));
    if (!std::has_single_bit(page_size) || page_size < (1ULL << k_min_page_log2) ||
        page_size > (1ULL << k_max_page_log2) || !required_pages)
        return fail(errc_t::invalid_argument, "invalid page size or count");

    if (leaf_pack) {
        const auto &header = leaf_pack->header;
        if (auto local = check_header_range(header, byte_offset, page_size, required_pages); !local)
            return std::unexpected(std::move(local.error()));
        if (format_hex64(leaf_pack->id) != pack_id_hex || leaf_pack->crcs.size() != 4 * header.page_count)
            return fail(errc_t::corrupt, "invalid compact pack binding");
        if (reuse_validation)
            return header;
    }
    const bool reuse        = leaf_pack || (hdr_cache && hdr_cache->reuse_page_stat);
    bool       check_on_get = false;
#ifdef OBJSTORE_WITH_S3
    // The generic checked-range fallback does not verify Content-Range. Require direct S3.
    if (range_total && reuse) {
        const auto *s3 = dynamic_cast<const s3_store_t *>(&store);
        check_on_get   = s3 && pack_read_policy::checks_direct_s3_pack_size(*s3);
    }
#endif
    // Share this access's stat even with a cold header GET. Keep header-first
    // error ordering for ordinary reads.
    std::optional<std::uint64_t> size;
    if (reuse && !check_on_get) {
        OBJSTORE_HT_STAT(OBJSTORE_HT_NO_IDS, "reuse_stat", pack_id_hex, OBJSTORE_HT_NONE);
        auto meta = store.stat_immutable(immutable_kind_t::pack, pack_id_hex);
        if (!meta)
            return std::unexpected(std::move(meta.error()));
        size = meta->size;
    }
    result_t<pack_header_t> header = leaf_pack ? result_t<pack_header_t>{leaf_pack->header}
                                               : read_header(store, pack_id_hex, hdr_cache, size, prefix);
    if (!header)
        return std::unexpected(std::move(header.error()));
    if (!reuse) {
        OBJSTORE_HT_STAT(OBJSTORE_HT_NO_IDS, "post_header_stat", pack_id_hex, pack_size(*header));
        auto meta = store.stat_immutable(immutable_kind_t::pack, pack_id_hex);
        if (!meta)
            return std::unexpected(std::move(meta.error()));
        size = meta->size;
    }
    if (header->page_log2 < k_min_page_log2 || header->page_log2 > k_max_page_log2 ||
        header->page_count == 0 || header->page_count > (k_max_pack_payload_bytes >> header->page_log2))
        return fail(errc_t::corrupt, "invalid cached pack geometry");
    const auto expected_size = pack_size(*header);
    if (size) {
        if (auto checked = check_size(*size, expected_size); !checked)
            return std::unexpected(std::move(checked.error()));
    }
    if (auto local = check_header_range(*header, byte_offset, page_size, required_pages); !local)
        return std::unexpected(std::move(local.error()));
    if (range_total && reuse)
        *range_total = expected_size;
    return header;
}

} // namespace

result_t<pack_header_t>
check_pack_range(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
                 std::size_t page_size, std::size_t required_pages, pack_header_cache_t *hdr_cache)
{
    std::span<std::byte> prefix;
    return prepare_pack_range(store, pack_id_hex, byte_offset, page_size, required_pages, hdr_cache, nullptr,
                              prefix);
}

result_t<pack_header_t>
check_warm_pack_range(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
                      std::size_t page_size, std::size_t required_pages, pack_header_cache_t &hdr_cache,
                      bool reuse_validation, const leaf_pack_t *leaf_pack)
{
    if (leaf_pack) {
        std::span<std::byte> prefix;
        return prepare_pack_range(store, pack_id_hex, byte_offset, page_size, required_pages, nullptr,
                                  nullptr, prefix, leaf_pack, reuse_validation);
    }
    if (reuse_validation) {
        if (auto valid = validate_object_id(pack_id_hex); !valid)
            return std::unexpected(std::move(valid.error()));
        if (!std::has_single_bit(page_size) || page_size < (1ULL << k_min_page_log2) ||
            page_size > (1ULL << k_max_page_log2) || !required_pages)
            return fail(errc_t::invalid_argument, "invalid page size or count");
        // A verified fill always leaves its header behind. Without one, fall back to a full check.
        if (const auto it = hdr_cache.by_pack_id.find(std::string(pack_id_hex));
            it != hdr_cache.by_pack_id.end()) {
            if (auto local = check_header_range(it->second, byte_offset, page_size, required_pages); !local)
                return std::unexpected(std::move(local.error()));
            return it->second;
        }
    }
    return check_pack_range(store, pack_id_hex, byte_offset, page_size, required_pages, &hdr_cache);
}

result_t<void>
read_pack_page(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
               std::size_t page_size, std::span<std::byte> out, pack_header_cache_t *hdr_cache,
               std::size_t required_pages, const leaf_pack_t *leaf_pack)
{
    if (out.size() != page_size || page_size > (1ULL << k_max_page_log2))
        return fail(errc_t::invalid_argument, "invalid output size");
    std::vector<std::byte> page(page_size);
    if (auto read = read_pack_pages(store, pack_id_hex, byte_offset, page_size, 1, page, hdr_cache,
                                    required_pages, leaf_pack);
        !read)
        return read;
    std::ranges::copy(page, out.begin());
    return {};
}

std::span<const std::byte>
pack_header_cache_t::find_crc(std::string_view id)
{
    auto it = std::ranges::find_if(crc_tables, [&](const auto &entry) { return entry.first == id; });
    if (it == crc_tables.end())
        return {};
    crc_tables.splice(crc_tables.begin(), crc_tables, it);
    return it->second;
}

void
pack_header_cache_t::save_crc(std::string_view id, std::vector<std::byte> table)
{
    if (table.empty() || table.size() > max_crc_table)
        return;
    // The key may view an entry that this call drops, so own it first. Drop any older copy of the same
    // pack, then evict from the cold end until both budgets hold.
    std::string key(id);
    crc_tables.remove_if([&](const auto &entry) { return entry.first == key; });
    std::size_t total = 0;
    for (const auto &entry : crc_tables)
        total += entry.second.size();
    while (!crc_tables.empty() &&
           (crc_tables.size() >= max_crc_packs || total + table.size() > max_crc_bytes)) {
        total -= crc_tables.back().second.size();
        crc_tables.pop_back();
    }
    crc_tables.emplace_front(std::move(key), std::move(table));
}

void
pack_header_cache_t::forget_pack(const std::string &id)
{
    by_pack_id.erase(id);
    crc_tables.remove_if([&](const auto &entry) { return entry.first == id; });
}

result_t<void>
read_staged_gap(object_store_t &store, std::string_view id, std::uint64_t offset, std::size_t page_size,
                std::span<std::byte> out, const leaf_pack_t &pack, std::size_t gap)
{
    if (!page_size || page_size > 4096 || out.size() > 64 * 1024 || out.size() % page_size || !gap ||
        gap >= out.size() / page_size || gap + 1 == out.size() / page_size)
        return fail(errc_t::invalid_argument, "invalid staged gap");
    const auto                   count = out.size() / page_size;
    std::optional<std::uint64_t> total;
    std::span<std::byte>         prefix;
    auto header = prepare_pack_range(store, id, offset, page_size, count, nullptr, &total, prefix, &pack);
    if (!header)
        return std::unexpected(std::move(header.error()));
    if (auto read = pack_range(store, id, total, offset, out); !read)
        return read;
    const auto index = (offset - k_pack_header_bytes) / page_size;
    for (std::size_t i = 0; i < count; ++i) {
        auto page = out.subspan(i * page_size, page_size);
        if (i == gap)
            std::ranges::fill(page, std::byte{});
        else if (crc32c(page) != read_le<std::uint32_t>(pack.crcs, 4 * (index + i)))
            return fail(errc_t::corrupt, "pack page checksum mismatch");
    }
    return {};
}

result_t<void>
read_pack_pages(object_store_t &store, std::string_view pack_id_hex, std::uint64_t byte_offset,
                std::size_t page_size, std::size_t count, std::span<std::byte> out,
                pack_header_cache_t *hdr_cache, std::size_t required_pages, const leaf_pack_t *leaf_pack)
{
    if (!count || !page_size || !required_pages ||
        count > std::numeric_limits<std::size_t>::max() / page_size || out.size() != count * page_size)
        return fail(errc_t::invalid_argument, "invalid output size or page count");
    std::optional<std::uint64_t> checked_size;
    auto       prefix  = hdr_cache && hdr_cache->join_prefix && byte_offset == k_pack_header_bytes &&
                          out.size() <= k_prefetch_payload_bytes
                             ? out
                             : std::span<std::byte>{};
    const bool joining = !prefix.empty();
    auto       header =
        prepare_pack_range(store, pack_id_hex, byte_offset, page_size, std::max(required_pages, count),
                           hdr_cache, &checked_size, prefix, leaf_pack);
    const bool joined = joining && prefix.empty();
    if (!header)
        return std::unexpected(std::move(header.error()));

    const auto index = (byte_offset - k_pack_header_bytes) / page_size;

    const auto table = k_pack_header_bytes + std::uint64_t{header->page_count} * page_size;
    bool       reuse = false;
    bool merge = false; // Range totals are confirmed by every GET, so one GET may span payload and table.
#ifdef OBJSTORE_WITH_S3
    const auto *s3 = dynamic_cast<const s3_store_t *>(&store);
    merge          = checked_size && s3 && pack_read_policy::checks_direct_s3_pack_size(*s3);
    reuse          = merge && hdr_cache && hdr_cache->reuse_crc &&
            header->page_count <= pack_header_cache_t::max_crc_table / 4;
#endif
    const auto             cached = leaf_pack ? bytes_t(leaf_pack->crcs)
                                    : reuse   ? hdr_cache->find_crc(pack_id_hex)
                                              : bytes_t{};
    const bool             hit    = cached.size() == 4 * header->page_count;
    std::vector<std::byte> fetched;
    bytes_t                crcs;
    if (hit) {
        if (!joined) {
            if (auto read = pack_range(store, pack_id_hex, checked_size, byte_offset, out); !read)
                return read;
        }
        crcs = cached.subspan(4 * index);
    }
    else {
        fetched.resize(4 * (reuse ? header->page_count : count));
        const auto crc_offset = reuse ? table : table + 4 * index;
        // A payload that ends exactly where the needed table bytes begin is one contiguous range. Never
        // bridge a gap: that would fetch bytes nobody asked for.
        if (merge && !joined && crc_offset == byte_offset + out.size()) {
            std::vector<std::byte> run(out.size() + fetched.size());
            if (auto read = pack_range(store, pack_id_hex, checked_size, byte_offset, run); !read)
                return read;
            std::ranges::copy(bytes_t(run).first(out.size()), out.begin());
            std::ranges::copy(bytes_t(run).subspan(out.size()), fetched.begin());
        }
        else {
            auto read = joined ? pack_range(store, pack_id_hex, checked_size, crc_offset, fetched)
                               : read_pack_ranges(store, pack_id_hex, checked_size, byte_offset, out,
                                                  crc_offset, fetched);
            if (!read)
                return read;
        }
        crcs = bytes_t(fetched).subspan(reuse ? 4 * index : 0);
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (crc32c(out.subspan(i * page_size, page_size)) != read_le<std::uint32_t>(crcs, 4 * i)) {
            if (hit && !leaf_pack)
                hdr_cache->forget_pack(std::string(pack_id_hex));
            return fail(errc_t::corrupt, "pack page checksum mismatch");
        }
    }
    if (reuse && !hit)
        hdr_cache->save_crc(pack_id_hex, std::move(fetched));
    return {};
}

#ifdef OBJSTORE_LIVE_S3_SLOTS
result_t<write_object_result_t>
write_bundle(object_store_t &store, const node_bundle_t &bundle)
{
    const auto *provider = dynamic_cast<const bundle_store_t *>(&store);
    if (!provider || !provider->uses_bundle() || !provider->bundle_readback())
        return fail(errc_t::unsupported, "bundle requires objperf loopback with full readback");
    return write_object(store, immutable_kind_t::node, encode_bundle(bundle));
}

result_t<node_bundle_t>
read_bundle(object_store_t &store, const sha256_t &id)
{
    if (!uses_node_bundle(store))
        return fail(errc_t::unsupported, "bundle requires objperf loopback");
    // Authenticate the complete bounded envelope before invoking the decompressor.
    auto bytes = read_object(store, immutable_kind_t::node, format_hex64(id), k_max_node_bytes,
                             [](bytes_t body) -> result_t<std::size_t> {
                                 if (!valid_node_size(body.size()))
                                     return fail(errc_t::corrupt, "invalid bundle size");
                                 return body.size();
                             });
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    return decode_bundle(*bytes);
}
#endif

result_t<write_object_result_t>
write_dense_root(object_store_t &store, std::vector<std::byte> encoded)
{
    if (!format_detail::valid_dense_root(encoded))
        return fail(errc_t::invalid_argument, "invalid encoded dense root");
    return write_object(store, immutable_kind_t::node, std::move(encoded));
}

result_t<write_object_result_t>
write_scoped_leaf(object_store_t &store, const scoped_leaf_t &leaf)
{
    return write_object(store, immutable_kind_t::node, encode_scoped_leaf(leaf));
}

result_t<write_object_result_t>
write_node(object_store_t &store, const node_t &node)
{
    return write_object(store, immutable_kind_t::node, encode_node(node));
}

result_t<node_t>
read_node(object_store_t &store, std::string_view node_id_hex)
{
    return read_node_with_extents(store, node_id_hex, 0);
}

result_t<node_t>
read_node_with_extents(object_store_t &store, std::string_view node_id_hex, std::uint8_t page_log2)
{
    auto object = read_node_object(store, node_id_hex, page_log2);
    if (!object)
        return std::unexpected(std::move(object.error()));
    return std::move(object->node);
}

result_t<node_object_t>
read_node_object(object_store_t &store, std::string_view node_id_hex, std::uint8_t page_log2)
{
    auto bytes =
        read_object(store, immutable_kind_t::node, node_id_hex, k_max_node_bytes, format_detail::node_size);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    auto node = decode_node_with_extents(*bytes, page_log2);
    if (!node)
        return std::unexpected(std::move(node.error()));
    return node_object_t{std::move(*node), bytes->size()};
}

result_t<write_object_result_t>
write_commit(object_store_t &store, const commit_t &commit)
{
    return write_object(store, immutable_kind_t::commit,
                        commit.scoped ? encode_scoped_commit(commit) : encode_commit(commit));
}

result_t<commit_t>
read_commit(object_store_t &store, std::string_view commit_id_hex)
{
    auto bytes = read_object(store, immutable_kind_t::commit, commit_id_hex, k_max_commit_bytes,
                             format_detail::commit_size);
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

result_t<frozen_ref_request_t>
frozen_ref_request_t::restore(std::string_view branch, bytes_t body, const ref_condition_t &condition,
                              const std::optional<loaded_ref_t> &prior)
{
    if (auto valid = validate_branch_name(branch); !valid)
        return std::unexpected(std::move(valid.error()));
    auto head = decode_ref(body);
    if (!head)
        return std::unexpected(std::move(head.error()));
    if (const auto *match = std::get_if<if_match_t>(&condition)) {
        if (!prior || !encode_ref(prior->head) || match->expected_token.empty() ||
            match->expected_token != prior->version_token || head->incarnation != prior->head.incarnation ||
            head->generation == prior->head.generation)
            return fail(errc_t::invalid_argument, "inconsistent advance request");
    }
    else if (!std::holds_alternative<if_none_match_star_t>(condition) || prior)
        return fail(errc_t::invalid_argument, "inconsistent create request");

    frozen_ref_request_t request;
    request.branch_ = branch;
    std::ranges::copy(body, request.body_.begin());
    request.head_      = *head;
    request.condition_ = condition;
    request.prior_     = prior;
    return request;
}

result_t<frozen_ref_request_t>
prepare_create_ref(std::string_view branch, const sha256_t &tip)
{
    if (auto valid = validate_branch_name(branch); !valid)
        return std::unexpected(std::move(valid.error()));
    auto generation = mint_id128();
    if (!generation)
        return std::unexpected(std::move(generation.error()));
    auto incarnation = mint_id128();
    if (!incarnation)
        return std::unexpected(std::move(incarnation.error()));
    auto body = encode_ref({tip, *generation, *incarnation});
    if (!body)
        return std::unexpected(std::move(body.error()));
    return frozen_ref_request_t::restore(branch, *body, if_none_match_star_t{}, std::nullopt);
}

result_t<frozen_ref_request_t>
prepare_advance_ref(std::string_view branch, const loaded_ref_t &prior, const sha256_t &tip)
{
    if (auto valid = validate_branch_name(branch); !valid)
        return std::unexpected(std::move(valid.error()));
    auto generation = mint_id128();
    while (generation && *generation == prior.head.generation)
        generation = mint_id128();
    if (!generation)
        return std::unexpected(std::move(generation.error()));
    auto body = encode_ref({tip, *generation, prior.head.incarnation});
    if (!body)
        return std::unexpected(std::move(body.error()));
    return frozen_ref_request_t::restore(branch, *body, if_match_t{prior.version_token}, prior);
}

write_ref_result_t
submit_ref(object_store_t &store, const frozen_ref_request_t &request)
{
    auto result = store.put_ref(request.branch(), request.body(), request.condition());
    return {result.outcome, result.err, request.head(), std::move(result.version_token),
            std::move(result.message)};
}

write_ref_result_t
create_ref(object_store_t &store, std::string_view branch, const sha256_t &tip_commit_id)
{
    auto request = prepare_create_ref(branch, tip_commit_id);
    return request ? submit_ref(store, *request) : pre_cas(std::move(request.error()));
}

write_ref_result_t
advance_ref(object_store_t &store, std::string_view branch, const loaded_ref_t &prior,
            const sha256_t &new_tip_commit_id)
{
    auto request = prepare_advance_ref(branch, prior, new_tip_commit_id);
    return request ? submit_ref(store, *request) : pre_cas(std::move(request.error()));
}

result_t<void>
read_base_range(object_store_t &store, const commit_base_binding_t &binding, std::uint64_t offset,
                std::span<std::byte> out, base_verify_t verify, base_verify_state_t *verify_state)
{
    if (auto valid = validate_external_key(binding.key); !valid)
        return valid;
    if (!format_detail::valid_version_text(binding.version))
        return fail(errc_t::invalid_argument, "invalid external version");
    if (binding.sha256 && is_all_zero(*binding.sha256))
        return fail(errc_t::invalid_argument, "zero external digest");
    if (out.size() > std::numeric_limits<std::uint64_t>::max() - offset)
        return fail(errc_t::invalid_argument, "external range overflow");
    if (!binding.version.empty() && !store.capabilities().supports_external_versions)
        return fail(errc_t::unsupported, "external versions not supported");
    external_ref_t ext{binding.key, binding.version};
    auto           meta = store.stat_external(ext);
    if (!meta)
        return std::unexpected(std::move(meta.error()));
    if (meta->version != binding.version)
        return fail(errc_t::corrupt, "external version mismatch");
    if (auto checked = check_size(meta->size, binding.size); !checked)
        return checked;
    if (offset > binding.size || out.size() > binding.size - offset)
        return fail(errc_t::short_object, "range exceeds bound external size");

    ext.checked_size = meta->size;
    std::vector<std::byte> scratch(out.size());
    const bool             check_digest = verify == base_verify_t::on && binding.sha256.has_value();
    if (!check_digest || binding.version.empty())
        verify_state = nullptr;
    const bool cached = verify_state && verify_state->digest_verified && verify_state->store == &store &&
                        verify_state->key == binding.key && verify_state->version == binding.version &&
                        verify_state->size == binding.size && verify_state->sha256 == *binding.sha256;
    if (check_digest && !cached) {
        auto digest = hash_and_capture(store, ext, binding.size, offset, scratch);
        if (!digest)
            return std::unexpected(std::move(digest.error()));
        if (*digest != *binding.sha256) {
            if (verify_state)
                verify_state->digest_verified = false;
            return fail(errc_t::corrupt, "external digest mismatch");
        }
        if (verify_state)
            *verify_state = {true, binding.key, binding.version, binding.size, *digest, &store};
    }
    else if (auto read = store.get_external_range(ext, offset, scratch); !read)
        return read;
    std::ranges::copy(scratch, out.begin());
    return {};
}

} // namespace objstore
