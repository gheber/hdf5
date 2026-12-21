#include <algorithm>
#include <array>
#include <bitset>
#include <filesystem>
#include <fstream>
#include <new>
#include <string_view>

#include "objstore/hash.hpp"
#include "parser.hpp"
#include "store_test_common.hpp"

using namespace objstore;

namespace {

using enum onion_rejection_t;
using enum onion_structure_t;
using std::size_t;
using std::uint64_t;
using image_t = std::vector<std::byte>;

constexpr size_t                sidecar_size = 24995;
constexpr size_t                h            = 24855;
constexpr std::array<size_t, 6> starts{4125, 7908, 10879, 13762, 18329, 22212};
constexpr std::array<size_t, 6> lengths{2623, 2623, 2643, 2643, 2643, 2643};
constexpr std::array<size_t, 6> counts{127, 127, 128, 128, 128, 128};
constexpr std::array<size_t, 6> parents{0, 0, 1, 2, 3, 4};

image_t
fixture(const char *name, size_t size, std::string_view digest)
{
    std::ifstream stream(std::filesystem::path(ONION_FIXTURE_DIR) / name, std::ios::binary);
    image_t       bytes(size);
    CHECK(stream.read(reinterpret_cast<char *>(bytes.data()), size));
    CHECK(stream.peek() == std::char_traits<char>::eof());
    CHECK(sha256_hex(bytes).value() == digest);
    return bytes;
}

// Entirely independent of the parsed pointers. The parser gets only this
// read operation, never a file handle, base, payload or write operation.
struct ranges_t {
    const image_t            &image;
    std::bitset<sidecar_size> allowed, seen;

    explicit ranges_t(const image_t &bytes) : image(bytes)
    {
        auto allow = [&](size_t start, size_t length) {
            for (size_t i = 0; i < length; ++i)
                allowed.set(start + i);
        };
        allow(0, 40);
        allow(h, 140);
        for (size_t i = 0; i < starts.size(); ++i)
            allow(starts[i], lengths[i]);
        CHECK(allowed.count() == 15998);
    }

