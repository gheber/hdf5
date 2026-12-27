#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "store_test_common.hpp"

namespace {

constexpr std::uint64_t first_oversized_ref = 81;
constexpr std::uint64_t large_ref_size      = 1ULL << 20;
using small_ref_counts_t                    = std::array<std::size_t, 2>;

// Guard the existing byte-vector storage requests through scalar operator new on
// this thread. This is not a check of other allocators or of chunked reads.
struct allocation_watch_t {
    static inline thread_local std::uint64_t       minimum;
    static inline thread_local bool                attempted;
    static inline thread_local small_ref_counts_t *small_counts;
    static inline thread_local bool                record_small;

    explicit allocation_watch_t(std::uint64_t size, small_ref_counts_t *counts, bool record)
    {
        minimum      = size;
        attempted    = false;
        small_counts = counts;
        record_small = record;
    }

    ~allocation_watch_t()
    {
        minimum      = 0;
        small_counts = nullptr;
    }

    static bool
    rejects(std::size_t size)
    {
        if (!minimum)
            return false;
        if (size >= minimum)
            return true;
        if (!small_counts || size < first_oversized_ref || size > first_oversized_ref + 1)
            return false;
        auto &count = (*small_counts)[size - first_oversized_ref];
        if (record_small)
            ++count;
        else if (count)
            --count;
        else
            return true;
        return false;
    }
};

// Check the attempt after disarming, even if the store caught bad_alloc.
auto
check_allocations(std::uint64_t size, auto call, small_ref_counts_t *counts = nullptr, bool record = false)
{
    auto result = [&] {
        const allocation_watch_t watch(size, counts, record);
        return call();
    }();
    CHECK(!allocation_watch_t::attempted);
    return result;
}

} // namespace

void *
operator new(std::size_t size)
{
    if (allocation_watch_t::rejects(size)) {
        allocation_watch_t::attempted = true;
        throw std::bad_alloc{};
    }
    if (void *p = std::malloc(size ? size : 1))
        return p;
    throw std::bad_alloc{};
}

void
operator delete(void *p) noexcept
{
    std::free(p);
}

void
operator delete(void *p, std::size_t) noexcept
{
    std::free(p);
}

namespace {

using namespace objstore;
namespace fs  = std::filesystem;
using bytes_t = std::vector<std::byte>;

constexpr std::size_t page_size = 4096;
constexpr auto        pack      = immutable_kind_t::pack;

struct fixture_t {
    objstore_test::scratch_dir_t   dir{"integrity"};
    std::unique_ptr<local_store_t> store =
        local_store_t::open({dir.lineage_root(), dir.external_root()}).value();

    fs::path
    put(immutable_kind_t kind, const std::string &id, const bytes_t &bytes) const
    {
        const auto receipt = store->put_immutable(kind, id, bytes).value();
        CHECK(receipt.created && receipt.size == bytes.size());
        CHECK(store->get_immutable(kind, id, UINT64_MAX) == bytes);
        return dir.lineage_root() / kind_prefix(kind) / id;
    }
};

bool
fails(const auto &result, errc_t code)
{
    return !result && result.error().code == code;
}

std::string
object_id(const bytes_t &bytes)
{
    const auto digest = sha256(bytes);
    CHECK(digest);
    return format_hex64(*digest);
}

void
flip_bit(const fs::path &path, std::size_t offset, std::byte original)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    const auto changed = original ^ std::byte{1};
    const auto written = ::pwrite(fd, &changed, 1, static_cast<off_t>(offset));
    CHECK(::close(fd) == 0);
    CHECK(written == 1);
}

void
make_sparse(const fs::path &path, std::uint64_t size)
{
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    CHECK(::close(fd) == 0);
    fs::resize_file(path, size);
    CHECK(fs::file_size(path) == size);
}

