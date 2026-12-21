#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace onion_fixtures {

using bytes_t = std::vector<std::byte>;

enum class layout_t { scratch, unaligned, shortened, adjacent, scattered };

// Public revision 1: /DS1 is 4x4 I32LE, value i+j except [0,0] = 42.
// Empty base means no importer binding. Only stock needs the ONIONEOF file.
struct fixture_t {
    std::uint32_t page_size;
    bytes_t       base, sidecar, expected;
    void          write_pair(const std::filesystem::path &canonical) const;
};

fixture_t make_hdf5(layout_t layout);

// Byte-only cases can specify wire addresses without allocating those ranges.
namespace wire {
struct revision_t {
    std::uint64_t                                        eof;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> entries;
    std::string                                          comment = std::string("test\0", 5);
    std::uint64_t                                        parent  = 0;
};

void put(bytes_t &bytes, std::size_t at, std::uint64_t value, unsigned width = 8);
void seal(bytes_t &bytes, std::size_t at, std::size_t length);
// Reserve the first 40 bytes, place payloads, then append records and history.
// For sparse inputs shift everything except the header by gap on the wire.
void finish(bytes_t &bytes, std::uint32_t page_size, std::uint64_t origin,
            const std::vector<revision_t> &records, std::uint32_t flags = 0, std::uint64_t gap = 0);
} // namespace wire
} // namespace onion_fixtures
