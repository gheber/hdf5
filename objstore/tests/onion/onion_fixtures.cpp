#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include "onion_fixtures.hpp"

namespace onion_fixtures {
using std::byte;
using std::size_t;
using std::uint32_t;
using std::uint64_t;

namespace wire {
void
put(bytes_t &bytes, size_t at, uint64_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i, value >>= 8)
        bytes.at(at + i) = byte(value & 255);
}

// Independent one-shot Fletcher: weight each big-endian word by the number
// of partial sums that contain it. Keep positive multiples of 65535 nonzero.
void
seal(bytes_t &bytes, size_t at, size_t length)
{
    const auto end = at + length - 4;
    uint64_t   s = 0, t = 0;
    for (auto i = at; i < end; i += 2) {
        unsigned word = std::to_integer<unsigned>(bytes.at(i)) << 8;
        if (i + 1 < end)
            word += std::to_integer<unsigned>(bytes.at(i + 1));
        s += word;
        t += uint64_t(word) * ((end - i + 1) / 2);
    }
    auto reduce = [](uint64_t x) { return x ? (x - 1) % 65535 + 1 : 0; };
    put(bytes, end, (reduce(t) << 16) | reduce(s), 4);
}

void
finish(bytes_t &bytes, uint32_t page_size, uint64_t origin, const std::vector<revision_t> &records,
       uint32_t flags, uint64_t gap)
{
    auto pair = [&](uint64_t first, uint64_t second) {
        const auto pos = bytes.size();
        bytes.resize(pos + 20);
        put(bytes, pos, first);
        put(bytes, pos + 8, second);
        seal(bytes, pos, 20);
    };
    std::vector<std::pair<size_t, size_t>> locations;
    for (const auto &r : records) {
        const auto a = bytes.size();
        bytes.resize(a + 64);
        std::memcpy(bytes.data() + a, "ORRS", 4);
        put(bytes, a + 4, 1, 4);
        put(bytes, a + 8, locations.size());
        put(bytes, a + 16, r.parent);
        std::memcpy(bytes.data() + a + 24, "20240101T000000", 16);
        put(bytes, a + 40, r.eof);
        put(bytes, a + 48, page_size, 4);
        put(bytes, a + 52, r.entries.size());
        put(bytes, a + 60, r.comment.size(), 4);
        for (auto [logical, physical] : r.entries)
            pair(logical, physical + gap);
        for (char c : r.comment)
            bytes.push_back(byte(c));
        bytes.resize(bytes.size() + 4);
        seal(bytes, a, bytes.size() - a);
        locations.emplace_back(a, bytes.size() - a);
    }
    const auto h = bytes.size();
    bytes.resize(h + 16);
    std::memcpy(bytes.data() + h, "OWHS", 4);
    put(bytes, h + 4, 1, 4);
    put(bytes, h + 8, records.size());
    for (auto [start, length] : locations)
        pair(start + gap, length);
    bytes.resize(bytes.size() + 4);
    seal(bytes, h, bytes.size() - h);

    std::memcpy(bytes.data(), "OHDH", 4);
    put(bytes, 4, 1 | (flags << 8), 4);
    put(bytes, 8, page_size, 4);
    put(bytes, 12, origin);
    put(bytes, 20, h + gap);
    put(bytes, 28, bytes.size() - h);
    seal(bytes, 0, 40);
}
} // namespace wire

fixture_t
make_hdf5(layout_t layout)
{
    using enum layout_t;
    const bool     full = layout == adjacent || layout == scattered;
    const uint32_t page = full ? 4096 : 512;
    fixture_t      f{page, {}, bytes_t(full ? page : 61), bytes_t(6064)};
    auto          &image = f.expected;
    std::ifstream  seed(std::filesystem::path(ONION_FIXTURE_DIR) / "tst_onion_objs.h5", std::ios::binary);
    if (!seed.read(reinterpret_cast<char *>(image.data()), image.size()) ||
        seed.peek() != std::char_traits<char>::eof())
        throw std::runtime_error("expected 6064-byte canonical Onion seed");

    // The pinned v0 superblock has an absolute u64 EOF at 40 and no checksum.
    // Only extend unallocated space. The unfiltered chunk is at 0xe68.
    if (layout == unaligned || layout == shortened)
        f.base = image;
    if (layout == shortened) {
        f.base.resize(8192, byte{0xd3});
        wire::put(f.base, 40, f.base.size());
    }
    if (layout == unaligned) {
        image.resize(8199);
        image.back() = byte{0x7b};
    }
    if (full) {
        const auto start = image.size();
        image.resize(256 * page);
        // Make every slice distinct, even where HDF5 has no objects.
        for (size_t i = start; i < image.size(); ++i)
            image[i] = byte((i * 29 + i / page + 73) & 255);
    }
    wire::put(image, 40, image.size());
    wire::put(image, 3688, 42, 4);

    wire::revision_t revision{image.size(), {}};
    for (size_t i = 0; i < image.size(); i += page) {
        const auto visible = std::min<size_t>(page, image.size() - i);
        // Omit unchanged pages, including all-zero holes past the canonical file.
        bool changed = full;
        for (size_t j = i; !changed && j < i + visible; ++j)
            changed = image[j] != (j < f.base.size() ? f.base[j] : byte{});
        if (!changed)
            continue;
        // Multiplication by 17 permutes all 256 slots without adjacent neighbours.
        const auto p = layout == scattered ? page + (17 * i) % image.size() : f.sidecar.size();
        f.sidecar.resize(std::max(p + page, f.sidecar.size()), byte{0xa5});
        std::copy_n(image.begin() + i, visible, f.sidecar.begin() + p);
        revision.entries.emplace_back(i, p);
    }
    wire::finish(f.sidecar, page, f.base.size(), {revision}, full ? 2 : 0);
    return f;
}

void
fixture_t::write_pair(const std::filesystem::path &canonical) const
{
    auto write = [](const std::filesystem::path &path, const void *data, size_t length) {
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(path, std::ios::binary);
        out.write(static_cast<const char *>(data), length);
        out.close();
    };
    if (base.empty())
        write(canonical, "ONIONEOF", 8);
    else
        write(canonical, base.data(), base.size());
    write(canonical.string() + ".onion", sidecar.data(), sidecar.size());
}
} // namespace onion_fixtures
