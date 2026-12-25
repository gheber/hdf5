#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <vector>

#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;
namespace fs = std::filesystem;

namespace {

// A whole snapshot smaller than one 8 MiB prefetch chunk: 80 pages of 64 KiB, EOF inside the last page.
constexpr std::size_t   page = 65536, pages = 80;
constexpr std::uint64_t eof_bytes = 5209400;
using bytes_t                     = std::vector<std::byte>;

struct fixture_t : base_fixture_t {
    commit_t                       snapshot = read_commit(*store, format_hex64(genesis)).value();
    node_t                         leaf;
    bytes_t                        payload = bytes_t(pages * page);
    std::array<std::size_t, pages> where{}; // Pack page holding each logical page.
    write_object_result_t          pack;

    explicit fixture_t(std::size_t extra_pages = 0, bool swap = false)
    {
        snapshot.page_log2 = 16;
        snapshot.eof       = eof_bytes;
        // Nonzero bytes everywhere, including the padding after EOF.
        for (std::size_t i = 0; i < payload.size(); ++i)
            payload[i] = static_cast<std::byte>((i / page * 7 + 13 * (i % page) + 5) & 255);
        auto stored = payload;
        stored.resize((pages + extra_pages) * page, std::byte{0x5a});
        pack = write_pack(*store, 16, stored).value();
        for (std::size_t i = 0; i < pages; ++i)
            where[i] = i;
        if (swap)
            std::swap(where[3], where[4]);
        for (std::size_t i = 0; i < pages; ++i)
            leaf.slots[i] = {slot_kind_t::page, pack.id, 64 + where[i] * page};
    }

    sha256_t
    save()
    {
        snapshot.op_id        = mint_id128().value();
        snapshot.height       = leaf.level + 1;
        snapshot.root_node_id = write_node(*store, leaf).value().id;
        return write_commit(*store, snapshot).value().id;
    }
    bytes_t
    expected() const
    {
        bytes_t all;
        for (std::size_t i = 0; i < pages; ++i)
            all.insert(all.end(), payload.begin() + where[i] * page, payload.begin() + (where[i] + 1) * page);
        all.resize(eof_bytes);
        return all;
    }
    fs::path
    pack_path() const
    {
        return dir.lineage_root() / "packs" / format_hex64(pack.id);
    }
};

engine_config_t
config(std::size_t cache_bytes = 8 * 1024 * 1024, page_validation_t v = page_validation_t::strict)
{
    engine_config_t c;
    c.page_cache_bytes = cache_bytes;
    c.page_locality    = page_locality_t::adaptive;
    c.page_validation  = v;
    return c;
}

// Warm the prefix as the VFD does: one read of the whole EOF with prefetching on.
eresult_t<void>
warm(session_t &r, std::uint64_t n = eof_bytes)
{
    if (auto set = r.set_eoa(n); !set)
        return set;
    bytes_t buf(n);
    r.set_prefetching(true);
    auto read = r.read(0, buf);
    r.set_prefetching(false);
    return read;
}

void
whole_snapshot_single_get(page_validation_t v)
{
    fixture_t       f;
    const auto      pin = f.save();
    counted_store_t calls(*f.store);
    auto            r          = session_t::open_commit(calls, pin, config(8 << 20, v)).value();
    const auto      reads_open = calls.reads, stats_open = calls.pack_stats;
    {
        auto w = warm(*r);
        if (!w)
            std::fprintf(stderr, "warm: %s\n", w.error().message.c_str());
        CHECK(w);
    }
    const auto s = r->read_stats();
    CHECK(s.prefetch_pages == pages && s.prefetch_admitted == pages && s.page_misses == 0);
    CHECK(s.coalesced_runs == 1 && s.coalesced_pages == pages);
    // One stat and one whole-object GET of header + 80 padded pages + 80 CRCs.
    CHECK(calls.pack_stats - stats_open == 1 && calls.ranges.empty());
    const auto reads_after_warm = calls.reads;
    std::fprintf(stderr, "warm reads=%u stats=%u\n", reads_after_warm - reads_open,
                 calls.pack_stats - stats_open);
    CHECK(reads_after_warm - reads_open ==
          3); // stat plus the checked whole-object read (local store counts two)

    // The cached partial final page serves demand reads, padding included. Strict mode still checks the pack.
    const auto exp = f.expected();
    bytes_t    out(eof_bytes, std::byte{0xa5});
    CHECK(r->read(0, out) && out == exp);
    const auto d = r->read_stats();
    std::fprintf(stderr, "demand hits=%llu used=%llu reads=%u\n", (unsigned long long)d.page_hits,
                 (unsigned long long)d.prefetch_used, calls.reads - reads_after_warm);
    CHECK(
        d.page_hits == pages && d.prefetch_used == pages &&
        (v == page_validation_t::strict ? calls.reads > reads_after_warm : calls.reads == reads_after_warm));
}

void
fallback(const char *why, fixture_t &f, std::size_t cache_bytes, std::uint64_t eoa = eof_bytes)
{
    std::fprintf(stderr, "fallback: %s\n", why);
    const auto      pin = f.save();
    counted_store_t calls(*f.store);
    auto            r      = session_t::open_commit(calls, pin, config(cache_bytes)).value();
    const auto      before = calls.reads;
    CHECK(warm(*r, eoa));
    const auto warm_reads = calls.reads - before;
    bytes_t    out(eoa, std::byte{0xa5});
    // One named vector: iterators of two separate expected() temporaries must never be paired.
    const auto exp = f.expected();
    CHECK(r->read(0, out) && out == bytes_t(exp.begin(), exp.begin() + eoa));
    // The shortcut costs exactly 3 store reads; every fallback costs more.
    std::fprintf(stderr, "  warm reads=%u\n", warm_reads);
    CHECK(warm_reads > 3);
}

void
damaged()
{
    fixture_t  f;
    const auto pin = f.save();
    { // CRC table entry of the last page.
        std::fstream file(f.pack_path(), std::ios::in | std::ios::out | std::ios::binary);
        const auto   at = 64 + pages * page + 4 * (pages - 1);
        char         b;
        CHECK(file.seekg(at).get(b));
        CHECK(file.seekp(at).put(b ^ 1));
        file.close();
        CHECK(file);
    }
    auto r = session_t::open_commit(*f.store, pin, config()).value();
    auto w = warm(*r);
    check_error(w, errc_t::corrupt);
    CHECK(r->read_stats().admissions == 0);
}

} // namespace

int
main()
{
    return run_test_main([] {
        whole_snapshot_single_get(page_validation_t::strict);
        whole_snapshot_single_get(page_validation_t::reuse);
        { // Offsets are not contiguous.
            fixture_t f(0, true);
            fallback("non contiguous offsets", f, 8 << 20);
        }
        { // The pack holds one more page than the snapshot maps: sizes differ, ordinary slice reads.
            fixture_t f(1);
            fallback("pack has an extra page", f, 8 << 20);
        }
        { // The cache cannot retain every page.
            fixture_t f;
            fallback("cache smaller than snapshot", f, (pages - 1) * page);
        }
        { // A prefix, not the whole snapshot.
            fixture_t f;
            fallback("prefix of the snapshot", f, 8 << 20, 40 * page);
        }
        damaged();
    });
}