void
check_page(object_store_t &store, const std::string &id, const bytes_t &original, std::size_t index,
           errc_t expected, pack_header_cache_t &cache)
{
    const auto                       offset = k_pack_header_bytes + index * page_size;
    std::array<std::byte, page_size> out;
    out.fill(std::byte{0xa5});
    const auto before = out;
    const auto result = read_pack_page(store, id, offset, page_size, out, &cache);
    if (expected == errc_t::ok) {
        CHECK(result);
        CHECK(std::ranges::equal(out, std::span(original).subspan(offset, page_size)));
    }
    else {
        CHECK(fails(result, expected));
        CHECK(out == before);
    }
}

void
check_cold_page(object_store_t &store, const std::string &id, const bytes_t &original, std::size_t index,
                errc_t expected)
{
    pack_header_cache_t cache;
    check_page(store, id, original, index, expected, cache);
}

void
test_storage_faults(immutable_kind_t kind, auto read, const bytes_t &bytes, std::size_t header_size,
                    std::size_t body_bit_offset)
{
    const auto id = object_id(bytes);
    // Keep the original key: a digest check before the length check would misclassify truncations.
    auto fault = [&](auto mutate, errc_t expected) {
        fixture_t  f;
        const auto path = f.put(kind, id, bytes);
        CHECK(read(*f.store, id));
        mutate(path);
        CHECK(fails(read(*f.store, id), expected));
        if (kind == pack)
            check_cold_page(*f.store, id, bytes, 0, expected);
    };
    fault([](const auto &path) { CHECK(fs::remove(path)); }, errc_t::not_found);
    for (auto length : {header_size / 2, header_size + (bytes.size() - header_size) / 2, bytes.size() - 1})
        fault([&](const auto &path) { fs::resize_file(path, length); }, errc_t::short_object);
    fault([&](const auto &path) { fs::resize_file(path, bytes.size() + 1); }, errc_t::corrupt);

    // Also remove the digest mismatch as a possible reason to reject the extra byte.
    {
        fixture_t f;
        auto      extra = bytes;
        extra.push_back(std::byte{});
        const auto key = object_id(extra);
        // Only a dense node already occupies the entire class limit.
        CHECK(f.store->put_immutable(kind, key, extra).value().created);
        if (kind == immutable_kind_t::node) {
            const auto raw = f.store->get_immutable(kind, key, UINT64_MAX);
            if (bytes.size() == k_max_node_bytes)
                CHECK(fails(raw, errc_t::corrupt));
            else
                CHECK(raw == extra);
        }
        CHECK(fails(read(*f.store, key), errc_t::corrupt));
    }
    {
        fixture_t  f;
        const auto path = f.put(kind, id, bytes);
        flip_bit(path, body_bit_offset, bytes.at(body_bit_offset));
        CHECK(fails(read(*f.store, id), errc_t::corrupt));
        if (kind == pack) {
            check_cold_page(*f.store, id, bytes, 1, errc_t::corrupt);
            check_cold_page(*f.store, id, bytes, 0, errc_t::ok);
            check_cold_page(*f.store, id, bytes, 2, errc_t::ok);
        }
    }
}

void
test_checksums(immutable_kind_t kind, auto read, const bytes_t &bytes, std::size_t crc_offset)
{
    const auto id = object_id(bytes);
    {
        fixture_t f;
        auto      wrong_id = id;
        wrong_id.back()    = id.back() == '0' ? '1' : '0';
        CHECK(validate_object_id(wrong_id) && wrong_id != id);
        f.put(kind, wrong_id, bytes);
        CHECK(fails(read(*f.store, wrong_id), errc_t::corrupt));
        if (kind == pack)
            check_cold_page(*f.store, wrong_id, bytes, 1, errc_t::ok);
    }
    {
        fixture_t f;
        auto      bad = bytes;
        bad.at(crc_offset) ^= std::byte{1};
        const auto key = object_id(bad);
        CHECK(key != id);
        f.put(kind, key, bad);
        CHECK(fails(read(*f.store, key), errc_t::corrupt));
        if (kind == pack)
            check_cold_page(*f.store, key, bytes, 1, errc_t::corrupt);
    }
}