    result_t<size_t>
    operator()(uint64_t pos, std::span<std::byte> bytes)
    {
        CHECK(!bytes.empty() && bytes.size() <= 256 * 1024);
        CHECK(pos <= image.size() && bytes.size() <= image.size() - pos);
        if (pos >= 40 && pos < h)
            CHECK(seen.test(h + 139)); // No record before the history trailer.
        for (size_t i = 0; i < bytes.size(); ++i) {
            CHECK(allowed.test(pos + i));
            CHECK(!seen.test(pos + i));
            seen.set(pos + i);
        }
        std::copy_n(image.data() + pos, bytes.size(), bytes.data());
        return bytes.size();
    }
};

void
selections(const image_t &image)
{
    for (uint64_t revision = 0; revision <= 7; ++revision) {
        ranges_t reader(image);
        auto     parsed = parse_onion(image.size(), std::ref(reader), revision);
        CHECK(reader.seen == reader.allowed);
        if (revision == 7) {
            CHECK(!parsed && std::get<onion_rejection_t>(parsed.error().cause) == inconsistent);
            continue;
        }
        CHECK(parsed);
        CHECK(parsed->flags == 0 && parsed->page_size == 32 && parsed->origin_eof == 6064);
        CHECK(parsed->history_addr == h && parsed->history_size == 140 && parsed->revision_count == 6);
        if (!revision) {
            CHECK(!parsed->selected);
            continue;
        }
        const auto slot = revision - 1;
        CHECK(parsed->selected);
        const auto &r = *parsed->selected;
        CHECK(r.revision_num == slot && r.revision_num + 1 == revision);
        CHECK(r.parent_revision_num == parents[slot] && r.logical_eof == 9016);
        CHECK(r.entries.size() == counts[slot]);
        CHECK(std::ranges::is_sorted(r.entries, {}, &onion_entry_t::logical_address));
        auto it = std::ranges::find(r.entries, 8928, &onion_entry_t::logical_address);
        CHECK(it != r.entries.end() && it->physical_offset == 61);
        CHECK(r.entries.front().physical_offset == starts[slot] - 96);
        CHECK(r.entries.back().logical_address == 8992); // Partial final page.
    }
}

// Repair fixture mutations independently: accumulate the small fixture's
// complete sums in 64 bits, then reduce, preserving positive multiples of 65535.
void
seal(image_t &bytes, size_t start, size_t length)
{
    const auto end = start + length - 4;
    uint64_t   s = 0, t = 0;
    for (size_t i = start; i < end; i += 2) {
        s += 256 * std::to_integer<unsigned>(bytes[i]);
        if (i + 1 < end)
            s += std::to_integer<unsigned>(bytes[i + 1]);
        t += s;
    }
    auto       reduce   = [](uint64_t x) { return x ? 1 + (x - 1) % 65535 : 0; };
    const auto checksum = (reduce(t) << 16) + reduce(s);
    for (size_t i = 0; i < 4; ++i)
        bytes[end + i] = static_cast<std::byte>((checksum >> (8 * i)) & 255);
}

void
rejected(const image_t &bytes, onion_rejection_t reason, onion_location_t at, uint64_t revision = 1)
{
    ranges_t reader(bytes);
    auto     result = parse_onion(bytes.size(), std::ref(reader), revision);
    CHECK(!result && std::get<onion_rejection_t>(result.error().cause) == reason);
    const auto &where = result.error().where;
    CHECK(where.structure == at.structure && where.offset == at.offset);
    CHECK(where.slot == at.slot && where.entry == at.entry);
    if (at.structure == header && at.offset != 12)
        CHECK(reader.seen.count() == 40);
    if (at.structure == pointer || at.structure == history)
        CHECK(!reader.seen.test(starts[0]));
}

void
corruption(const image_t &image)
{
    auto bytes = image;
    bytes[5]   = std::byte{1};
    rejected(bytes, malformed, {header, 36}); // Lock bit is not yet trusted.
    seal(bytes, 0, 40);
    rejected(bytes, locked, {header, 5});
    bytes[5] = std::byte{0};
    bytes[7] = std::byte{1};
    seal(bytes, 0, 40);
    rejected(bytes, unsupported, {header, 5});

    bytes     = image;
    bytes[32] = std::byte{1}; // History size must not truncate to 140.
    seal(bytes, 0, 40);
    rejected(bytes, malformed, {header, 28});
    bytes     = image;
    bytes[16] = std::byte{1};
    bytes[5]  = std::byte{2};
    seal(bytes, 0, 40);
    ranges_t reader(bytes);
    auto     wide = parse_onion(bytes.size(), std::ref(reader), 0);
    CHECK(wide && wide->origin_eof == (uint64_t{1} << 32) + 6064 && wide->flags == 2);
    std::fill_n(bytes.begin() + 12, 8, std::byte{0});
    seal(bytes, 0, 40);
    rejected(bytes, inconsistent, {header, 12}, 0);

    bytes = image;
    bytes.back() ^= std::byte{1};
    rejected(bytes, malformed, {history, h + 136});
    bytes[h + 32] ^= std::byte{1};
    seal(bytes, h, 140);
    rejected(bytes, malformed, {pointer, h + 32, 0});

    // Neither a selected earlier revision nor the canonical file may skip
    // the last record. A bad outer checksum takes precedence over semantics.
    constexpr auto a = starts.back(), length = lengths.back();
    bytes = image;
    bytes[a + 8] ^= std::byte{1};
    rejected(bytes, malformed, {record, a + length - 4, 5});
    seal(bytes, a, length);
    rejected(bytes, inconsistent, {record, a + 8, 5}, 0);
    bytes = image;
    bytes[a + 64 + 16] ^= std::byte{1};
    seal(bytes, a, length);
    rejected(bytes, malformed, {entry, a + 80, 5, 0});
    bytes         = image;
    bytes[a + 84] = std::byte{0}; // Duplicate logical address zero.
    seal(bytes, a + 84, 20);
    seal(bytes, a, length);
    rejected(bytes, inconsistent, {entry, a + 84, 5, 1});
    bytes = image;
    std::fill_n(bytes.begin() + a + 72, 8, std::byte{0}); // Slice intersects header.
    seal(bytes, a + 64, 20);
    seal(bytes, a, length);
    rejected(bytes, malformed, {entry, a + 72, 5, 0});
}

void
operational_errors(const image_t &image)
{
    ranges_t reader(image);
    auto     read = [&](uint64_t pos, std::span<std::byte> out) -> result_t<size_t> {
        if (pos == starts[1])
            return std::unexpected(objstore::error_t{errc_t::not_found, "missing version"});
        return reader(pos, out);
    };
    auto result = parse_onion(image.size(), read, 1);
    CHECK(!result);
    const auto &failure = std::get<objstore::error_t>(result.error().cause);
    CHECK(failure.code == errc_t::not_found && failure.message == "missing version");
    CHECK(result.error().where.offset == starts[1] && result.error().where.slot == 1);

    auto short_read = [](uint64_t, std::span<std::byte> out) -> result_t<size_t> { return out.size() - 1; };
    result          = parse_onion(40, short_read, 0);
    CHECK(!result && std::get<objstore::error_t>(result.error().cause).code == errc_t::short_object);
    result = parse_onion(39, short_read, 0);
    CHECK(!result && std::get<onion_rejection_t>(result.error().cause) == malformed);
    result = parse_onion(40, {}, 0);
    CHECK(!result && std::get<objstore::error_t>(result.error().cause).code == errc_t::invalid_argument);
    auto exhausted = [](uint64_t, std::span<std::byte>) -> result_t<size_t> { throw std::bad_alloc{}; };
    result         = parse_onion(40, exhausted, 0);
    CHECK(!result && std::get<objstore::error_t>(result.error().cause).code == errc_t::io_error);
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        fixture("tst_onion_objs.h5", 6064,
                "fbdf0486bd68aceeddd29356a5efde8dd5ad6c3c6316521ee04404afeb770c4d");
        const auto image = fixture("tst_onion_objs.h5.onion", sidecar_size,
                                   "c9ca24b7fe57639d32667f4f465e976028b79246b4759ea60ef2e10877a0a957");
        selections(image);
        corruption(image);
        operational_errors(image);
    });
}
