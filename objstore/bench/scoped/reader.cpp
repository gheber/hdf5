#include "scoped.hpp"

namespace scoped {
namespace {
u64
pack_size(u32 pages)
{
    return k_pack_header_bytes + u64{pages} * (page_bytes + 4);
}

void
check_tail(const directory_t &d, u64 page, view_t data)
{
    const auto tail = d.eof % page_bytes;
    if (tail && page + 1 == d.pages())
        need(std::ranges::all_of(data.subspan(tail), [](auto b) { return b == std::byte{}; }),
             "nonzero page tail beyond EOF");
}

void
check_read(const directory_t &d, u64 offset, u64 length)
{
    need(offset <= d.eof && length <= d.eof - offset, errc_t::invalid_argument, "read outside EOF");
}

std::string
page_key(const page_ref_t &p)
{
    return hex(p.pack) + ':' + std::to_string(p.ordinal);
}
} // namespace

reader_t::reader_t(object_store_t &store, reader_options_t o)
    : store_(store), meta_(o.meta_cache_bytes), pages_(o.page_cache_pages),
      readahead_pages_(std::min(o.readahead_pages, o.page_cache_pages)),
      range_confirms_size_(o.range_confirms_size), adaptive_(o.adaptive),
      window_limit_(std::min<std::size_t>(64, o.page_cache_pages))
{
    need(!adaptive_ || !o.readahead_pages, errc_t::invalid_argument, "adaptive and fixed windows conflict");
    if (adaptive_)
        readahead_pages_ = std::min<std::size_t>(4, window_limit_);
    stats.peak_window_pages = readahead_pages_;
}

void
reader_t::reset_window()
{
    // The physical cache survives seeks and root changes. Old predictions can still serve
    // demand after verification, but their hits must not train the new stream.
    ++stream_;
    ++stats.window_resets;
    last_page_.reset();
    reuse_credit_    = 0;
    readahead_pages_ = std::min<std::size_t>(4, window_limit_);
}

void
reader_t::reuse(page_t &page)
{
    if (!page.stream)
        return;
    ++stats.spec_hits;
    if (adaptive_ && page.stream == stream_ && readahead_pages_ < window_limit_ &&
        ++reuse_credit_ >= readahead_pages_ / 2) {
        readahead_pages_        = std::min(window_limit_, 2 * readahead_pages_);
        stats.peak_window_pages = std::max<u64>(stats.peak_window_pages, readahead_pages_);
        ++stats.window_grows;
        reuse_credit_ = 0;
    }
    page.stream = 0;
}

bytes_t
reader_t::fetch_node(const sha256_t &id)
{
    ++stats.metadata_gets;
    auto wire = take(store_.get_immutable(immutable_kind_t::node, hex(id), k_max_node_bytes));
    stats.metadata_bytes += wire.size();
    need(wire.size() <= k_max_node_bytes && digest(wire) == id, "node size or SHA mismatch");
    return wire;
}

void
reader_t::activate(const sha256_t &root)
{
    if (active_root_ == root)
        return;
    if (adaptive_ && active_root_)
        reset_window();
    // A child cache hit skips registration, so discard children with their claims.
    meta_.clear();
    geometry_.clear();
    crcs_.clear();
    active_dir_.reset();
    active_root_ = root;
}

reader_t::dir_ptr
reader_t::fetch_directory(const sha256_t &root)
{
    const auto key = hex(root);
    if (auto hit = meta_.find(key)) {
        need(bool(hit->dir), "child used as directory");
        ++stats.meta_hits;
        return hit->dir;
    }
    ++stats.meta_misses;
    auto wire = fetch_node(root);
    auto dir  = std::make_shared<directory_t>(decode_directory(wire));
    meta_.put(key, {dir, {}}, wire.size());
    return dir;
}

reader_t::dir_ptr
reader_t::directory(const sha256_t &root)
{
    // A full leftmost directory can also be a snapshot in its own right.
    activate(root);
    auto dir = fetch_directory(root);
    need(!dir->first && dir->level == root_level(dir->eof), "invalid root window");
    active_dir_ = dir;
    return dir;
}

reader_t::dir_ptr
reader_t::descend(const directory_t &parent, const entry_t &e)
{
    need(parent.level && e.kind == kind_t::directory, "not a directory link");
    auto       dir = fetch_directory(e.id);
    const auto end = std::min(parent.eof, (u64(e.first) + e.width) * leaf_bytes);
    need(dir->first == e.first && dir->level + 1 == parent.level && dir->eof == end &&
             !(dir->entries.size() == 1 && dir->entries.front().kind == kind_t::hole),
         "directory binding mismatch");
    return dir;
}

void
reader_t::register_child(const child_t &c)
{
    // Stage new claims so a contradiction cannot leave a partially registered child.
    decltype(geometry_) geometry;
    decltype(crcs_)     crcs;
    auto                record = [](const auto &known, auto &pending, const auto &key, u32 value) {
        if (auto it = known.find(key); it != known.end())
            need(it->second == value, "conflicting pack geometry or CRC");
        else
            need(pending.emplace(key, value).first->second == value, "inconsistent child pack references");
    };
    for (const auto &p : c.pages) {
        if (!p.mapped)
            continue;
        need(p.ordinal < p.pack_pages && p.pack_pages <= pack_pages, "invalid physical page");
        record(geometry_, geometry, p.pack, p.pack_pages);
        record(crcs_, crcs, std::pair{p.pack, p.ordinal}, p.crc);
    }
    geometry_.merge(geometry);
    crcs_.merge(crcs);
}

std::shared_ptr<const child_t>
reader_t::child(const directory_t &d, const entry_t &e)
{
    need(!d.level && !d.first, "expected bottom root");
    const auto it = std::ranges::lower_bound(d.entries, e.first, {}, &entry_t::first);
    need(it != d.entries.end() && *it == e, "child not in directory");
    // Public child/page callers may retain a directory across root changes.
    if (active_dir_.lock().get() != &d)
        activate(digest(encode_directory(d)));
    return fetch_child(d, e);
}

std::shared_ptr<const child_t>
reader_t::fetch_child(const directory_t &d, const entry_t &e)
{
    need(e.kind == kind_t::dense || e.kind == kind_t::sparse, "not a data child");
    const auto valid = valid_pages(d, e);
    const auto key   = hex(e.id);
    if (auto hit = meta_.find(key)) {
        const auto &c = hit->kid;
        need(c && c->first == e.first && c->width == e.width && c->kind == e.kind && c->valid == valid,
             "cached child does not match directory");
        ++stats.meta_hits;
        return c;
    }
    ++stats.meta_misses;
    auto wire = fetch_node(e.id);
    auto kid  = std::make_shared<child_t>(decode_child(wire, e, valid));
    register_child(*kid);
    meta_.put(key, {{}, kid}, wire.size());
    return kid;
}

void
reader_t::walk(const directory_t &d, u64 first, u64 end, const std::function<void(const child_t &)> &visit)
{
    for (const auto &e : d.entries) {
        const auto base = u64(e.first) * leaf_pages;
        if (base >= end)
            break;
        if (e.kind == kind_t::hole || base + u64(e.width) * leaf_pages <= first)
            continue;
        if (d.level)
            walk(*descend(d, e), first, end, visit);
        else
            visit(*fetch_child(d, e));
    }
}

void
reader_t::load(const directory_t &d, u64 first, u64 count, bytes_t &buf, std::vector<char> *mapped)
{
    if (active_dir_.lock().get() != &d) {
        need(!d.first && d.level == root_level(d.eof), "invalid retained root");
        activate(digest(encode_directory(d)));
    }
    need(first <= d.pages() && count <= d.pages() - first, errc_t::invalid_argument, "page outside EOF");
    buf.assign(count * page_bytes, std::byte{});
    if (mapped)
        mapped->assign(count, 0);
    if (adaptive_ && last_page_ && first != *last_page_ && first != *last_page_ + 1)
        reset_window();
    // LRU touches preserve addresses. Consume predictions only after all demand checks pass,
    // before any insertions can evict these pages.
    std::vector<page_t *> reused;
    // Keep misses in logical order so runs can cross child boundaries.
    struct miss_t {
        u64        index;
        page_ref_t ref;
    };
    std::vector<miss_t> misses;
    // Speculative pages that could follow the last miss of a child, keyed by that miss. Taken only
    // from the child already in hand, so read-ahead never fetches metadata and stops at a child edge.
    std::map<std::size_t, std::vector<page_ref_t>> ahead;
    walk(d, first, first + count, [&](const child_t &c) {
        const u64  base   = u64{c.first} * leaf_pages;
        const u64  end    = std::min(first + count, base + c.valid);
        const auto before = misses.size();
        for (u64 n = std::max(first, base); n < end; ++n) {
            const auto &p = c.pages[n - base];
            if (!p.mapped)
                continue;
            const auto i = n - first;
            if (mapped)
                (*mapped)[i] = 1;
            if (auto hit = pages_.find(page_key(p))) {
                need(hit->crc == p.crc && hit->pack_pages == p.pack_pages,
                     "cached page CRC or geometry conflict");
                check_tail(d, n, hit->data);
                std::ranges::copy(hit->data, buf.data() + i * page_bytes);
                if (hit->stream)
                    reused.push_back(hit);
                ++stats.page_hits;
            }
            else {
                ++stats.page_misses;
                misses.push_back({i, p});
            }
        }
        if (readahead_pages_ < 2 || misses.size() == before)
            return;
        const auto &last = misses.back().ref;
        auto       &refs = ahead[misses.size() - 1];
        for (u64 n = first + misses.back().index + 1;
             n < base + c.valid && refs.size() + 1 < readahead_pages_; ++n) {
            const auto &p    = c.pages[n - base];
            const auto &prev = refs.empty() ? last : refs.back();
            if (!p.mapped || p.pack != last.pack || p.ordinal != prev.ordinal + 1 ||
                p.ordinal >= p.pack_pages || pages_.contains(page_key(p)))
                break;
            refs.push_back(p);
        }
    });
    // Speculative pages are published before demand pages, so they are evicted first.
    struct spec_t {
        page_ref_t ref;
        bytes_t    data;
    };
    std::vector<spec_t> speculative;

    for (std::size_t i = 0; i < misses.size();) {
        const auto &[index, p] = misses[i];
        auto j                 = i + 1;
        while (j < misses.size() && misses[j].index == index + (j - i) && misses[j].ref.pack == p.pack &&
               misses[j].ref.ordinal == p.ordinal + (j - i))
            ++j;
        const auto id = hex(p.pack);
        // The verified mapping fixes the exact pack size. With range_confirms_size the store must
        // confirm it in the Content-Range of each ranged GET; otherwise a HEAD checks it first.
        const auto size = pack_size(p.pack_pages);
        if (!range_confirms_size_) {
            ++stats.pack_heads;
            const auto actual = take(store_.stat_immutable(immutable_kind_t::pack, id)).size;
            need(actual >= size, errc_t::short_object, "truncated pack");
            need(actual == size, "pack size mismatch");
        }
        const auto offset = k_pack_header_bytes + u64{p.ordinal} * page_bytes;
        auto       run    = std::span(buf).subspan(index * page_bytes, (j - i) * page_bytes);
        // The window counts demand pages, so a run already as large as the window gets no extension.
        std::span<const page_ref_t> extra;
        if (const auto it = ahead.find(j - 1); it != ahead.end() && readahead_pages_ > j - i)
            extra = std::span(it->second)
                        .first(std::min<std::size_t>(it->second.size(), readahead_pages_ - (j - i)));
        bool    demand_only = extra.empty();
        bytes_t wide;
        if (!demand_only) {
            // A failed speculative GET must not break a demand read that would have succeeded.
            wide.resize(run.size() + extra.size() * page_bytes);
            ++stats.runs;
            ++stats.range_gets;
            if (store_.get_checked_pack_range(id, size, offset, wide)) {
                stats.payload_bytes += wide.size();
                stats.spec_pages += extra.size();
            }
            else {
                ++stats.spec_fallbacks;
                demand_only = true;
            }
            if (!demand_only)
                std::ranges::copy(std::span(wide).first(run.size()), run.begin());
        }
        if (demand_only) {
            extra = {};
            ++stats.runs;
            ++stats.range_gets;
            take(store_.get_checked_pack_range(id, size, offset, run));
            stats.payload_bytes += run.size();
        }
        for (; i < j; ++i) {
            const auto &m    = misses[i];
            auto        data = view_t(buf).subspan(m.index * page_bytes, page_bytes);
            need(crc32c(data) == m.ref.crc, "scoped page CRC mismatch");
            check_tail(d, first + m.index, data);
        }
        // Only pages that verify are kept; a bad speculative page is dropped, not an error.
        const auto next = first + misses[j - 1].index + 1;
        for (std::size_t k = 0; k < extra.size(); ++k) {
            auto data = view_t(wide).subspan(run.size() + k * page_bytes, page_bytes);
            if (crc32c(data) != extra[k].crc)
                break;
            if (const auto tail = d.eof % page_bytes;
                tail && next + k + 1 == d.pages() &&
                !std::ranges::all_of(data.subspan(tail), [](auto b) { return b == std::byte{}; }))
                break;
            speculative.push_back({extra[k], bytes_t(data.begin(), data.end())});
        }
    }
    // Do not publish even a valid prefix if a later run failed.
    if (adaptive_)
        last_page_ = first + count - 1;
    for (auto *hit : reused)
        reuse(*hit);
    if (pages_.capacity()) {
        const auto before  = stats.spec_evictions;
        auto       evicted = [&](const page_t &page) {
            if (page.stream)
                ++stats.spec_evictions;
        };
        for (auto &x : speculative)
            pages_.put(page_key(x.ref), {x.ref.crc, x.ref.pack_pages, std::move(x.data), stream_}, 1,
                       evicted);
        for (const auto &m : misses) {
            auto data = view_t(buf).subspan(m.index * page_bytes, page_bytes);
            pages_.put(page_key(m.ref), {m.ref.crc, m.ref.pack_pages, bytes_t(data.begin(), data.end())}, 1,
                       evicted);
        }
        // One load can evict a whole prediction. Back off once, not once per page.
        if (adaptive_ && stats.spec_evictions != before) {
            reuse_credit_ = 0;
            if (readahead_pages_ > 2) {
                readahead_pages_ = std::max<std::size_t>(2, readahead_pages_ / 2);
                ++stats.window_shrinks;
            }
        }
    }
}

void
reader_t::read(const sha256_t &root, u64 offset, std::span<std::byte> out)
{
    auto d = directory(root);
    check_read(*d, offset, out.size());
    if (out.empty())
        return;
    const auto skip = offset % page_bytes;
    bytes_t    buf;
    load(*d, offset / page_bytes, (skip + out.size() + page_bytes - 1) / page_bytes, buf, nullptr);
    std::copy_n(buf.data() + skip, out.size(), out.data());
    stats.useful_bytes += out.size();
}

bytes_t
reader_t::read(const sha256_t &root, u64 offset, u64 length)
{
    auto d = directory(root);
    check_read(*d, offset, length);
    if (!length)
        return {};
    const auto skip = offset % page_bytes;
    bytes_t    buf;
    load(*d, offset / page_bytes, (skip + length + page_bytes - 1) / page_bytes, buf, nullptr);
    buf.erase(buf.begin(), buf.begin() + skip);
    buf.resize(length);
    stats.useful_bytes += length;
    return buf;
}

std::optional<bytes_t>
reader_t::page(const directory_t &d, u64 page_no)
{
    bytes_t           buf;
    std::vector<char> mapped;
    load(d, page_no, 1, buf, &mapped);
    if (!mapped.front())
        return std::nullopt;
    return buf;
}

deep_result_t
reader_t::verify_deep(const sha256_t &root)
{
    // Re-fetch metadata even if the caller already warmed both caches.
    reader_t                  audit(store_, {0, 0});
    auto                      d = audit.directory(root);
    std::optional<page_ref_t> last;
    audit.walk(*d, 0, d->pages(), [&](const child_t &c) {
        if (u64{c.first} * leaf_pages + c.valid == d->pages() && c.pages.back().mapped)
            last = c.pages.back();
    });
    deep_result_t result;
    auto          claim = audit.crcs_.begin();
    for (const auto &[id, count] : audit.geometry_) {
        // read_pack verifies the whole SHA and every physical CRC, including dead pages.
        auto pack = take(read_pack(store_, hex(id)));
        need(pack.header.page_log2 == page_log2 && pack.header.page_count == count, "pack geometry mismatch");
        while (claim != audit.crcs_.end() && claim->first.first == id) {
            const auto ordinal = claim->first.second;
            auto       data    = view_t(pack.pages).subspan(u64{ordinal} * page_bytes, page_bytes);
            need(crc32c(data) == claim->second, "mapping disagrees with physical CRC");
            if (last && last->pack == id && last->ordinal == ordinal)
                check_tail(*d, d->pages() - 1, data);
            ++claim;
        }
        ++result.packs;
        result.pages += count;
        result.bytes += pack_size(count);
    }
    return result;
}
} // namespace scoped