void
test_compact_reads(const bytes_t &bytes)
{
    fixture_t   f;
    const auto  id   = object_id(bytes);
    const auto  path = f.put(pack, id, bytes);
    leaf_pack_t leaf{};
    leaf.id     = sha256(bytes).value();
    leaf.header = decode_pack_header(bytes).value();
    leaf.crcs.assign(bytes.end() - 12, bytes.end());
    leaf.table_digest = sha256(leaf.crcs).value();
    pack_header_cache_t cache;
    cache.join_prefix = cache.reuse_crc = true;
    bytes_t out(page_size, std::byte{0xa5});
    auto    compact = [&] {
        return read_pack_page(*f.store, id, k_pack_header_bytes, page_size, out, &cache, 1, &leaf);
    };
    flip_bit(path, 0, bytes.front());
    flip_bit(path, bytes.size() - 12, bytes[bytes.size() - 12]);
    CHECK(compact());
    CHECK(std::ranges::equal(out, std::span(bytes).subspan(k_pack_header_bytes, page_size)));
    CHECK(cache.by_pack_id.empty() && cache.crc_tables.empty());
    check_page(*f.store, id, bytes, 0, errc_t::corrupt, cache);
    cache.by_pack_id.emplace(id, pack_header_t{12, 1});
    cache.save_crc(id, bytes_t(12));
    CHECK(compact());
    CHECK(check_warm_pack_range(*f.store, id, k_pack_header_bytes, page_size, 3, cache, false, &leaf));
    CHECK(fails(check_warm_pack_range(*f.store, id, k_pack_header_bytes, page_size, 4, cache, true, &leaf),
                errc_t::corrupt));
    const auto before = out;
    leaf.crcs.front() ^= std::byte{1};
    CHECK(fails(compact(), errc_t::corrupt) && out == before);
    leaf.crcs.front() ^= std::byte{1};
    CHECK(cache.by_pack_id.at(id).page_count == 1 && cache.find_crc(id).size() == 12);
    bytes_t run(2 * page_size);
    flip_bit(path, k_pack_header_bytes + 2 * page_size, bytes[k_pack_header_bytes + 2 * page_size]);
    CHECK(fails(
        read_pack_pages(*f.store, id, k_pack_header_bytes + page_size, page_size, 2, run, nullptr, 1, &leaf),
        errc_t::corrupt));
    fs::resize_file(path, bytes.size() + 1);
    CHECK(fails(compact(), errc_t::corrupt));
    fs::resize_file(path, bytes.size() - 1);
    CHECK(fails(compact(), errc_t::short_object));
    CHECK(fails(check_warm_pack_range(*f.store, id, k_pack_header_bytes, page_size, 1, cache, false, &leaf),
                errc_t::short_object));
    CHECK(check_warm_pack_range(*f.store, id, k_pack_header_bytes, page_size, 1, cache, true, &leaf));
    CHECK(fs::remove(path));
    CHECK(fails(compact(), errc_t::not_found) && out == before);
}

void
test_warm_cache(const bytes_t &bytes)
{
    test_compact_reads(bytes);
    const auto id = object_id(bytes);
    for (bool truncate : {true, false}) {
        fixture_t           f;
        const auto          path = f.put(pack, id, bytes);
        pack_header_cache_t cache;
        check_page(*f.store, id, bytes, 0, errc_t::ok, cache);
        const auto header = cache.by_pack_id.at(id);
        CHECK(header.page_log2 == 12 && header.page_count == 3);
        // Neither page 0 nor its CRC changes. Only a fresh size check can detect this.
        fs::resize_file(path, truncate ? bytes.size() - 1 : bytes.size() + 1);
        check_page(*f.store, id, bytes, 0, truncate ? errc_t::short_object : errc_t::corrupt, cache);
    }
}

