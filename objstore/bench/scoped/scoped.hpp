// Standalone experiment: bidirectional scoped-CRC subtree store. Not a production format.
// See README.md. Reuses objstore codecs (encode_pack, write_pack, sha256, crc32c) and
// the local directory backend unchanged; nothing outside bench/scoped/ is modified.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "objstore/format.hpp"
#include "objstore/hash.hpp"
#include "objstore/object_store.hpp"
#include "objstore/store_io.hpp"

namespace scoped {
using namespace objstore;
using bytes_t = std::vector<std::byte>;
using view_t  = std::span<const std::byte>;
using u64     = std::uint64_t;
using u32     = std::uint32_t;

inline constexpr unsigned page_log2 = 12, page_bytes = 4096, leaf_pages = 256, pack_pages = 4096,
                          max_width     = 4;
inline constexpr std::size_t dir_header = 64, dir_entry = 44, child_header = 32, dict_entry = 36,
                             dense_rec = 8, sparse_rec = 10;
inline constexpr std::size_t dir_max_entries = (k_max_node_bytes - dir_header - 4) / dir_entry; // 278
inline constexpr u64         max_eof         = u64{0xFFFFFFFF} << 20; // leaf index fits u32
// A bottom directory must fit even if every one of its leaves is a separate child.
inline constexpr unsigned max_level  = 3;
inline constexpr u64      leaf_bytes = u64{leaf_pages} * page_bytes;
constexpr u64
dir_leaves(unsigned level)
{
    return u64{1} << (8 * (level + 1));
}
constexpr unsigned
root_level(u64 eof)
{
    unsigned level = 0;
    while (level < max_level && eof > dir_leaves(level) * leaf_bytes)
        ++level;
    return level;
}
static_assert(dir_leaves(0) <= dir_max_entries && dir_leaves(0) % max_width == 0);
static_assert(dir_leaves(max_level) * leaf_bytes >= max_eof);
static_assert(child_header + leaf_pages * (dict_entry + dense_rec) + 4 <= k_max_node_bytes);
static_assert(pack_pages * page_bytes == k_default_pack_target && leaf_pages == k_node_fanout_m1);

struct failure_t : std::runtime_error {
    errc_t code;
    failure_t(errc_t c, const std::string &m) : std::runtime_error(m), code(c)
    {
    }
};
[[noreturn]] inline void
fail(errc_t c, const std::string &m)
{
    throw failure_t(c, m);
}
inline void
need(bool ok, errc_t c, const char *m)
{
    if (!ok)
        fail(c, m);
}
inline void
need(bool ok, const char *m)
{
    need(ok, errc_t::corrupt, m);
}
template <class T>
T
take(result_t<T> r)
{
    if (!r)
        fail(r.error().code, r.error().message);
    return std::move(*r);
}
inline void
take(result_t<void> r)
{
    if (!r)
        fail(r.error().code, r.error().message);
}
inline std::string
hex(const sha256_t &id)
{
    return format_hex64(id);
}
inline sha256_t
digest(view_t v)
{
    return take(sha256(v));
}

// ---- metadata model --------------------------------------------------------------------
enum class kind_t : std::uint8_t { dense = 1, sparse = 2, hole = 3, directory = 4 };
struct entry_t {
    u32      first = 0, width = 0; // in leaves (256 pages = 1 MiB); dense/sparse: width 1, 2 or 4, aligned
    kind_t   kind = kind_t::hole;
    sha256_t id{}; // zero for a hole
    bool     operator==(const entry_t &) const = default;
};
struct directory_t {
    u64                  eof = 0; // absolute byte end, clipped to this directory's window
    std::vector<entry_t> entries; // tile [first, leaves()); last data child can overhang EOF
    u32                  first = 0;
    unsigned             level = 0;
    u64
    pages() const
    {
        return (eof + page_bytes - 1) / page_bytes;
    }
    u32
    leaves() const
    {
        return u32((pages() + leaf_pages - 1) / leaf_pages);
    }
};
struct page_ref_t {
    sha256_t pack{};
    u32      pack_pages = 0; // physical page count of the whole pack
    unsigned ordinal    = 0; // zero-based physical page
    u32      crc        = 0; // CRC-32C of that physical page
    bool     mapped     = false;
};
struct child_t {
    kind_t                  kind  = kind_t::dense;
    u32                     first = 0, width = 0, valid = 0; // valid = pages inside EOF
    std::vector<page_ref_t> pages;                           // size == valid
};
struct encoded_child_t {
    kind_t  kind;
    bytes_t bytes;
};

bytes_t                        encode_directory(const directory_t &d);
directory_t                    decode_directory(view_t wire);
std::optional<encoded_child_t> encode_child(const child_t &c); // nullopt only on capacity
child_t                        decode_child(view_t wire, const entry_t &e, u32 valid);
u32                            valid_pages(const directory_t &d, const entry_t &e);

// ---- instrumented store decorators -----------------------------------------------------
struct kind_counts_t {
    u64 put_calls = 0, put_bytes = 0, created = 0, created_bytes = 0, get_calls = 0, get_bytes = 0,
        range_calls = 0, range_bytes = 0, stat_calls = 0;
};
struct io_counts_t {
    kind_counts_t k[3]; // pack, node, commit
    kind_counts_t &
    of(immutable_kind_t kind)
    {
        return k[unsigned(kind)];
    }
    u64
    reads() const
    {
        u64 n = 0;
        for (auto &c : k)
            n += c.get_bytes + c.range_bytes;
        return n;
    }
    u64
    read_calls() const
    {
        u64 n = 0;
        for (auto &c : k)
            n += c.get_calls + c.range_calls + c.stat_calls;
        return n;
    }
};
std::string format_counts(const io_counts_t &c); // "io.pack.range_bytes=N ..." lines

class counting_store_t : public object_store_t {
  public:
    explicit counting_store_t(object_store_t &in) : in_(in)
    {
    }
    io_counts_t counts;
    store_capabilities_t
    capabilities() const noexcept override
    {
        return in_.capabilities();
    }
    result_t<put_receipt_t> put_immutable(immutable_kind_t k, std::string_view id, view_t d) override;
    result_t<object_meta_t> stat_immutable(immutable_kind_t k, std::string_view id) override;
    result_t<bytes_t>       get_immutable(immutable_kind_t k, std::string_view id, u64 max) override;
    result_t<void>          get_immutable_range(immutable_kind_t k, std::string_view id, u64 off,
                                                std::span<std::byte> out) override;
    result_t<object_meta_t>
    stat_external(const external_ref_t &e) override
    {
        return in_.stat_external(e);
    }
    result_t<void>
    get_external_range(const external_ref_t &e, u64 o, std::span<std::byte> out) override
    {
        return in_.get_external_range(e, o, out);
    }
    result_t<ref_object_t>
    get_ref(std::string_view b) override
    {
        return in_.get_ref(b);
    }
    put_ref_result_t
    put_ref(std::string_view b, view_t body, const ref_condition_t &c) override
    {
        return in_.put_ref(b, body, c);
    }

