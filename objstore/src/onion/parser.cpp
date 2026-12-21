#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <map>
#include <new>
#include <stdexcept>
#include <utility>

#include "parser.hpp"

namespace objstore {
namespace {

using bytes_t  = std::span<const std::byte>;
using status_t = std::expected<void, onion_import_error_t>;
using enum onion_rejection_t;
using enum onion_structure_t;
using std::uint32_t;
using std::uint64_t;

uint32_t
u32(bytes_t bytes, std::size_t at)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<uint32_t>(bytes[at + i]) << (8 * i);
    return value;
}

uint64_t
u64(bytes_t bytes, std::size_t at)
{
    return u32(bytes, at) | (uint64_t{u32(bytes, at + 4)} << 32);
}

// Onion stores the result little-endian but sums big-endian words. Only the end of
// the structure (not the end of a range request) pads a dangling high byte.
class fletcher_t {
  public:
    void
    add(bytes_t bytes)
    {
        for (auto byte : bytes) {
            const auto value = std::to_integer<uint32_t>(byte);
            if (!high_) {
                high_ = value << 8;
                continue;
            }
            first_ += *high_ | value;
            second_ += first_;
            high_.reset();
            if (++words_ == 360) {
                fold();
                words_ = 0;
            }
        }
    }

    uint32_t
    finish()
    {
        fold();
        if (high_) {
            first_ += *high_;
            second_ += first_;
            fold();
        }
        fold();
        return (second_ << 16) + first_;
    }

  private:
    void
    fold()
    {
        first_  = (first_ & 0xffff) + (first_ >> 16);
        second_ = (second_ & 0xffff) + (second_ >> 16);
    }

    uint32_t                first_ = 0, second_ = 0, words_ = 0;
    std::optional<uint32_t> high_;
};

bool
checksum_ok(bytes_t bytes)
{
    fletcher_t sum;
    sum.add(bytes.first(bytes.size() - 4));
    return sum.finish() == u32(bytes, bytes.size() - 4);
}

bool
supported(uint32_t size)
{
    return std::has_single_bit(size) && size >= 32 && size <= 65536;
}

// Pointers and index entries both use two u64s and a u32 checksum. Divide
// rather than multiplying an untrusted count by the wire stride.
constexpr std::size_t stride = 20;

bool
exact_table(uint64_t bytes, uint64_t count)
{
    return bytes % stride == 0 && bytes / stride == count;
}

std::unexpected<onion_import_error_t>
reject(onion_location_t where, onion_rejection_t reason)
{
    return std::unexpected(onion_import_error_t{where, reason});
}

struct interval_t {
    uint64_t start, length;
};

class parser_t {
  public:
    parser_t(uint64_t size, const onion_reader_t &reader) : size_(size), reader_(reader)
    {
    }

    std::expected<onion_snapshot_t, onion_import_error_t>
    parse(uint64_t revision)
    {
        if (!reader_)
            return failure(errc_t::invalid_argument);
        if (auto rc = read_header(); !rc)
            return std::unexpected(std::move(rc.error()));
        if (auto rc = read_history(); !rc)
            return std::unexpected(std::move(rc.error()));
        for (std::size_t i = 0; i < records_.size(); ++i) {
            if (auto rc = read_record(records_[i], i, revision == i + 1); !rc)
                return std::unexpected(std::move(rc.error()));
        }
        if (revision > snapshot_.revision_count)
            return reject({history, snapshot_.history_addr + 8}, inconsistent);
        if (revision == 0 && snapshot_.origin_eof == 0)
            return reject({header, 12}, inconsistent);
        return std::move(snapshot_);
    }

    std::unexpected<onion_import_error_t>
    failure(errc_t code) const
    {
        return std::unexpected(onion_import_error_t{where_, error_t{code, {}}});
    }

  private:
    bool
    contains(uint64_t start, uint64_t length) const
    {
        return start <= size_ && length <= size_ - start;
    }

    // For disjoint live intervals indexed by exclusive end, only the first
    // ending after start can intersect a contained, nonempty candidate.
    bool
    overlaps(uint64_t start, uint64_t length) const
    {
        auto it = metadata_.upper_bound(start);
        return it != metadata_.end() && it->second < start + length;
    }

