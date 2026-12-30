#include <algorithm>
#include <bit>
#include <concepts>
#include <cstring>
#include <future>
#include <map>
#include <new>
#include <set>
#include <thread>
#include <string_view>
#include <utility>

#include "format_internal.hpp"
#include "objstore/format.hpp"
#include "objstore/object_store.hpp"

namespace objstore {
namespace {

using bytes_t  = std::span<const std::byte>;
using buffer_t = std::span<std::byte>;

constexpr std::string_view pack_magic   = "H5OSPAK1";
constexpr std::string_view node_magic   = "H5OSNOD1";
constexpr std::string_view commit_magic = "H5OSCOM1";
constexpr std::string_view ref_magic    = "H5OSREF1";

// A failed diagnostic allocation must not change the codec error code.
std::unexpected<error_t>
codec_error(errc_t code, const char *message) noexcept
{
    try {
        return std::unexpected(error_t{code, message});
    }
    catch (const std::bad_alloc &) {
        return std::unexpected(error_t{code, {}});
    }
}

// Callers establish the fixed record size (or remaining string length) first.
template <std::unsigned_integral T>
T
read_le(bytes_t bytes, std::size_t offset) noexcept
{
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= std::to_integer<T>(bytes[offset + i]) << (8 * i);
    return value;
}

template <std::unsigned_integral T>
void
write_le(buffer_t bytes, std::size_t offset, T value) noexcept
{
    for (std::size_t i = 0; i < sizeof(T); ++i)
        bytes[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

template <std::size_t N>
void
read_id(bytes_t bytes, std::size_t offset, std::array<std::uint8_t, N> &id) noexcept
{
    std::memcpy(id.data(), bytes.data() + offset, N);
}

template <std::size_t N>
void
write_id(buffer_t bytes, std::size_t offset, const std::array<std::uint8_t, N> &id) noexcept
{
    std::memcpy(bytes.data() + offset, id.data(), N);
}

bool
reserved_zero(bytes_t bytes) noexcept
{
    return std::ranges::all_of(bytes, [](std::byte b) { return b == std::byte{}; });
}

void
write_prefix(buffer_t bytes, std::string_view magic, std::uint16_t version = k_format_version_v1) noexcept
{
    std::memcpy(bytes.data(), magic.data(), magic.size());
    write_le(bytes, 8, version);
}

void
write_crc(buffer_t record) noexcept
{
    const auto offset = record.size() - 4;
    write_le(record, offset, crc32c(record.first(offset)));
}

bool
valid_crc(bytes_t record) noexcept
{
    const auto offset = record.size() - 4;
    return read_le<std::uint32_t>(record, offset) == crc32c(record.first(offset));
}

bool
valid_header(bytes_t header, std::string_view magic, std::uint16_t max_version = k_format_version_v1) noexcept
{
    const auto version = read_le<std::uint16_t>(header, 8);
    return std::memcmp(header.data(), magic.data(), magic.size()) == 0 && valid_crc(header) &&
           version >= k_format_version_v1 && version <= max_version;
}

bool
valid_page_log2(std::uint8_t log2) noexcept
{
    return log2 >= k_min_page_log2 && log2 <= k_max_page_log2;
}

constexpr std::byte dense_encoding{1};
constexpr std::byte bitmap_encoding{2};

constexpr std::size_t
bitmap_node_size(std::uint16_t count) noexcept
{
    return k_node_header_bytes + k_node_bitmap_bytes + count * k_node_slot_bytes;
}

struct node_layout_t {
    std::uint16_t version = k_format_version_v1;
    std::uint16_t count   = 0;
};

std::optional<node_layout_t>
node_layout(const node_t &node) noexcept
{
    constexpr auto min_page = 1ULL << k_min_page_log2;
    node_layout_t  layout;
    for (const auto &slot : node.slots) {
        const bool zero = is_all_zero(slot.object_id);
        switch (slot.kind) {
            case slot_kind_t::empty:
                if (!zero || slot.byte_offset != 0)
                    return std::nullopt;
                continue;
            case slot_kind_t::child:
                if (node.level == 0 || zero || slot.byte_offset != 0)
                    return std::nullopt;
                break;
            case slot_kind_t::page:
                if (node.level != 0 || zero || slot.byte_offset < k_pack_header_bytes ||
                    slot.byte_offset > k_pack_header_bytes + k_max_pack_payload_bytes - min_page ||
                    (slot.byte_offset - k_pack_header_bytes) % min_page != 0)
                    return std::nullopt;
                break;
            case slot_kind_t::native_extent:
                if (node.level != 1 || zero || slot.byte_offset < k_pack_header_bytes ||
                    slot.byte_offset > k_pack_header_bytes + k_max_pack_payload_bytes - k_extent_bytes ||
                    (slot.byte_offset - k_pack_header_bytes) % (1ULL << k_extent_page_log2) != 0)
                    return std::nullopt;
                layout.version = k_format_version_v2;
                break;
            case slot_kind_t::external_extent:
                if (node.level != 1 || zero || slot.byte_offset < 40 ||
                    slot.byte_offset > UINT64_MAX - k_extent_bytes)
                    return std::nullopt;
                layout.version = k_format_version_v2;
                break;
            case slot_kind_t::external_page:
                if (node.level != 0 || zero || slot.byte_offset < 40 ||
                    slot.byte_offset > UINT64_MAX - min_page)
                    return std::nullopt;
                layout.version = k_format_version_v2;
                break;
            default:
                return std::nullopt;
        }
        ++layout.count;
    }
    return layout;
}

// Versions and provenance permit arbitrary non-NUL UTF-8, not just key syntax.
bool
valid_text(std::string_view text) noexcept
{
    while (!text.empty()) {
        const auto lead = static_cast<unsigned char>(text.front());
        text.remove_prefix(1);
        if (lead == 0)
            return false;
        if (lead < 0x80)
            continue;
        if (lead < 0xc2 || lead > 0xf4)
            return false;
        const std::size_t count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (text.size() < count)
            return false;
        // Exclude overlong forms, surrogates and code points beyond U+10FFFF.
        const auto first = static_cast<unsigned char>(text.front());
        if ((lead == 0xe0 && first < 0xa0) || (lead == 0xed && first >= 0xa0) ||
            (lead == 0xf0 && first < 0x90) || (lead == 0xf4 && first >= 0x90))
            return false;
        for (unsigned char c : text.substr(0, count))
            if ((c & 0xc0) != 0x80)
                return false;
        text.remove_prefix(count);
    }
    return true;
}

bool
valid_operation(const commit_t &c) noexcept
{
    return !is_all_zero(c.op_id) && (!c.parent_id || !is_all_zero(*c.parent_id));
}

bool
valid_root(const commit_t &c) noexcept
{
    return (c.height == 0) == is_all_zero(c.root_node_id);
}

bool
valid_base(const commit_t &c) noexcept
{
    if (!c.base)
        return c.base_limit == 0;
    return c.base_limit <= c.eof && c.base_limit <= c.base->size &&
           (!c.base->sha256 || !is_all_zero(*c.base->sha256));
}

using strings_t = std::array<std::string_view, 4>;

bool
valid_strings(const strings_t &fields, bool has_base) noexcept
{
    const auto &[branch, key, version, provenance] = fields;
    if (!validate_branch_name(branch))
        return false;
    if (has_base) {
        if (!validate_external_key(key) || !format_detail::valid_version_text(version))
            return false;
    }
    else if (!key.empty() || !version.empty())
        return false;
    return provenance.size() <= 4096 && valid_text(provenance);
}

bool
read_strings(bytes_t &tail, strings_t &fields) noexcept
{
    // The checksum is outside this span, even for a malformed final prefix.
    for (auto &field : fields) {
        if (tail.size() < 2)
            return false;
        const auto len = read_le<std::uint16_t>(tail, 0);
        tail           = tail.subspan(2);
        if (tail.size() < len)
            return false;
        field = std::string_view(reinterpret_cast<const char *>(tail.data()), len);
        tail  = tail.subspan(len);
    }
    return true;
}

constexpr std::size_t descriptor_header_bytes = 48;

bool
valid_onion(const commit_base_binding_t &binding) noexcept
{
    return binding.size >= 60 && validate_external_key(binding.key) &&
           format_detail::valid_version_text(binding.version) &&
           (!binding.sha256 || !is_all_zero(*binding.sha256));
}

bool
paired_digests(const commit_t &commit) noexcept
{
    return !commit.onion_v1 || !commit.base ||
           commit.base->sha256.has_value() == commit.onion_v1->sha256.has_value();
}

// Both the commit and the slot ID must use exactly the same descriptor bytes.
result_t<std::vector<std::byte>>
encode_descriptor(const commit_base_binding_t &binding)
{
    if (!valid_onion(binding))
        return codec_error(errc_t::invalid_argument, "invalid Onion binding");
    std::vector<std::byte> bytes(descriptor_header_bytes + binding.key.size() + binding.version.size());
    bytes[0] = std::byte{1};
    if (binding.sha256) {
        bytes[1] = std::byte{1};
        write_id(bytes, 12, *binding.sha256);
    }
    write_le(bytes, 4, binding.size);
    write_le(bytes, 44, static_cast<std::uint16_t>(binding.key.size()));
    write_le(bytes, 46, static_cast<std::uint16_t>(binding.version.size()));
    auto *key = bytes.data() + descriptor_header_bytes;
    std::memcpy(key, binding.key.data(), binding.key.size());
    std::memcpy(key + binding.key.size(), binding.version.data(), binding.version.size());
    return bytes;
}

bool
read_descriptor(bytes_t bytes, commit_base_binding_t &binding)
{
    if (bytes.size() < descriptor_header_bytes || bytes[0] != std::byte{1} || bytes[1] > std::byte{1} ||
        !reserved_zero(bytes.subspan(2, 2)))
        return false;
    const auto key_len     = read_le<std::uint16_t>(bytes, 44);
    const auto version_len = read_le<std::uint16_t>(bytes, 46);
    if (bytes.size() != descriptor_header_bytes + key_len + version_len)
        return false;
    binding.size = read_le<std::uint64_t>(bytes, 4);
    if (bytes[1] == std::byte{1})
        read_id(bytes, 12, binding.sha256.emplace());
    else if (!reserved_zero(bytes.subspan(12, 32)))
        return false;
    const auto *key = reinterpret_cast<const char *>(bytes.data() + descriptor_header_bytes);
    binding.key.assign(key, key_len);
    binding.version.assign(key + key_len, version_len);
    return valid_onion(binding);
}

} // namespace

bool
format_detail::valid_version_text(std::string_view text) noexcept
{
    return text.size() <= 1024 && valid_text(text);
}

result_t<sha256_t>
onion_binding_id(const commit_base_binding_t &binding)
{
    auto bytes = encode_descriptor(binding);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    auto id = sha256(*bytes);
    if (id && is_all_zero(*id))
        return codec_error(errc_t::invalid_argument, "reserved zero Onion binding ID");
    return id;
}

result_t<std::vector<std::byte>>
encode_pack(std::uint8_t page_log2, bytes_t contiguous_pages)
{
    if (!valid_page_log2(page_log2) || contiguous_pages.empty() ||
        contiguous_pages.size() > k_max_pack_payload_bytes)
        return codec_error(errc_t::invalid_argument, "invalid pack geometry");
    const auto stride = std::size_t{1} << page_log2;
    if (contiguous_pages.size() % stride != 0)
        return codec_error(errc_t::invalid_argument, "partial pack page");

    // The payload ceiling and minimum stride bound count to 2^23 before narrowing.
    const auto             count = static_cast<std::uint32_t>(contiguous_pages.size() / stride);
    const auto             table = k_pack_header_bytes + contiguous_pages.size();
    std::vector<std::byte> bytes(table + 4 * count);
    write_prefix(bytes, pack_magic);
    bytes[10] = std::byte{page_log2};
    write_le(bytes, 12, count);
    write_crc(buffer_t(bytes).first(k_pack_header_bytes));
    std::ranges::copy(contiguous_pages, bytes.begin() + k_pack_header_bytes);
    // Each page checksum is independent and lands in its own table slot, so the bytes do not
    // depend on how the range is split. Small packs stay on this thread.
    auto fill = [&](std::size_t first, std::size_t last) {
        for (std::size_t i = first; i < last; ++i)
            write_le(bytes, table + 4 * i, crc32c(contiguous_pages.subspan(i * stride, stride)));
    };
    constexpr std::size_t min_pages_per_task = 32;
    const std::size_t     tasks              = std::min<std::size_t>(
        {std::max(1u, std::thread::hardware_concurrency()), 8, count / min_pages_per_task});
    if (tasks <= 1) {
        fill(0, count);
        return bytes;
    }
    std::vector<std::future<void>> helpers;
    helpers.reserve(tasks - 1);
    const std::size_t per = (count + tasks - 1) / tasks;
    try {
        for (std::size_t t = 1; t < tasks && t * per < count; ++t)
            helpers.push_back(
                std::async(std::launch::async, fill, t * per, std::min<std::size_t>(count, (t + 1) * per)));
    }
    catch (...) {
        // Cannot start a thread: finish the remaining ranges here.
        for (auto &h : helpers)
            h.wait();
        fill(0, count);
        return bytes;
    }
    fill(0, std::min<std::size_t>(count, per));
    for (auto &h : helpers)
        h.get();
    return bytes;
}

result_t<pack_header_t>
decode_pack_header(bytes_t hdr64) noexcept
{
    if (hdr64.size() < k_pack_header_bytes)
        return codec_error(errc_t::short_object, "short pack header");
    if (!valid_header(hdr64.first(k_pack_header_bytes), pack_magic) || hdr64[11] != std::byte{} ||
        !reserved_zero(hdr64.subspan(16, 44)))
        return codec_error(errc_t::corrupt, "invalid pack header");
    pack_header_t header{read_le<std::uint8_t>(hdr64, 10), read_le<std::uint32_t>(hdr64, 12)};
    if (!valid_page_log2(header.page_log2) || header.page_count == 0 ||
        header.page_count > (k_max_pack_payload_bytes >> header.page_log2))
        return codec_error(errc_t::corrupt, "invalid pack geometry");
    return header;
}

result_t<std::optional<leaf_pack_t>>
leaf_pack_from_encoded(const sha256_t &id, bytes_t encoded, bool scoped)
{
    auto header = decode_pack_header(encoded);
    if (!header)
        return std::unexpected(std::move(header.error()));
    const auto size = std::size_t{header->page_count} * 4;
    if (encoded.size() != k_pack_header_bytes + (std::size_t{header->page_count} << header->page_log2) + size)
        return codec_error(errc_t::invalid_argument, "invalid encoded pack length");
    if (!scoped && size > k_max_node_bytes - k_node_header_bytes - 4 - 40 - 8)
        return std::nullopt;
    const auto table  = encoded.last(size);
    auto       digest = sha256(table);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    return leaf_pack_t{id, *header, {table.begin(), table.end()}, *digest};
}

namespace {
// The conventional encoder supplies the canonical header, including the bitmap CRC.
// Plan the complete dictionary before replacing any conventional bytes.
bool
encode_compact(const node_t &node, std::uint16_t count, std::vector<std::byte> &bytes)
{
    std::array<const leaf_pack_t *, k_node_fanout_m1> dictionary{};
    std::array<std::uint16_t, k_node_fanout_m1>       indices{};
    std::uint32_t                                     packs = 0;
    std::uint8_t                                      log2  = 0;
    std::size_t                                       size  = k_node_header_bytes + 4 + 8 * count;
    for (std::size_t i = 0; i < node.slots.size(); ++i) {
        const auto &slot = node.slots[i];
        if (slot.kind == slot_kind_t::empty)
            continue;
        auto &index = indices[i];
        while (index < packs && dictionary[index]->id != slot.object_id)
            ++index;
        if (index == packs) {
            auto it = std::ranges::find(node.packs, slot.object_id, &leaf_pack_t::id);
            if (it == node.packs.end())
                return false;
            const auto [bits, pages] = it->header;
            if (!valid_page_log2(bits) || (log2 && bits != log2) || !pages ||
                pages > (k_max_pack_payload_bytes >> bits) || it->crcs.size() != 4ULL * pages ||
                size + 40 + it->crcs.size() > k_max_node_bytes)
                return false;
            auto digest = sha256(it->crcs);
            if (!digest || *digest != it->table_digest)
                return false;
            log2 = bits;
            size += 40 + it->crcs.size();
            dictionary[packs++] = &*it;
        }
        const auto offset = slot.byte_offset - k_pack_header_bytes;
        if (offset % (1u << log2) || (offset >> log2) >= dictionary[index]->header.page_count)
            return false;
    }
    bytes.resize(size);
    bytes[0] = std::byte{'X'}; // The header CRC covers the original H.
    write_le(bytes, k_node_header_bytes, packs);
    std::size_t pos = k_node_header_bytes + 4;
    for (std::uint32_t i = 0; i < packs; ++i) {
        const auto &pack = *dictionary[i];
        write_id(bytes, pos, pack.id);
        write_le(bytes, pos + 32, std::uint32_t{1} << log2);
        write_le(bytes, pos + 36, pack.header.page_count);
        std::ranges::copy(pack.crcs, bytes.begin() + pos + 40);
        pos += 40 + pack.crcs.size();
    }
    for (std::uint16_t i = 0; i < node.slots.size(); ++i) {
        const auto &slot = node.slots[i];
        if (slot.kind == slot_kind_t::empty)
            continue;
        write_le(bytes, pos, i);
        write_le(bytes, pos + 2, indices[i]);
        write_le(bytes, pos + 4,
                 static_cast<std::uint32_t>((slot.byte_offset - k_pack_header_bytes) >> log2));
        pos += 8;
    }
    return true;
}
} // namespace

result_t<std::vector<std::byte>>
encode_node(const node_t &node)
{
    const auto layout = node_layout(node);
    if (node.level >= k_max_tree_height || node.fanout != k_node_fanout_m1 || !layout)
        return codec_error(errc_t::invalid_argument, "invalid node");
    const bool             sparse = layout->count < k_node_fanout_m1;
    std::vector<std::byte> bytes(sparse ? bitmap_node_size(layout->count) : k_node_total_bytes_m1);
    write_prefix(bytes, node_magic, layout->version);
    bytes[10] = std::byte{node.level};
    bytes[11] = sparse ? bitmap_encoding : dense_encoding;
    write_le(bytes, 12, node.fanout);
    std::size_t offset = sparse ? k_node_header_bytes + k_node_bitmap_bytes : k_node_header_bytes;
    for (std::size_t i = 0; i < node.slots.size(); ++i) {
        const auto &slot = node.slots[i];
        if (slot.kind == slot_kind_t::empty)
            continue;
        if (sparse)
            bytes[k_node_header_bytes + i / 8] |= std::byte{1} << (i % 8);
        bytes[offset] =
            slot.kind == slot_kind_t::native_extent ? std::byte{4} : static_cast<std::byte>(slot.kind);
        write_id(bytes, offset + 8, slot.object_id);
        write_le(bytes, offset + 40, slot.byte_offset);
        offset += k_node_slot_bytes;
    }
    if (sparse) {
        write_le(bytes, 14, layout->count);
        write_le(bytes, 16, crc32c(bytes_t(bytes).subspan(k_node_header_bytes, k_node_bitmap_bytes)));
    }
    write_crc(buffer_t(bytes).first(k_node_header_bytes));
    // Only the writer can verify inherited packs before discarding their dictionary.
    if (!node.packs.empty() && (node.level || layout->version != k_format_version_v1 || !layout->count ||
                                !encode_compact(node, layout->count, bytes)))
        return codec_error(errc_t::invalid_argument, "cannot encode compact leaf dictionary");
    return bytes;
}

// The dictionary is part of the node digest. Do not use any of it for I/O until read_object has
// checked that digest. A size-only pass walks bounded lengths without allocating or hashing tables.
namespace {
result_t<std::size_t>
compact_leaf(bytes_t bytes, node_t *node = nullptr, std::uint8_t page_log2 = 0)
{
    if (bytes.size() > k_max_node_bytes)
        return codec_error(errc_t::corrupt, "oversized compact leaf");
    std::array<std::byte, k_node_header_bytes> header;
    std::ranges::copy(bytes.first(header.size()), header.begin());
    header[0]         = std::byte{'H'}; // The converter changes only byte zero, not the legacy CRC.
    const bool sparse = header[11] == bitmap_encoding;
    const auto count  = read_le<std::uint16_t>(header, 14);
    if (!valid_header(header, node_magic) || header[10] != std::byte{} ||
        read_le<std::uint16_t>(header, 12) != k_node_fanout_m1 || !reserved_zero(bytes.subspan(20, 8)) ||
        (sparse ? !count || count >= k_node_fanout_m1
                : header[11] != dense_encoding || !reserved_zero(bytes.subspan(14, 6))))
        return codec_error(errc_t::corrupt, "invalid compact leaf header");

    auto tail = bytes.subspan(header.size());
    if (tail.size() < 4)
        return codec_error(errc_t::short_object, "short dictionary count");
    const auto packs = read_le<std::uint32_t>(tail, 0);
    if (!packs || packs > (sparse ? count : k_node_fanout_m1))
        return codec_error(errc_t::corrupt, "invalid compact dictionary count");
    tail = tail.subspan(4);
    if (node)
        node->packs.reserve(packs);
    for (unsigned i = 0; i < packs; ++i) {
        if (tail.size() < 40)
            return codec_error(errc_t::short_object, "short dictionary entry");
        const auto size  = read_le<std::uint32_t>(tail, 32);
        const auto pages = read_le<std::uint32_t>(tail, 36);
        const auto log2  = static_cast<std::uint8_t>(std::countr_zero(size));
        if (!std::has_single_bit(size) || !valid_page_log2(log2) || (page_log2 && log2 != page_log2) ||
            !pages || pages > k_max_pack_payload_bytes / size || pages > k_max_node_bytes / 4)
            return codec_error(errc_t::corrupt, "invalid compact pack geometry");
        page_log2 = log2;
        if (tail.size() - 40 < 4 * pages)
            return codec_error(errc_t::short_object, "short compact checksum table");
        if (node) {
            sha256_t id;
            read_id(tail, 0, id);
            if (is_all_zero(id) || std::ranges::find(node->packs, id, &leaf_pack_t::id) != node->packs.end())
                return codec_error(errc_t::corrupt, "zero or duplicate compact pack ID");
            const auto table  = tail.subspan(40, 4 * pages);
            auto       digest = sha256(table);
            if (!digest)
                return std::unexpected(std::move(digest.error()));
            node->packs.push_back({id, {log2, pages}, {table.begin(), table.end()}, *digest});
        }
        tail = tail.subspan(40 + 4 * pages);
    }
    // The old dense encoding also permits holes. Its count field is reserved, not a population.
    if (tail.size() > 8 * k_node_fanout_m1)
        return codec_error(errc_t::corrupt, "oversized compact mapping");
    const auto mappings = sparse ? count : tail.size() / 8;
    if (tail.size() < 8 * mappings || (!sparse && tail.size() % 8))
        return codec_error(errc_t::short_object, "short compact mapping");
    if (mappings < packs || tail.size() != 8 * mappings)
        return codec_error(errc_t::corrupt, "invalid compact mapping count");
    if (!node)
        return bytes.size();

    std::array<std::byte, k_node_bitmap_bytes> bitmap{};
    unsigned                                   next_pack = 0, next_slot = 0;
    while (!tail.empty()) {
        const auto slot    = read_le<std::uint16_t>(tail, 0);
        const auto index   = read_le<std::uint16_t>(tail, 2);
        const auto ordinal = read_le<std::uint32_t>(tail, 4);
        if (slot < next_slot || slot >= k_node_fanout_m1 || index > next_pack || index >= packs)
            return codec_error(errc_t::corrupt, "noncanonical compact mapping");
        next_slot = slot + 1;
        next_pack += index == next_pack;
        const auto &pack = node->packs[index];
        if (ordinal >= pack.header.page_count)
            return codec_error(errc_t::corrupt, "compact ordinal outside pack");
        node->slots[slot] = {slot_kind_t::page, pack.id,
                             k_pack_header_bytes + (std::uint64_t{ordinal} << page_log2)};
        bitmap[slot / 8] |= std::byte{1} << (slot % 8);
        tail = tail.subspan(8);
    }
    if (next_pack != packs || (sparse && crc32c(bitmap) != read_le<std::uint32_t>(header, 16)))
        return codec_error(errc_t::corrupt, "unused dictionary entry or inconsistent compact bitmap");
    return bytes.size();
}
} // namespace

result_t<std::size_t>
format_detail::node_size(bytes_t bytes) noexcept
{
    if (bytes.size() < k_node_header_bytes)
        return codec_error(errc_t::short_object, "short node header");
    if (bytes[0] == std::byte{'X'})
        return compact_leaf(bytes);
    if (!valid_header(bytes.first(k_node_header_bytes), node_magic, k_format_version_v2) ||
        (read_le<std::uint16_t>(bytes, 8) == k_format_version_v2 && bytes[10] > std::byte{1}) ||
        read_le<std::uint8_t>(bytes, 10) >= k_max_tree_height ||
        read_le<std::uint16_t>(bytes, 12) != k_node_fanout_m1 || !reserved_zero(bytes.subspan(20, 8)))
        return codec_error(errc_t::corrupt, "invalid node header");
    if (bytes[11] == dense_encoding && reserved_zero(bytes.subspan(14, 6)))
        return k_node_total_bytes_m1;
    const auto count = read_le<std::uint16_t>(bytes, 14);
    if (bytes[11] == bitmap_encoding && count < k_node_fanout_m1)
        return bitmap_node_size(count);
    return codec_error(errc_t::corrupt, "invalid node encoding or count");
}

result_t<node_t>
decode_node(bytes_t bytes) noexcept
{
    return decode_node_with_extents(bytes, 0);
}

result_t<node_t>
decode_node_with_extents(bytes_t bytes, std::uint8_t page_log2) noexcept
{
    if (bytes.size() >= k_node_header_bytes && bytes[0] == std::byte{'X'}) {
        try {
            node_t leaf;
            if (auto decoded = compact_leaf(bytes, &leaf, page_log2); !decoded)
                return std::unexpected(std::move(decoded.error()));
            return leaf;
        }
        catch (const std::bad_alloc &) {
            return codec_error(errc_t::io_error, "out of memory");
        }
    }
    auto expected = format_detail::node_size(bytes);
    if (!expected)
        return std::unexpected(std::move(expected.error()));
    const auto version = read_le<std::uint16_t>(bytes, 8);
    if (version == k_format_version_v2 && bytes[10] == std::byte{1} && page_log2 != k_extent_page_log2)
        return codec_error(errc_t::corrupt, "unsupported extent geometry");
    if (bytes.size() > *expected)
        return codec_error(errc_t::corrupt, "oversized node");
    if (bytes.size() < *expected)
        return codec_error(errc_t::short_object, "short node body");

    bytes_t     bitmap;
    std::size_t offset = k_node_header_bytes;
    if (bytes[11] == bitmap_encoding) {
        bitmap = bytes.subspan(offset, k_node_bitmap_bytes);
        if (crc32c(bitmap) != read_le<std::uint32_t>(bytes, 16))
            return codec_error(errc_t::corrupt, "invalid node bitmap checksum");
        // Bound the slot walk before using any set bit to consume a record.
        unsigned count = 0;
        for (auto b : bitmap)
            count += std::popcount(std::to_integer<unsigned>(b));
        if (count != read_le<std::uint16_t>(bytes, 14))
            return codec_error(errc_t::corrupt, "invalid node bitmap population");
        offset += bitmap.size();
    }

    node_t node;
    node.level = read_le<std::uint8_t>(bytes, 10);
    for (std::size_t i = 0; i < node.slots.size(); ++i) {
        if (!bitmap.empty()) {
            if ((bitmap[i / 8] & (std::byte{1} << (i % 8))) == std::byte{})
                continue;
            if (bytes[offset] == std::byte{})
                return codec_error(errc_t::corrupt, "empty slot in bitmap node");
        }
        auto &slot = node.slots[i];
        if (!reserved_zero(bytes.subspan(offset + 1, 7)))
            return codec_error(errc_t::corrupt, "nonzero slot padding");
        if (bytes[offset] > std::byte{5})
            return codec_error(errc_t::corrupt, "unknown slot tag");
        slot.kind = static_cast<slot_kind_t>(bytes[offset]);
        if (node.level == 1 && bytes[offset] == std::byte{4})
            slot.kind = slot_kind_t::native_extent;
        read_id(bytes, offset + 8, slot.object_id);
        slot.byte_offset = read_le<std::uint64_t>(bytes, offset + 40);
        offset += k_node_slot_bytes;
    }
    const auto layout = node_layout(node);
    if (!layout || layout->version != version || (bitmap.empty() && layout->count == 0))
        return codec_error(errc_t::corrupt, "invalid node slots");
    return node;
}

result_t<std::vector<std::byte>>
encode_scoped_leaf(const scoped_leaf_t &leaf)
{
    const auto count = std::ranges::count_if(leaf, [](const auto &m) { return m.has_value(); });
    if (!count)
        return codec_error(errc_t::invalid_argument, "empty scoped leaf");
    std::vector<std::byte> bytes(k_node_header_bytes + count * k_node_slot_bytes);
    write_prefix(bytes, "H5OSSCP1");
    bytes[10] = std::byte{k_extent_page_log2};
    write_le(bytes, 12, static_cast<std::uint16_t>(count));
    write_crc(buffer_t(bytes).first(k_node_header_bytes));
    auto pos = k_node_header_bytes;
    for (std::uint32_t i = 0; i < leaf.size(); ++i) {
        const auto &m = leaf[i];
        if (!m)
            continue;
        if (is_all_zero(m->id) || m->pages > (k_max_pack_payload_bytes >> k_extent_page_log2) ||
            m->ordinal >= m->pages)
            return codec_error(errc_t::invalid_argument, "invalid scoped mapping");
        write_le(bytes, pos, i);
        write_le(bytes, pos + 4, m->pages);
        write_le(bytes, pos + 8, m->ordinal);
        write_le(bytes, pos + 12, m->crc);
        write_id(bytes, pos + 16, m->id);
        pos += k_node_slot_bytes;
    }
    return bytes;
}

result_t<scoped_leaf_t>
decode_scoped_leaf(bytes_t bytes, const sha256_t *expected_id) noexcept
{
    if (bytes.size() < k_node_header_bytes)
        return codec_error(errc_t::short_object, "short scoped header");
    const auto count = read_le<std::uint16_t>(bytes, 12);
    if (!valid_header(bytes.first(k_node_header_bytes), "H5OSSCP1") ||
        bytes[10] != std::byte{k_extent_page_log2} || bytes[11] != std::byte{} || !count ||
        count > k_node_fanout_m1 || !reserved_zero(bytes.subspan(14, 14)))
        return codec_error(errc_t::corrupt, "invalid scoped header");
    const auto size = k_node_header_bytes + count * k_node_slot_bytes;
    if (bytes.size() != size)
        return codec_error(bytes.size() < size ? errc_t::short_object : errc_t::corrupt,
                           "invalid scoped length");
    if (expected_id) {
        auto digest = sha256(bytes);
        if (!digest)
            return std::unexpected(std::move(digest.error()));
        if (*digest != *expected_id)
            return codec_error(errc_t::corrupt, "scoped leaf digest mismatch");
    }
    scoped_leaf_t leaf{};
    unsigned      next = 0;
    for (auto tail = bytes.subspan(k_node_header_bytes); !tail.empty();
         tail      = tail.subspan(k_node_slot_bytes)) {
        const auto slot = read_le<std::uint32_t>(tail, 0);
        if (slot < next || slot >= leaf.size())
            return codec_error(errc_t::corrupt, "invalid scoped slot");
        auto &m   = leaf[slot].emplace();
        m.pages   = read_le<std::uint32_t>(tail, 4);
        m.ordinal = read_le<std::uint32_t>(tail, 8);
        m.crc     = read_le<std::uint32_t>(tail, 12);
        read_id(tail, 16, m.id);
        if (is_all_zero(m.id) || m.pages > (k_max_pack_payload_bytes >> k_extent_page_log2) ||
            m.ordinal >= m.pages)
            return codec_error(errc_t::corrupt, "invalid scoped mapping");
        next = slot + 1;
    }
    return leaf;
}

namespace {
constexpr std::string_view dense_magic    = "H5OSDRR1";
constexpr std::uint16_t    dense_version  = 4;
constexpr std::uint16_t    scoped_version = 3;

bool
valid_scoped_span(const commit_t &commit)
{
    if (!commit.eof || !commit.height || commit.height > k_max_scoped_height)
        return false;
    const auto last = (commit.eof - 1) >> k_extent_page_log2;
    return commit.dense_root ? commit.height == 1 && last < k_max_dense_pages
                             : !(last >> (8 * commit.height));
}
} // namespace

result_t<std::optional<std::vector<std::byte>>>
encode_dense_root(std::span<const scoped_mapping_t> pages)
{
    if (pages.empty())
        return codec_error(errc_t::invalid_argument, "empty dense root");
    if (pages.size() > k_max_dense_pages)
        return std::nullopt;
    struct run_t {
        std::uint16_t count, index;
        std::uint32_t ordinal;
    };
    std::vector<run_t>                                               runs;
    std::map<sha256_t, std::uint16_t>                                indices;
    std::vector<const scoped_mapping_t *>                            dictionary;
    std::map<std::pair<std::uint16_t, std::uint32_t>, std::uint32_t> claims;
    bool                                                             alias = false;
    for (const auto &m : pages) {
        if (is_all_zero(m.id) || m.pages > (k_max_pack_payload_bytes >> k_extent_page_log2) ||
            m.ordinal >= m.pages)
            return codec_error(errc_t::invalid_argument, "invalid dense mapping");
        auto [entry, fresh] = indices.try_emplace(m.id, dictionary.size());
        const auto index    = entry->second;
        if (fresh)
            dictionary.push_back(&m);
        else if (dictionary[index]->pages != m.pages)
            return codec_error(errc_t::invalid_argument, "conflicting dense geometry");
        auto [claim, unique] = claims.try_emplace({index, m.ordinal}, m.crc);
        if (claim->second != m.crc)
            return codec_error(errc_t::invalid_argument, "conflicting dense checksum");
        alias |= !unique;
        if (!runs.empty() && runs.back().index == index &&
            runs.back().ordinal + runs.back().count == m.ordinal)
            ++runs.back().count;
        else
            runs.push_back({1, index, m.ordinal});
    }
    const auto size = k_node_header_bytes + 36 * dictionary.size() + 8 * runs.size() + 4 * pages.size();
    if (alias || size > k_max_node_bytes)
        return std::nullopt;
    std::vector<std::byte> bytes(size);
    write_prefix(bytes, dense_magic);
    bytes[10] = std::byte{k_extent_page_log2};
    write_le(bytes, 12, static_cast<std::uint32_t>(pages.size()));
    write_le(bytes, 16, static_cast<std::uint32_t>(dictionary.size()));
    write_le(bytes, 20, static_cast<std::uint32_t>(runs.size()));
    write_crc(buffer_t(bytes).first(k_node_header_bytes));
    auto pos = k_node_header_bytes;
    for (auto m : dictionary) {
        write_id(bytes, pos, m->id);
        write_le(bytes, pos + 32, m->pages);
        pos += 36;
    }
    for (auto run : runs) {
        write_le(bytes, pos, run.count);
        write_le(bytes, pos + 2, run.index);
        write_le(bytes, pos + 4, run.ordinal);
        pos += 8;
    }
    for (const auto &m : pages) {
        write_le(bytes, pos, m.crc);
        pos += 4;
    }
    return bytes;
}

static result_t<dense_root_t>
parse_dense_root(bytes_t bytes, const sha256_t *expected_id, std::uint64_t expected_pages)
{
    if (bytes.size() > k_max_node_bytes)
        return codec_error(errc_t::corrupt, "oversized dense root");
    if (bytes.size() < k_node_header_bytes)
        return codec_error(errc_t::short_object, "short dense header");
    const auto pages = read_le<std::uint32_t>(bytes, 12);
    const auto packs = read_le<std::uint32_t>(bytes, 16);
    const auto runs  = read_le<std::uint32_t>(bytes, 20);
    if (!valid_header(bytes.first(k_node_header_bytes), dense_magic) ||
        bytes[10] != std::byte{k_extent_page_log2} || bytes[11] != std::byte{} ||
        !reserved_zero(bytes.subspan(24, 4)) || !pages || (expected_id && pages != expected_pages) ||
        pages > k_max_dense_pages || !packs || packs > runs || runs > pages)
        return codec_error(errc_t::corrupt, "invalid dense header or span");
    const auto size = k_node_header_bytes + 36 * packs + 8 * runs + 4 * pages;
    if (size > k_max_node_bytes)
        return codec_error(errc_t::corrupt, "oversized dense declaration");
    if (bytes.size() != size)
        return codec_error(bytes.size() < size ? errc_t::short_object : errc_t::corrupt,
                           "invalid dense size");
    if (expected_id) {
        auto digest = sha256(bytes);
        if (!digest)
            return std::unexpected(std::move(digest.error()));
        if (*digest != *expected_id)
            return codec_error(errc_t::corrupt, "dense root digest mismatch");
    }
    auto                          pos = k_node_header_bytes;
    std::vector<scoped_mapping_t> dictionary(packs);
    std::set<sha256_t>            ids;
    for (auto &m : dictionary) {
        read_id(bytes, pos, m.id);
        m.pages = read_le<std::uint32_t>(bytes, pos + 32);
        if (is_all_zero(m.id) || !ids.insert(m.id).second || !m.pages ||
            m.pages > (k_max_pack_payload_bytes >> k_extent_page_log2))
            return codec_error(errc_t::corrupt, "invalid dense dictionary");
        pos += 36;
    }
    dense_root_t result;
    result.reserve(pages);
    std::set<std::pair<std::uint16_t, std::uint32_t>> used;
    unsigned                                          next      = 0;
    const auto                                        checksums = bytes.last(4 * pages);
    for (unsigned i = 0; i < runs; ++i, pos += 8) {
        const auto count = read_le<std::uint16_t>(bytes, pos);
        const auto index = read_le<std::uint16_t>(bytes, pos + 2);
        const auto first = read_le<std::uint32_t>(bytes, pos + 4);
        if (!count || count > pages - result.size() || index >= packs || index > next)
            return codec_error(errc_t::corrupt, "invalid dense run");
        next += index == next;
        const auto &pack = dictionary[index];
        if (first >= pack.pages || count > pack.pages - first ||
            (!result.empty() && result.back().id == pack.id && result.back().ordinal + 1 == first))
            return codec_error(errc_t::corrupt, "invalid or nonmaximal dense run");
        for (unsigned j = 0; j < count; ++j) {
            if (!used.emplace(index, first + j).second)
                return codec_error(errc_t::corrupt, "overlapping dense runs");
            result.push_back(
                {pack.id, pack.pages, first + j, read_le<std::uint32_t>(checksums, 4 * result.size())});
        }
    }
    if (next != packs || result.size() != pages)
        return codec_error(errc_t::corrupt, "unused dense entry or incomplete span");
    return result;
}

result_t<dense_root_t>
decode_dense_root(bytes_t bytes, const sha256_t &expected_id, std::uint64_t expected_pages)
{
    return parse_dense_root(bytes, &expected_id, expected_pages);
}

bool
format_detail::valid_dense_root(bytes_t bytes)
{
    return parse_dense_root(bytes, nullptr, 0).has_value();
}

static result_t<std::vector<std::byte>>
encode_commit_fields(const commit_t &commit, std::uint16_t version)
{
    if (!valid_page_log2(commit.page_log2) || commit.height > k_max_tree_height ||
        commit.external_pack_count != commit.onion_v1.has_value() || !valid_operation(commit) ||
        !valid_root(commit) || !valid_base(commit) || !paired_digests(commit))
        return codec_error(errc_t::invalid_argument, "invalid commit fields");

    strings_t     fields{commit.branch, {}, {}, commit.provenance};
    std::uint32_t flags = commit.parent_id ? k_commit_has_parent : 0;
    if (commit.base) {
        flags |= k_commit_has_base;
        if (commit.base->sha256)
            flags |= k_commit_has_base_digest;
        fields[1] = commit.base->key;
        fields[2] = commit.base->version;
    }
    if (!valid_strings(fields, commit.base.has_value()))
        return codec_error(errc_t::invalid_argument, "invalid commit strings");

    std::vector<std::byte> descriptor;
    if (commit.onion_v1) {
        auto encoded = encode_descriptor(*commit.onion_v1);
        if (!encoded)
            return encoded;
        descriptor = std::move(*encoded);
    }
    // The validated descriptor and individual string limits bound the sum.
    auto var_bytes = static_cast<std::uint32_t>(descriptor.size());
    for (auto field : fields)
        var_bytes += 2 + static_cast<std::uint32_t>(field.size());
    std::vector<std::byte> bytes(k_commit_header_bytes + var_bytes + k_commit_crc_bytes);
    write_prefix(bytes, commit_magic, version);
    bytes[10] = std::byte{commit.page_log2};
    bytes[11] = std::byte{commit.height};
    write_le(bytes, 12, flags);
    if (commit.parent_id)
        write_id(bytes, 16, *commit.parent_id);
    write_id(bytes, 48, commit.op_id);
    write_le(bytes, 64, commit.eof);
    write_le(bytes, 72, commit.base_limit);
    write_id(bytes, 80, commit.root_node_id);
    if (commit.base) {
        write_le(bytes, 112, commit.base->size);
        if (commit.base->sha256)
            write_id(bytes, 120, *commit.base->sha256);
    }
    write_le(bytes, 152, commit.external_pack_count);
    write_le(bytes, 156, var_bytes);
    write_crc(buffer_t(bytes).first(k_commit_header_bytes));
    std::size_t cursor = k_commit_header_bytes;
    for (auto field : fields) {
        write_le(bytes, cursor, static_cast<std::uint16_t>(field.size()));
        cursor += 2;
        if (!field.empty())
            std::memcpy(bytes.data() + cursor, field.data(), field.size());
        cursor += field.size();
    }
    std::ranges::copy(descriptor, bytes.begin() + cursor);
    write_crc(bytes);
    return bytes;
}

result_t<std::vector<std::byte>>
encode_commit(const commit_t &commit)
{
    if (commit.scoped || commit.dense_root)
        return codec_error(errc_t::unsupported, "scoped commit requires scoped encoder");
    return encode_commit_fields(commit, commit.onion_v1 ? k_format_version_v2 : k_format_version_v1);
}

result_t<std::vector<std::byte>>
encode_scoped_commit(const commit_t &commit)
{
    if (!commit.scoped || commit.page_log2 != k_extent_page_log2 || commit.base || commit.onion_v1 ||
        !valid_scoped_span(commit))
        return codec_error(errc_t::invalid_argument, "invalid scoped commit");
    return encode_commit_fields(commit, commit.dense_root ? dense_version : scoped_version);
}

result_t<std::size_t>
format_detail::commit_size(bytes_t bytes) noexcept
{
    if (bytes.size() < k_commit_header_bytes)
        return codec_error(errc_t::short_object, "short commit header");
    if (!valid_header(bytes.first(k_commit_header_bytes), commit_magic, dense_version))
        return codec_error(errc_t::corrupt, "invalid commit header");

    const bool     v2          = read_le<std::uint16_t>(bytes, 8) == k_format_version_v2;
    const auto     flags       = read_le<std::uint32_t>(bytes, 12);
    const auto     var_bytes   = read_le<std::uint32_t>(bytes, 156);
    constexpr auto known_flags = k_commit_has_parent | k_commit_has_base | k_commit_has_base_digest;
    if (!valid_page_log2(read_le<std::uint8_t>(bytes, 10)) ||
        read_le<std::uint8_t>(bytes, 11) > k_max_tree_height || (flags & ~known_flags) ||
        !reserved_zero(bytes.subspan(160, 12)) || read_le<std::uint32_t>(bytes, 152) != (v2 ? 1u : 0u) ||
        var_bytes < (v2 ? k_min_commit_var_bytes_v2 : k_min_commit_var_bytes) ||
        var_bytes > (v2 ? k_max_commit_var_bytes_v2 : k_max_commit_var_bytes))
        return codec_error(errc_t::corrupt, "invalid commit header fields");
    if (read_le<std::uint16_t>(bytes, 8) >= scoped_version &&
        (bytes[10] != std::byte{k_extent_page_log2} || bytes[11] < std::byte{1} ||
         bytes[11] > std::byte{k_max_scoped_height} || (flags & ~k_commit_has_parent)))
        return codec_error(errc_t::corrupt, "invalid scoped commit");
    return k_commit_header_bytes + var_bytes + k_commit_crc_bytes;
}

result_t<commit_t>
decode_commit(bytes_t bytes) noexcept
try {
    auto expected = format_detail::commit_size(bytes);
    if (!expected)
        return std::unexpected(std::move(expected.error()));
    if (bytes.size() < *expected)
        return codec_error(errc_t::short_object, "short commit tail");
    if (bytes.size() > *expected || !valid_crc(bytes))
        return codec_error(errc_t::corrupt, "invalid commit size or checksum");

    commit_t commit;
    commit.page_log2           = read_le<std::uint8_t>(bytes, 10);
    commit.height              = read_le<std::uint8_t>(bytes, 11);
    commit.external_pack_count = read_le<std::uint32_t>(bytes, 152);
    const auto flags           = read_le<std::uint32_t>(bytes, 12);

    // Check the bytes of absent optional fields before discarding them.
    if (flags & k_commit_has_parent)
        read_id(bytes, 16, commit.parent_id.emplace());
    else if (!reserved_zero(bytes.subspan(16, 32)))
        return codec_error(errc_t::corrupt, "unexpected parent ID");
    read_id(bytes, 48, commit.op_id);
    if (!valid_operation(commit))
        return codec_error(errc_t::corrupt, "invalid operation or parent ID");
    read_id(bytes, 80, commit.root_node_id);
    if (!valid_root(commit))
        return codec_error(errc_t::corrupt, "inconsistent commit root");

    commit.scoped     = read_le<std::uint16_t>(bytes, 8) >= scoped_version;
    commit.eof        = read_le<std::uint64_t>(bytes, 64);
    commit.dense_root = read_le<std::uint16_t>(bytes, 8) == dense_version;
    if (commit.scoped && !valid_scoped_span(commit))
        return codec_error(errc_t::corrupt, "invalid scoped EOF");
    commit.base_limit = read_le<std::uint64_t>(bytes, 72);
    if (flags & k_commit_has_base)
        commit.base.emplace().size = read_le<std::uint64_t>(bytes, 112);
    else if (!reserved_zero(bytes.subspan(112, 8)) || (flags & k_commit_has_base_digest))
        return codec_error(errc_t::corrupt, "unexpected base fields");
    if (flags & k_commit_has_base_digest)
        read_id(bytes, 120, commit.base->sha256.emplace());
    else if (!reserved_zero(bytes.subspan(120, 32)))
        return codec_error(errc_t::corrupt, "unexpected base digest");
    if (!valid_base(commit))
        return codec_error(errc_t::corrupt, "invalid base binding");

    strings_t fields;
    auto      tail = bytes.subspan(k_commit_header_bytes, read_le<std::uint32_t>(bytes, 156));
    if (!read_strings(tail, fields) || !valid_strings(fields, commit.base.has_value()))
        return codec_error(errc_t::corrupt, "invalid commit strings");
    if (commit.external_pack_count) {
        if (!read_descriptor(tail, commit.onion_v1.emplace()) || !paired_digests(commit))
            return codec_error(errc_t::corrupt, "invalid Onion binding or digest pair");
    }
    else if (!tail.empty())
        return codec_error(errc_t::corrupt, "unexpected commit data");
    commit.branch = fields[0];
    if (commit.base) {
        commit.base->key     = fields[1];
        commit.base->version = fields[2];
    }
    commit.provenance = fields[3];
    return commit;
}
catch (const std::bad_alloc &) {
    return codec_error(errc_t::io_error, "out of memory");
}

result_t<std::array<std::byte, k_ref_encoded_size>>
encode_ref(const ref_head_t &head) noexcept
{
    if (is_all_zero(head.generation) || is_all_zero(head.incarnation))
        return codec_error(errc_t::invalid_argument, "zero ref ID");
    std::array<std::byte, k_ref_encoded_size> bytes{};
    write_prefix(bytes, ref_magic);
    write_id(bytes, 12, head.tip_commit_id);
    write_id(bytes, 44, head.generation);
    write_id(bytes, 60, head.incarnation);
    write_crc(bytes);
    return bytes;
}

result_t<ref_head_t>
decode_ref(bytes_t bytes) noexcept
{
    if (bytes.size() < k_ref_encoded_size)
        return codec_error(errc_t::short_object, "short ref");
    if (bytes.size() > k_ref_encoded_size || std::memcmp(bytes.data(), ref_magic.data(), ref_magic.size()) ||
        read_le<std::uint16_t>(bytes, 8) != k_format_version_v1 || !reserved_zero(bytes.subspan(10, 2)) ||
        !valid_crc(bytes))
        return codec_error(errc_t::corrupt, "invalid ref");
    ref_head_t head;
    read_id(bytes, 44, head.generation);
    if (is_all_zero(head.generation))
        return codec_error(errc_t::corrupt, "zero generation");
    read_id(bytes, 60, head.incarnation);
    if (is_all_zero(head.incarnation))
        return codec_error(errc_t::corrupt, "zero incarnation");
    read_id(bytes, 12, head.tip_commit_id);
    return head;
}

} // namespace objstore
