#include "scoped.hpp"

namespace scoped {
namespace {
// Version 1, little endian, no implicit padding. Both node types end with a u32
// CRC-32C of all preceding bytes. IDs are raw SHA-256 bytes in digest order.
// SCDR: magic[4], version:u16, page_log2:u8, level:u8, clipped eof:u64, count:u32,
// first:u32, 40 zero bytes, then count (first:u32, width:u32, kind:u32, id[32]).
// SCCH: magic[4], version:u16, page_log2:u8, kind:u8, then six u32 fields:
// first, width, valid, dictionary count, record count, zero. Dictionary entries
// are (id[32], physical pages:u32) in first-use order. Dense records cover valid
// slots: (one-based dictionary index:u16, ordinal:u16, crc:u32), all zero for
// holes. Sparse records prefix each mapped record with its increasing slot:u16.
// The smaller form wins, dense on ties. Entirely empty groups are directory holes.
constexpr u32 directory_magic = 0x52444353, child_magic = 0x48434353;

void
put(bytes_t &b, u64 x, unsigned n = 4)
{
    for (unsigned i = 0; i < n; ++i)
        b.push_back(std::byte((x >> (8 * i)) & 255));
}
void
put_id(bytes_t &b, const sha256_t &id)
{
    for (auto x : id)
        b.push_back(std::byte(x));
}
u64
get(view_t b, std::size_t pos, unsigned n = 4)
{
    u64 x = 0;
    for (unsigned i = 0; i < n; ++i)
        x |= u64(b[pos + i]) << (8 * i);
    return x;
}
sha256_t
get_id(view_t b, std::size_t pos)
{
    sha256_t id;
    for (auto &x : id)
        x = std::uint8_t(b[pos++]);
    return id;
}
bytes_t
header(u32 magic, unsigned kind)
{
    bytes_t b;
    put(b, magic);
    put(b, 1, 2);
    put(b, page_log2, 1);
    put(b, kind, 1);
    return b;
}
void
check(view_t b, std::size_t size, u32 magic)
{
    need(b.size() >= size + 4, errc_t::short_object, "short scoped node");
    need(b.size() <= k_max_node_bytes && get(b, 0) == magic && get(b, 4, 2) == 1 && get(b, 6, 1) == page_log2,
         "invalid scoped header");
    need(get(b, b.size() - 4) == crc32c(b.first(b.size() - 4)), "scoped node CRC");
}
bool
geometry(u32 first, u32 width)
{
    return (width == 1 || width == 2 || width == 4) && first % width == 0;
}
void
validate(const directory_t &d, errc_t code)
{
    need(d.eof <= max_eof && d.level <= max_level && d.entries.size() <= dir_max_entries, code,
         "directory bounds");
    const auto span   = dir_leaves(d.level);
    const auto stride = d.level ? dir_leaves(d.level - 1) : 1;
    need(d.first % span == 0 && (d.eof ? d.first < d.leaves() : !d.first && !d.level) &&
             d.leaves() <= d.first + span,
         code, "directory window");
    u64  next = d.first;
    bool hole = false;
    for (const auto &e : d.entries) {
        need(e.first == next && next < d.leaves() && e.width, code, "directory coverage");
        next += e.width;
        if (e.kind == kind_t::hole)
            need(!hole && e.id == sha256_t{} && next <= d.leaves() &&
                     (next == d.leaves() || next % stride == 0),
                 code, "invalid hole");
        else if (d.level)
            need(e.kind == kind_t::directory && e.id != sha256_t{} &&
                     next == std::min<u64>(u64(e.first) + stride, d.leaves()),
                 code, "invalid directory link");
        else
            need((e.kind == kind_t::dense || e.kind == kind_t::sparse) && geometry(e.first, e.width) &&
                     e.id != sha256_t{},
                 code, "invalid child entry");
        hole = e.kind == kind_t::hole;
    }
    need(next >= d.leaves(), code, "incomplete directory");
}
} // namespace

u32
valid_pages(const directory_t &d, const entry_t &e)
{
    const u64 start = u64(e.first) * leaf_pages;
    need(d.eof <= max_eof && start < d.pages() && geometry(e.first, e.width), "invalid child range");
    return u32(std::min(d.pages() - start, u64(e.width) * leaf_pages));
}

bytes_t
encode_directory(const directory_t &d)
{
    need(d.entries.size() <= dir_max_entries, errc_t::unsupported, "directory capacity exceeded");
    validate(d, errc_t::invalid_argument);
    auto b = header(directory_magic, d.level);
    put(b, d.eof, 8);
    put(b, d.entries.size());
    put(b, d.first);
    b.resize(dir_header);
    for (const auto &e : d.entries) {
        put(b, e.first);
        put(b, e.width);
        put(b, unsigned(e.kind));
        put_id(b, e.id);
    }
    put(b, crc32c(b));
    return b;
}

directory_t
decode_directory(view_t b)
{
    check(b, dir_header, directory_magic);
    const auto count = get(b, 16);
    need(count <= dir_max_entries && b.size() == dir_header + count * dir_entry + 4 &&
             std::all_of(b.begin() + 24, b.begin() + dir_header, [](auto x) { return x == std::byte{}; }),
         "directory length or reserved bits");
    directory_t d;
    d.eof   = get(b, 8, 8);
    d.first = u32(get(b, 20));
    d.level = unsigned(get(b, 7, 1));
    for (std::size_t pos = dir_header; pos < b.size() - 4; pos += dir_entry) {
        need(get(b, pos + 8) <= unsigned(kind_t::directory), "invalid directory tag");
        d.entries.push_back(
            {u32(get(b, pos)), u32(get(b, pos + 4)), kind_t(get(b, pos + 8)), get_id(b, pos + 12)});
    }
    validate(d, errc_t::corrupt);
    return d;
}

std::optional<encoded_child_t>
encode_child(const child_t &c)
{
    constexpr auto bad = errc_t::invalid_argument;
    need(geometry(c.first, c.width) && c.valid && c.valid <= c.width * leaf_pages &&
             c.valid == c.pages.size() && u64(c.first) * leaf_pages + c.valid <= max_eof / page_bytes,
         bad, "invalid child geometry");
    std::map<sha256_t, u32>                 indices;
    std::map<std::pair<u32, unsigned>, u32> checksums;
    std::vector<const page_ref_t *>         dict;
    u32                                     mapped = 0;
    for (const auto &p : c.pages) {
        if (!p.mapped) {
            need(p.pack == sha256_t{} && !p.pack_pages && !p.ordinal && !p.crc, bad, "dirty hole");
            continue;
        }
        ++mapped;
        need(p.pack != sha256_t{} && p.ordinal < p.pack_pages && p.pack_pages <= pack_pages, bad,
             "invalid pack reference");
        auto [it, added] = indices.emplace(p.pack, u32(dict.size() + 1));
        if (added)
            dict.push_back(&p);
        need(dict[it->second - 1]->pack_pages == p.pack_pages, bad, "conflicting pack sizes");
        auto [crc, fresh] = checksums.emplace(std::pair{it->second, p.ordinal}, p.crc);
        need(fresh || crc->second == p.crc, bad, "conflicting page CRCs");
    }
    need(mapped != 0, bad, "empty child");
    const bool sparse = mapped * sparse_rec < c.valid * dense_rec;
    const auto kind   = sparse ? kind_t::sparse : kind_t::dense;
    const auto size =
        child_header + dict.size() * dict_entry + 4 + (sparse ? mapped * sparse_rec : c.valid * dense_rec);
    if (size > k_max_node_bytes)
        return std::nullopt;
    auto b = header(child_magic, unsigned(kind));
    put(b, c.first);
    put(b, c.width);
    put(b, c.valid);
    put(b, dict.size());
    put(b, sparse ? mapped : c.valid);
    put(b, 0);
    for (auto p : dict) {
        put_id(b, p->pack);
        put(b, p->pack_pages);
    }
    for (u32 i = 0; i < c.valid; ++i) {
        const auto &p = c.pages[i];
        if (sparse && !p.mapped)
            continue;
        if (sparse)
            put(b, i, 2);
        put(b, p.mapped ? indices.at(p.pack) : 0, 2);
        put(b, p.ordinal, 2);
        put(b, p.crc);
    }
    put(b, crc32c(b));
    return encoded_child_t{kind, std::move(b)};
}

child_t
decode_child(view_t b, const entry_t &e, u32 valid)
{
    check(b, child_header, child_magic);
    const bool sparse = e.kind == kind_t::sparse;
    need((sparse || e.kind == kind_t::dense) && get(b, 7, 1) == unsigned(e.kind) && get(b, 8) == e.first &&
             get(b, 12) == e.width && get(b, 16) == valid && geometry(e.first, e.width) && valid &&
             valid <= e.width * leaf_pages && !get(b, 28) &&
             u64(e.first) * leaf_pages + valid <= max_eof / page_bytes,
         "child binding mismatch");
    const auto packs = get(b, 20), records = get(b, 24);
    const auto stride = sparse ? sparse_rec : dense_rec;
    need(packs && packs <= records && records <= valid && (sparse || records == valid) &&
             b.size() == child_header + packs * dict_entry + records * stride + 4,
         "child length");
    child_t     c{e.kind, e.first, e.width, valid, std::vector<page_ref_t>(valid)};
    std::size_t pos = child_header + packs * dict_entry;
    for (u32 i = 0; i < records; ++i) {
        const auto slot = sparse ? get(b, pos, 2) : i;
        if (sparse)
            pos += 2;
        const auto index = get(b, pos, 2);
        need(slot < valid && index <= packs, "child record out of bounds");
        if (index) {
            const auto base = child_header + (index - 1) * dict_entry;
            c.pages[slot]   = {get_id(b, base), u32(get(b, base + 32)), unsigned(get(b, pos + 2, 2)),
                               u32(get(b, pos + 4)), true};
        }
        pos += dense_rec;
    }
    // Canonical comparison also rejects unused/duplicate dictionary entries, unordered
    // or repeated slots, nonzero hole fields, and nonminimal representation choices.
    try {
        auto canonical = encode_child(c);
        need(canonical && std::ranges::equal(canonical->bytes, b), "noncanonical scoped child");
    }
    catch (const failure_t &f) {
        fail(errc_t::corrupt, f.what());
    }
    return c;
}
} // namespace scoped