    std::expected<bytes_t, onion_import_error_t>
    read(onion_location_t where, std::size_t length)
    {
        where_ = where;
        if (length > buffer_.size() || !contains(where.offset, length))
            return reject(where, malformed);
        auto out = std::span(buffer_).first(length);
        auto n   = reader_(where.offset, out);
        if (!n)
            return std::unexpected(onion_import_error_t{where, std::move(n.error())});
        if (*n != length)
            return failure(*n < length ? errc_t::short_object : errc_t::io_error);
        return out;
    }

    status_t
    read_header()
    {
        auto bytes = read({header, 0}, 40);
        if (!bytes)
            return std::unexpected(std::move(bytes.error()));
        if (std::memcmp(bytes->data(), "OHDH", 4) != 0)
            return reject({header, 0}, malformed);
        if ((*bytes)[4] != std::byte{1})
            return reject({header, 4}, unsupported);
        if (!checksum_ok(*bytes))
            return reject({header, 36}, malformed);
        auto &s = snapshot_;
        s.flags = u32(*bytes, 4) >> 8;
        if (s.flags & 1)
            return reject({header, 5}, locked);
        if (s.flags & ~3u)
            return reject({header, 5}, unsupported);
        s.page_size = u32(*bytes, 8);
        if (!supported(s.page_size))
            return reject({header, 8}, unsupported);
        s.origin_eof   = u64(*bytes, 12);
        s.history_addr = u64(*bytes, 20);
        s.history_size = u64(*bytes, 28);
        if (s.history_addr < 40 || s.history_addr > size_)
            return reject({header, 20}, malformed);
        if (s.history_size < 20 || !contains(s.history_addr, s.history_size))
            return reject({header, 28}, malformed);
        metadata_.emplace(40, 0);
        metadata_.emplace(s.history_addr + s.history_size, s.history_addr);
        return {};
    }

    // The caller has already proved the exact table length inside its parent.
    template <class Visit>
    status_t
    read_table(onion_location_t at, uint64_t count, fletcher_t &sum, Visit visit)
    {
        for (uint64_t i = 0; i < count;) {
            const auto n     = std::min<uint64_t>(count - i, buffer_.size() / stride);
            auto       bytes = read(at, static_cast<std::size_t>(n) * stride);
            if (!bytes)
                return std::unexpected(std::move(bytes.error()));
            sum.add(*bytes); // Includes the stored inner checksums.
            while (!bytes->empty()) {
                where_          = at;
                const auto pair = bytes->first(stride);
                if (!checksum_ok(pair)) {
                    at.offset += 16;
                    return reject(at, malformed);
                }
                if (auto rc = visit(at, u64(pair, 0), u64(pair, 8)); !rc)
                    return rc;
                *bytes = bytes->subspan(stride);
                at.offset += stride;
                ++i;
                if (at.entry)
                    at.entry = i;
                else
                    at.slot = i;
            }
        }
        return {};
    }

    status_t
    trailer(onion_location_t at, fletcher_t &sum)
    {
        auto bytes = read(at, 4);
        if (!bytes)
            return std::unexpected(std::move(bytes.error()));
        if (sum.finish() != u32(*bytes, 0))
            return reject(at, malformed);
        return {};
    }

    status_t
    read_history()
    {
        const auto h = snapshot_.history_addr, length = snapshot_.history_size;
        auto       bytes = read({history, h}, 16);
        if (!bytes)
            return std::unexpected(std::move(bytes.error()));
        if (std::memcmp(bytes->data(), "OWHS", 4) != 0)
            return reject({history, h}, malformed);
        if (u32(*bytes, 4) != 1)
            return reject({history, h + 4}, unsupported);
        const auto count = u64(*bytes, 8);
        if (!exact_table(length - 20, count) || count > (size_ - 40 - length) / 68 ||
            count > records_.max_size() || count > metadata_.max_size() - metadata_.size())
            return reject({history, h + 8}, malformed);
        snapshot_.revision_count = count;
        fletcher_t sum;
        sum.add(*bytes);
        auto add_record = [&](onion_location_t at, uint64_t start, uint64_t size) -> status_t {
            if (start > size_)
                return reject(at, malformed);
            if (size < 68 || !contains(start, size)) {
                at.offset += 8;
                return reject(at, malformed);
            }
            if (overlaps(start, size))
                return reject(at, malformed);
            metadata_.emplace(start + size, start);
            records_.push_back({start, size});
            return {};
        };
        if (auto rc = read_table({pointer, h + 16, 0}, count, sum, add_record); !rc)
            return rc;
        return trailer({history, h + length - 4}, sum);
    }