  private:
    object_store_t &in_;
};

enum class fault_t { none, fail_io, fail_not_found, flip_bit, short_read, size_lie, lost_reply };
// One-shot fault on the n-th store call (stat, get, range or put). `fired` says whether the
// fault was applicable to that call type.
class fault_store_t : public object_store_t {
  public:
    explicit fault_store_t(object_store_t &in) : in_(in)
    {
    }
    void
    arm(fault_t k, u64 at)
    {
        kind   = k;
        target = at;
        ops    = 0;
        fired  = false;
    }
    void
    disarm()
    {
        kind = fault_t::none;
    }
    fault_t kind   = fault_t::none;
    u64     target = 0, ops = 0;
    bool    fired = false;
    store_capabilities_t
    capabilities() const noexcept override
    {
        return in_.capabilities();
    }
    result_t<put_receipt_t> put_immutable(immutable_kind_t k, std::string_view id, view_t d) override;
    result_t<object_meta_t> stat_immutable(immutable_kind_t k, std::string_view id) override;
    result_t<bytes_t>       get_immutable(immutable_kind_t k, std::string_view id, u64 max) override;
    result_t<void>          get_immutable_range(immutable_kind_t k, std::string_view id, u64 off,
                                                std::span<std::byte> out) override;
    result_t<object_meta_t>
    stat_external(const external_ref_t &e) override
    {
        return in_.stat_external(e);
    }
    result_t<void>
    get_external_range(const external_ref_t &e, u64 o, std::span<std::byte> out) override
    {
        return in_.get_external_range(e, o, out);
    }
    result_t<ref_object_t>
    get_ref(std::string_view b) override
    {
        return in_.get_ref(b);
    }
    put_ref_result_t
    put_ref(std::string_view b, view_t body, const ref_condition_t &c) override
    {
        return in_.put_ref(b, body, c);
    }