void
test_ceilings(immutable_kind_t kind, auto read, std::uint64_t one_over, std::uint64_t large)
{
    const std::string id(64, 'a');
    for (auto size : {one_over, large}) {
        fixture_t f;
        make_sparse(f.dir.lineage_root() / kind_prefix(kind) / id, size);
        CHECK(f.store->stat_immutable(kind, id).value().size == size);
        CHECK(fails(check_allocations(size, [&] { return read(*f.store, id); }), errc_t::corrupt));
        // A later decoder failure on the sparse zero bytes is not evidence of a backend ceiling.
        const auto raw =
            check_allocations(size, [&] { return f.store->get_immutable(kind, id, UINT64_MAX); });
        CHECK(fails(raw, errc_t::corrupt));
    }
}

void
test_immutables()
{
    bytes_t pages(3 * page_size);
    for (std::size_t i = 0; i < pages.size(); ++i)
        pages[i] = static_cast<std::byte>(i % 127 + i / page_size);
    const auto encoded = encode_pack(12, pages).value();
    CHECK(encoded.size() == k_pack_header_bytes + pages.size() + 12);
    test_storage_faults(pack, read_pack, encoded, k_pack_header_bytes, k_pack_header_bytes + page_size + 17);
    // Corrupt page 1's CRC, not the header or page 0's checksum.
    test_checksums(pack, read_pack, encoded, k_pack_header_bytes + pages.size() + 4);
    {
        fixture_t  f;
        const auto id   = object_id(encoded);
        const auto path = f.put(pack, id, encoded);
        flip_bit(path, k_pack_header_bytes - 1, encoded[k_pack_header_bytes - 1]);
        check_cold_page(*f.store, id, encoded, 0, errc_t::corrupt);
    }
    test_warm_cache(encoded);
    test_ceilings(pack, read_pack, 301'989'953, 1ULL << 40);

    constexpr auto node_kind = immutable_kind_t::node;
    node_t         node;
    node.slots[0]   = {slot_kind_t::page, sha256(encoded).value(), k_pack_header_bytes};
    const auto leaf = encode_node(node).value();
    // Flip an ID byte outside both CRCs. Only the object digest detects it.
    test_storage_faults(node_kind, read_node, leaf, k_node_header_bytes, 72);
    test_checksums(node_kind, read_node, leaf, k_node_header_bytes - 4);
    test_checksums(node_kind, read_node, leaf, k_node_header_bytes); // Bitmap under a matching digest.
    node.slots.fill(node.slots[0]);
    const auto dense = encode_node(node).value();
    CHECK(dense.size() == k_max_node_bytes);
    test_storage_faults(node_kind, read_node, dense, k_node_header_bytes, 40);
    test_checksums(node_kind, read_node, dense, k_node_header_bytes - 4);
    test_ceilings(node_kind, read_node, 12'321, 1ULL << 30);

    commit_t commit;
    commit.branch              = "main";
    commit.op_id               = {1};
    commit.provenance          = "integrity";
    const auto     record      = encode_commit(commit).value();
    constexpr auto commit_kind = immutable_kind_t::commit;
    test_storage_faults(commit_kind, read_commit, record, k_commit_header_bytes, record.size() - 5);
    test_checksums(commit_kind, read_commit, record, record.size() - k_commit_crc_bytes);
    test_ceilings(commit_kind, read_commit, 14'828, 1ULL << 30);
}

void
test_v2_objects()
{
    fixture_t      f;
    constexpr auto kind = immutable_kind_t::commit;
    commit_t       commit;
    commit.op_id = {1};
    commit.branch.assign(255, 'b');
    commit.base = commit_base_binding_t{std::string(4096, 'k'), std::string(1024, 'v'), 4096, sha256_t{1}};
    commit.provenance.assign(4096, 'p');
    auto oversized = encode_commit(commit).value();
    CHECK(oversized.size() == 9'659);
    oversized.push_back(std::byte{});
    const auto id = object_id(oversized);
    f.put(kind, id, oversized); // Raw reads now allow 9660 bytes, typed v1 reads still reject it.
    CHECK(fails(read_commit(*f.store, id), errc_t::corrupt));

    commit.onion_v1 =
        commit_base_binding_t{std::string(4096, 's'), std::string(1024, 'w'), 10000, sha256_t{2}};
    commit.external_pack_count = 1;
    const auto binding         = onion_binding_id(*commit.onion_v1).value();
    node_t     leaf;
    leaf.slots[0]         = {slot_kind_t::external_page, binding, 61};
    leaf.slots[1]         = {slot_kind_t::page, sha256_t{3}, 64};
    const auto leaf_bytes = encode_node(leaf).value();
    test_storage_faults(immutable_kind_t::node, read_node, leaf_bytes, k_node_header_bytes, 72);
    test_checksums(immutable_kind_t::node, read_node, leaf_bytes, 28);
    const auto child = write_node(*f.store, leaf).value();
    node_t     root;
    root.level          = 1;
    root.slots[0]       = {slot_kind_t::child, child.id, 0};
    commit.height       = 2;
    commit.root_node_id = write_node(*f.store, root).value().id;
    commit.eof          = 8192;
    const auto record   = encode_commit(commit).value();
    CHECK(record.size() == 14'827);
    test_storage_faults(kind, read_commit, record, k_commit_header_bytes, record.size() - 5);
    test_checksums(kind, read_commit, record, record.size() - 4);
    const auto written = write_commit(*f.store, commit).value();
    CHECK(f.store->get_immutable(kind, written.id_hex, UINT64_MAX) == record);
    const auto loaded = read_commit(*f.store, written.id_hex).value();
    CHECK(loaded.onion_v1 && loaded.external_pack_count == 1);
    const auto parent = read_node(*f.store, format_hex64(loaded.root_node_id)).value();
    CHECK(parent.level == 1 && parent.slots[0].object_id == child.id);
    const auto mixed = read_node(*f.store, child.id_hex).value();
    CHECK(mixed.slots[1].kind == slot_kind_t::page);
    CHECK(mixed.slots[0].kind == slot_kind_t::external_page && mixed.slots[0].byte_offset == 61);
    CHECK(mixed.slots[0].object_id == onion_binding_id(*loaded.onion_v1).value());
}

void
put_raw_ref(object_store_t &store, std::span<const std::byte> body)
{
    const auto put = store.put_ref("main", body, if_none_match_star_t{});
    CHECK(put.outcome == cas_outcome_t::ok && put.err == errc_t::ok && !put.version_token.empty());
    const auto raw = store.get_ref("main").value();
    CHECK(raw.version_token == put.version_token && std::ranges::equal(raw.body, body));
}

void
test_refs()
{
    const ref_head_t head{sha256_t{1}, id128_t{2}, id128_t{3}};
    const auto       bytes = encode_ref(head).value();
    CHECK(bytes.size() == 80);
    {
        fixture_t f;
        CHECK(fails(read_ref(*f.store, "main"), errc_t::not_found));
    }
    // The token must authenticate the short body so that the typed reader sees its actual length.
    for (std::size_t size = 1; size < bytes.size(); ++size) {
        fixture_t f;
        put_raw_ref(*f.store, std::span(bytes).first(size));
        CHECK(fails(read_ref(*f.store, "main"), errc_t::short_object));
    }
    for (bool truncate : {false, true}) {
        fixture_t f;
        put_raw_ref(*f.store, bytes);
        CHECK(read_ref(*f.store, "main").value().head == head);
        const auto path = f.dir.lineage_root() / "refs/main";
        if (truncate)
            fs::resize_file(path, 79);
        else
            flip_bit(path, 13, bytes[13]);
        // Same inode, stale digest: the backend itself must fail, not just the codec.
        CHECK(fails(f.store->get_ref("main"), errc_t::corrupt));
        CHECK(fails(read_ref(*f.store, "main"), errc_t::corrupt));
    }
    {
        fixture_t f;
        auto      bad = bytes;
        bad.back() ^= std::byte{1};
        put_raw_ref(*f.store, bad);
        CHECK(fails(read_ref(*f.store, "main"), errc_t::corrupt));
    }
    // Zero generation or incarnation with an otherwise valid record, including its CRC.
    for (auto offset : {44, 60}) {
        fixture_t f;
        auto      bad = bytes;
        std::fill_n(bad.begin() + offset, 16, std::byte{});
        const auto crc = crc32c(std::span(bad).first(76));
        for (unsigned i = 0; i < 4; ++i)
            bad[76 + i] = static_cast<std::byte>(crc >> (8 * i));
        put_raw_ref(*f.store, bad);
        CHECK(fails(read_ref(*f.store, "main"), errc_t::corrupt));
    }
    {
        fixture_t                       f;
        const std::array<std::byte, 81> extra{};
        const auto                      put = f.store->put_ref("main", extra, if_none_match_star_t{});
        CHECK(put.outcome == cas_outcome_t::failed_pre_cas && put.err == errc_t::invalid_argument);
        CHECK(put.version_token.empty() && !fs::exists(f.dir.lineage_root() / "refs/main"));
    }
    {
        fixture_t  f;
        const auto path = f.dir.lineage_root() / "refs/main";
        // No stale token binding that could mask a missed size check.
        make_sparse(path, large_ref_size);
        const auto check_ref_ceiling = [&](auto call, auto check) {
            small_ref_counts_t counts{};
            // Use the same operation on the same path with a larger oversized
            // body as the control. Allow its 81- and 82-byte requests so that
            // path and diagnostic allocations of those sizes are not mistaken
            // for storage for the 81-byte body (or its size plus one).
            for (auto size : {large_ref_size, first_oversized_ref}) {
                fs::resize_file(path, size);
                CHECK(fs::file_size(path) == size);
                const auto result = check_allocations(large_ref_size, call, &counts, size == large_ref_size);
                check(result);
                CHECK(!fs::exists(f.dir.lineage_root() / ".meta/tokens/main"));
            }
        };
        const auto check_corrupt = [](const auto &result) { CHECK(fails(result, errc_t::corrupt)); };
        check_ref_ceiling([&] { return read_ref(*f.store, "main"); }, check_corrupt);
        check_ref_ceiling([&] { return f.store->get_ref("main"); }, check_corrupt);
        check_ref_ceiling([&] { return f.store->put_ref("main", bytes, if_none_match_star_t{}); },
                          [](const auto &put) {
                              CHECK(put.outcome == cas_outcome_t::failed_pre_cas &&
                                    put.err == errc_t::corrupt);
                              CHECK(put.version_token.empty());
                          });
    }
}

void
test_crc_budget()
{
    pack_header_cache_t cache;
    for (int i = 0; i < 16; ++i)
        cache.save_crc(std::to_string(i), std::vector<std::byte>(4096));
    CHECK(cache.find_crc("0").size() == 4096);
    cache.save_crc("large", std::vector<std::byte>(4097));
    CHECK(cache.find_crc("large").empty() && cache.find_crc("2").size() == 4096);
    cache.save_crc("16", std::vector<std::byte>(4));
    CHECK(cache.crc_tables.size() == 16 && cache.find_crc("1").empty());
    CHECK(cache.find_crc("0").size() == 4096);
    cache.forget_pack("0");
    CHECK(cache.find_crc("0").empty() && cache.find_crc("16").size() == 4);
}

// 64 KiB of raw table bytes, 128 tables and 4096 bytes per table: the first limit hit wins.
void
test_crc_limits()
{
    static_assert(pack_header_cache_t::max_crc_bytes == 64 * 1024 &&
                  pack_header_cache_t::max_crc_packs == 128 && pack_header_cache_t::max_crc_table == 4096);
    auto total = [](const pack_header_cache_t &c) {
        std::size_t n = 0;
        for (const auto &entry : c.crc_tables)
            n += entry.second.size();
        return n;
    };
    {
        // The entry limit: 128 small tables fit, the 129th evicts the coldest.
        pack_header_cache_t cache;
        for (int i = 0; i < 128; ++i)
            cache.save_crc(std::to_string(i), std::vector<std::byte>(4));
        CHECK(cache.crc_tables.size() == 128 && total(cache) == 512);
        CHECK(cache.find_crc("0").size() == 4); // Touch it, so 1 is now the coldest.
        cache.save_crc("128", std::vector<std::byte>(4));
        CHECK(cache.crc_tables.size() == 128 && cache.find_crc("1").empty());
        CHECK(cache.find_crc("0").size() == 4 && cache.find_crc("128").size() == 4);
    }
    {
        // The byte limit: one large table evicts as many cold small ones as needed, and no more.
        pack_header_cache_t cache;
        for (int i = 0; i < 32; ++i)
            cache.save_crc("s" + std::to_string(i), std::vector<std::byte>(1024));
        for (int i = 0; i < 16; ++i)
            cache.save_crc("t" + std::to_string(i), std::vector<std::byte>(2048));
        // 32 KiB of 1 KiB tables plus 32 KiB of 2 KiB tables is exactly the limit: nothing is evicted.
        CHECK(total(cache) == 64 * 1024 && cache.crc_tables.size() == 48 &&
              cache.find_crc("s0").size() == 1024);
        // s0 is now hot. The 4 KiB table evicts exactly the four coldest, s1 to s4.
        cache.save_crc("big", std::vector<std::byte>(4096));
        CHECK(total(cache) == 64 * 1024 && cache.crc_tables.size() == 45 &&
              cache.find_crc("big").size() == 4096);
        CHECK(cache.find_crc("s1").empty() && cache.find_crc("s4").empty() &&
              cache.find_crc("s5").size() == 1024);
        CHECK(cache.find_crc("s0").size() == 1024 && cache.find_crc("t15").size() == 2048);
    }
    {
        // An exactly full cache holds; one more byte evicts exactly the coldest table.
        pack_header_cache_t cache;
        for (int i = 0; i < 16; ++i)
            cache.save_crc(std::to_string(i), std::vector<std::byte>(4096));
        CHECK(cache.crc_tables.size() == 16 && total(cache) == 64 * 1024);
        cache.save_crc("x", std::vector<std::byte>(1));
        CHECK(cache.crc_tables.size() == 16 && cache.find_crc("0").empty() &&
              cache.find_crc("x").size() == 1);
        CHECK(total(cache) == 15 * 4096 + 1);
    }
    {
        // Replacing a table accounts for the old size, not both, and moves it to the front.
        pack_header_cache_t cache;
        for (int i = 0; i < 16; ++i)
            cache.save_crc(std::to_string(i), std::vector<std::byte>(4096));
        cache.save_crc("7", std::vector<std::byte>(4096));
        CHECK(cache.crc_tables.size() == 16 && total(cache) == 64 * 1024 &&
              cache.crc_tables.front().first == "7");
        CHECK(cache.find_crc("0").size() == 4096);
        cache.save_crc("7", std::vector<std::byte>(8));
        CHECK(cache.crc_tables.size() == 16 && total(cache) == 15 * 4096 + 8 &&
              cache.find_crc("7").size() == 8);
    }
    {
        // An empty or oversized table is never admitted and leaves the cache, even an old copy, alone.
        pack_header_cache_t cache;
        cache.save_crc("a", std::vector<std::byte>(4096));
        cache.save_crc("a", std::vector<std::byte>(4097));
        cache.save_crc("a", {});
        cache.save_crc("b", std::vector<std::byte>(4097));
        CHECK(cache.crc_tables.size() == 1 && cache.find_crc("a").size() == 4096 &&
              cache.find_crc("b").empty());
        // A key that views an entry the save evicts stays valid.
        for (int i = 0; i < 15; ++i)
            cache.save_crc(std::to_string(i), std::vector<std::byte>(4096));
        const std::string_view cold = cache.crc_tables.back().first;
        cache.save_crc(cold, std::vector<std::byte>(4096));
        CHECK(cache.crc_tables.front().first == "a" && cache.crc_tables.size() == 16 &&
              total(cache) == 64 * 1024);
    }
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_crc_budget();
        test_crc_limits();
        test_immutables();
        test_v2_objects();
        test_refs();
    });
}