    status_t
    read_record(interval_t range, uint64_t slot, bool selected)
    {
        const auto [a, length] = range;
        auto bytes             = read({record, a, slot}, 64);
        if (!bytes)
            return std::unexpected(std::move(bytes.error()));
        if (std::memcmp(bytes->data(), "ORRS", 4) != 0)
            return reject({record, a, slot}, malformed);
        if (u32(*bytes, 4) != 1)
            return reject({record, a + 4, slot}, unsupported);
        onion_record_t r{u64(*bytes, 8), u64(*bytes, 16), u64(*bytes, 40), {}};
        const auto     page_size = u32(*bytes, 48);
        const auto     count     = u64(*bytes, 52);
        const auto     comment   = u32(*bytes, 60);
        if (comment > length - 68)
            return reject({record, a + 60, slot}, malformed);
        if (!exact_table(length - 68 - comment, count) || (selected && count > r.entries.max_size()))
            return reject({record, a + 52, slot}, malformed);

        // Save only the first semantic error. A damaged record must not be
        // diagnosed as a valid but unsupported or inconsistent revision.
        std::optional<onion_import_error_t> issue;
        if (r.revision_num != slot)
            issue = onion_import_error_t{{record, a + 8, slot}, inconsistent};
        else if (!supported(page_size))
            issue = onion_import_error_t{{record, a + 48, slot}, unsupported};
        else if (page_size != snapshot_.page_size)
            issue = onion_import_error_t{{record, a + 48, slot}, inconsistent};

        fletcher_t sum;
        sum.add(*bytes);
        uint64_t previous    = 0;
        auto     check_entry = [&](onion_location_t at, uint64_t logical, uint64_t physical) -> status_t {
            if (issue)
                return {};
            if (!contains(physical, page_size) || overlaps(physical, page_size)) {
                at.offset += 8;
                issue = onion_import_error_t{at, malformed};
            }
            else if (logical % page_size || (*at.entry && logical <= previous) || logical >= r.logical_eof)
                issue = onion_import_error_t{at, inconsistent};
            else if (selected)
                r.entries.push_back({logical, physical});
            previous = logical;
            return {};
        };
        if (auto rc = read_table({entry, a + 64, slot, 0}, count, sum, check_entry); !rc)
            return rc;
        const auto end = a + length - 4;
        for (auto pos = end - comment; pos < end;) {
            const auto n     = std::min<uint64_t>(end - pos, buffer_.size());
            auto       chunk = read({record, pos, slot}, static_cast<std::size_t>(n));
            if (!chunk)
                return std::unexpected(std::move(chunk.error()));
            sum.add(*chunk);
            pos += n;
        }
        if (auto rc = trailer({record, end, slot}, sum); !rc)
            return rc;
        if (issue)
            return std::unexpected(std::move(*issue));
        if (selected)
            snapshot_.selected = std::move(r);
        return {};
    }

    uint64_t                         size_;
    const onion_reader_t            &reader_;
    onion_location_t                 where_{header, 0};
    std::array<std::byte, 16 * 1024> buffer_;
    std::map<uint64_t, uint64_t>     metadata_;
    std::vector<interval_t>          records_; // Slot order need not be physical order.
    onion_snapshot_t                 snapshot_{};
};

} // namespace

std::expected<onion_snapshot_t, onion_import_error_t>
parse_onion(std::uint64_t size, const onion_reader_t &read_exact, std::uint64_t public_revision)
{
    parser_t parser(size, read_exact);
    try {
        return parser.parse(public_revision);
    }
    catch (const std::bad_alloc &) {
        return parser.failure(errc_t::io_error);
    }
    catch (const std::length_error &) {
        return parser.failure(errc_t::io_error);
    }
}

} // namespace objstore