  private:
    // Counts only calls the armed fault applies to; true exactly once, on the target-th one.
    bool
    tick(bool applicable)
    {
        if (kind == fault_t::none || fired || !applicable)
            return false;
        return fired = (ops++ == target);
    }
    object_store_t &in_;
};

// ---- reader ----------------------------------------------------------------------------
template <class V> class lru_t {
  public:
    explicit lru_t(std::size_t cap) : cap_(cap)
    {
    }
    // The index stores iterators into this instance's list.
    lru_t(const lru_t &)            = delete;
    lru_t &operator=(const lru_t &) = delete;
    void
    clear()
    {
        index_.clear();
        items_.clear();
        used_ = 0;
    }
    V *
    find(const std::string &k)
    {
        auto it = index_.find(k);
        if (it == index_.end())
            return nullptr;
        items_.splice(items_.begin(), items_, it->second);
        return &it->second->value;
    }
    template <typename OnEvict>
    void
    put(const std::string &k, V v, std::size_t cost, OnEvict on_evict)
    {
        if (cost > cap_)
            return;
        if (auto it = index_.find(k); it != index_.end()) {
            used_ -= it->second->cost;
            items_.erase(it->second);
            index_.erase(it);
        }
        items_.push_front({k, std::move(v), cost});
        index_[k] = items_.begin();
        used_ += cost;
        while (used_ > cap_) {
            on_evict(items_.back().value);
            used_ -= items_.back().cost;
            index_.erase(items_.back().key);
            items_.pop_back();
            ++evictions_;
        }
    }
    void
    put(const std::string &k, V v, std::size_t cost)
    {
        put(k, std::move(v), cost, [](const V &) {});
    }
    bool
    contains(const std::string &k) const
    {
        return index_.contains(k);
    } // does not touch recency
    std::size_t
    used() const
    {
        return used_;
    }
    std::size_t
    capacity() const
    {
        return cap_;
    }
    u64
    evictions() const
    {
        return evictions_;
    }

  private:
    struct item_t {
        std::string key;
        V           value;
        std::size_t cost;
    };
    std::list<item_t>                                                     items_;
    std::unordered_map<std::string, typename std::list<item_t>::iterator> index_;
    std::size_t                                                           cap_, used_ = 0;
    u64                                                                   evictions_ = 0;
};

struct reader_options_t {
    std::size_t meta_cache_bytes = 256 * 1024;
    std::size_t page_cache_pages = 1024;
    // Opt-in synchronous forward read-ahead: extend a demand run up to this many pages
    // (demand included) when the following logical pages are mapped to consecutive pages of the same
    // pack within one child. 0 (default) fetches only demand runs.
    std::size_t readahead_pages = 0;
    // Skip the pack HEAD. Set only for a store whose get_checked_pack_range rejects any reply that
    // is not a 206 whose Content-Range total equals the size the verified mapping implies
    // (the native S3 store). Other stores ignore the size, so they keep the HEAD.
    bool range_confirms_size = false;
    bool adaptive            = false; // mutually exclusive with nonzero readahead_pages
};
// Reader operations: attempted node GETs, pack HEADs (zero when the range confirms the size) and pack range
// GETs, bytes of successful node and range replies, and logical bytes returned by read() including repeats.
struct reader_stats_t {
    u64 meta_hits = 0, meta_misses = 0, page_hits = 0, page_misses = 0, runs = 0;
    u64 metadata_gets = 0, pack_heads = 0, range_gets = 0, metadata_bytes = 0, payload_bytes = 0,
        useful_bytes = 0;
    u64 spec_pages = 0, spec_hits = 0, spec_evictions = 0, spec_fallbacks = 0;
    u64 window_grows = 0, window_shrinks = 0, window_resets = 0, peak_window_pages = 0;
};
struct deep_result_t {
    u64 packs = 0, pages = 0, bytes = 0;
};

// Needs only a root ID and the serialized objects. Never consults a writer or a physical
// checksum table on the read path. Failed reads do not admit new payload pages.
class reader_t {
  public:
    reader_t(object_store_t &store, reader_options_t o = {});
    std::shared_ptr<const directory_t> directory(const sha256_t &root);
    std::shared_ptr<const child_t>     child(const directory_t &d, const entry_t &e);
    void                               read(const sha256_t &root, u64 offset, std::span<std::byte> out);
    bytes_t                            read(const sha256_t &root, u64 offset, u64 length);
    // Full page (4096 B, including the zero tail of a final partial page) or nullopt for a hole.
    std::optional<bytes_t> page(const directory_t &d, u64 page_no);
    deep_result_t  verify_deep(const sha256_t &root); // whole-pack SHA, physical table, mapping agreement
    reader_stats_t stats;
    std::size_t
    meta_used() const
    {
        return meta_.used();
    }
    std::size_t
    pages_used() const
    {
        return pages_.used();
    }
    u64
    meta_evictions() const
    {
        return meta_.evictions();
    }
    u64
    page_evictions() const
    {
        return pages_.evictions();
    }
    std::size_t
    page_capacity() const
    {
        return pages_.capacity();
    }
    std::size_t
    readahead_pages() const
    {
        return readahead_pages_;
    }

  private:
    friend class writer_t;
    using dir_ptr = std::shared_ptr<const directory_t>;
    dir_ptr                        fetch_directory(const sha256_t &id);
    dir_ptr                        descend(const directory_t &parent, const entry_t &e);
    std::shared_ptr<const child_t> fetch_child(const directory_t &d, const entry_t &e);
    void walk(const directory_t &d, u64 first, u64 end, const std::function<void(const child_t &)> &visit);
    void load(const directory_t &d, u64 first_page, u64 count, bytes_t &buf, std::vector<char> *mapped);
    struct meta_t {
        std::shared_ptr<const directory_t> dir;
        std::shared_ptr<const child_t>     kid;
    };
    // A nonzero tag marks a prediction until its first verified demand hit.
    struct page_t {
        u32     crc, pack_pages;
        bytes_t data;
        u64     stream = 0;
    };
    void               reset_window();
    void               reuse(page_t &page);
    void               activate(const sha256_t &root);
    bytes_t            fetch_node(const sha256_t &id);
    void               register_child(const child_t &c);
    object_store_t    &store_;
    lru_t<meta_t>      meta_;
    lru_t<page_t>      pages_;
    std::size_t        readahead_pages_;
    bool               range_confirms_size_, adaptive_;
    std::size_t        window_limit_, reuse_credit_ = 0;
    std::optional<u64> last_page_;
    u64                stream_ = 1;
    // Claims survive metadata eviction, but only for the active root.
    std::optional<sha256_t>                      active_root_;
    std::weak_ptr<const directory_t>             active_dir_;
    std::map<sha256_t, u32>                      geometry_;
    std::map<std::pair<sha256_t, unsigned>, u32> crcs_;
};

// ---- writer ----------------------------------------------------------------------------
struct op_t {
    enum type_t { write, truncate, punch } type = write;
    u64     offset = 0, length = 0; // truncate: length is the new size
    bytes_t data;
    static op_t
    w(u64 off, bytes_t d)
    {
        return {write, off, d.size(), std::move(d)};
    }
    static op_t
    t(u64 size)
    {
        return {truncate, 0, size, {}};
    }
    static op_t
    p(u64 off, u64 len)
    {
        return {punch, off, len, {}};
    }
};
struct commit_result_t {
    sha256_t    root{};
    u64         packs = 0, mapped_pages = 0, children_new = 0, children_reused = 0, splits = 0, holes = 0;
    u64         directories_new = 0, directories_reused = 0;
    std::size_t entries = 0; // root entries
};

class writer_t {
  public:
    writer_t(object_store_t &store, reader_t &reader) : store_(store), reader_(reader)
    {
    }
    // Publishes nothing mutable: returns a new immutable root. All objects are stored before the
    // directory, so a failure leaves only unreferenced immutable objects.
    commit_result_t commit(const std::optional<sha256_t> &parent, std::span<const op_t> ops);

  private:
    sha256_t        put_node(view_t bytes);
    object_store_t &store_;
    reader_t       &reader_;
};
} // namespace scoped
