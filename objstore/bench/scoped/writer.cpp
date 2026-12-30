#include "scoped.hpp"

namespace scoped {
sha256_t
writer_t::put_node(view_t bytes)
{
    constexpr auto kind    = immutable_kind_t::node;
    const auto     id      = digest(bytes);
    const auto     name    = hex(id);
    auto           receipt = take(store_.put_immutable(kind, name, bytes));
    need(receipt.key == std::string(kind_prefix(kind)) + '/' + name && receipt.size == bytes.size() &&
             receipt.sha256 == id,
         "invalid scoped node receipt");
    return id;
}

commit_result_t
writer_t::commit(const std::optional<sha256_t> &parent, std::span<const op_t> ops)
{
    const auto  old = parent ? reader_.directory(*parent) : std::make_shared<const directory_t>();
    directory_t d;
    d.eof = old->eof;
    commit_result_t result;
    // Dirty pages override cleared parent intervals. A later erase discards dirty
    // pages in its range. Neither extension nor a large punch enumerates the gap.
    std::map<u64, bytes_t> dirty;
    std::map<u64, u64>     cleared;
    auto                   intersects = [&](u64 first, u64 end) {
        auto it = cleared.lower_bound(end);
        return it != cleared.begin() && std::prev(it)->second > first;
    };
    auto clear_pages = [&](u64 first, u64 end) {
        if (first >= end)
            return;
        dirty.erase(dirty.lower_bound(first), dirty.lower_bound(end));
        auto it = cleared.lower_bound(first);
        if (it != cleared.begin() && std::prev(it)->second >= first)
            --it;
        while (it != cleared.end() && it->first <= end) {
            first = std::min(first, it->first);
            end   = std::max(end, it->second);
            it    = cleared.erase(it);
        }
        cleared.emplace(first, end);
    };
    auto edit = [&](u64 page, unsigned begin, unsigned end, const std::byte *data) {
        auto it = dirty.find(page);
        if (it == dirty.end()) {
            std::optional<bytes_t> base;
            if ((begin || end < page_bytes) && page < old->pages() && !intersects(page, page + 1))
                base = reader_.page(*old, page);
            if (!data && !base)
                return;
            it = dirty.emplace(page, base ? std::move(*base) : bytes_t(page_bytes)).first;
        }
        auto out = it->second.begin() + begin;
        if (data)
            std::copy_n(data, end - begin, out);
        else
            std::fill_n(out, end - begin, std::byte{});
    };
    auto erase = [&](u64 start, u64 end) {
        if (start >= end)
            return;
        // Include the already-zero tail so deleting the last partial page unmaps it.
        if (end == d.eof)
            end = d.pages() * page_bytes;
        if (start % page_bytes) {
            const auto stop = std::min(end, (start / page_bytes + 1) * page_bytes);
            edit(start / page_bytes, start % page_bytes, unsigned(stop - start + start % page_bytes),
                 nullptr);
            start = stop;
        }
        if (start < end) {
            clear_pages(start / page_bytes, end / page_bytes);
            if (end % page_bytes)
                edit(end / page_bytes, 0, end % page_bytes, nullptr);
        }
    };
    for (const auto &op : ops) {
        constexpr auto bad = errc_t::invalid_argument;
        need(op.offset <= max_eof && op.length <= max_eof - op.offset, bad, "operation out of bounds");
        const auto end = op.offset + op.length;
        switch (op.type) {
            case op_t::truncate:
                need(!op.offset && op.data.empty(), bad, "invalid truncate");
                erase(op.length, d.eof);
                d.eof = op.length;
                break;
            case op_t::punch:
                need(op.data.empty(), bad, "invalid punch");
                erase(op.offset, std::min(end, d.eof));
                break;
            case op_t::write:
                need(op.length == op.data.size(), bad, "invalid write");
                for (u64 pos = op.offset; pos < end;) {
                    const unsigned begin = pos % page_bytes;
                    const unsigned n     = unsigned(std::min<u64>(end - pos, page_bytes - begin));
                    edit(pos / page_bytes, begin, begin + n, op.data.data() + (pos - op.offset));
                    pos += n;
                }
                if (op.length)
                    d.eof = std::max(d.eof, end);
                break;
            default:
                fail(bad, "unknown operation");
        }
    }

    // Extension can expose padding even when no edit touched the last page.
    // Partial edits validated their base; replacements and holes need none.
    if (d.eof > old->eof && old->eof % page_bytes) {
        const auto last = old->eof / page_bytes;
        if (!dirty.contains(last) && !intersects(last, last + 1))
            reader_.page(*old, last);
    }

    std::map<u64, page_ref_t> replacements;
    result.mapped_pages = dirty.size();
    while (!dirty.empty()) {
        bytes_t    payload;
        const auto count = u32(std::min<std::size_t>(dirty.size(), pack_pages));
        payload.reserve(count * page_bytes);
        auto end = dirty.begin();
        for (u32 i = 0; i < count; ++i, ++end)
            payload.insert(payload.end(), end->second.begin(), end->second.end());
        auto pack = take(write_pack(store_, page_log2, payload));
        ++result.packs;
        unsigned ordinal = 0;
        for (auto it = dirty.begin(); it != end; ++it) {
            replacements[it->first] = {pack.id, count, ordinal++, crc32c(it->second), true};
        }
        dirty.erase(dirty.begin(), end);
    }

    auto gap = [&](directory_t &out, u64 until) {
        const auto &entries = out.entries;
        const u64   next    = entries.empty() ? out.first : u64(entries.back().first) + entries.back().width;
        if (next < until) {
            out.entries.push_back({u32(next), u32(until - next), kind_t::hole, {}});
            ++result.holes;
        }
    };
    auto append = [&](directory_t &out, const entry_t &e) {
        gap(out, e.first);
        out.entries.push_back(e);
    };
    auto emit = [&](auto &self, directory_t &out, u32 first, u32 width,
                    std::span<const page_ref_t> pages) -> void {
        if (std::ranges::none_of(pages, &page_ref_t::mapped))
            return;
        child_t c{kind_t::dense, first, width, u32(pages.size()), {pages.begin(), pages.end()}};
        if (auto wire = encode_child(c)) {
            append(out, {first, width, wire->kind, put_node(wire->bytes)});
            ++result.children_new;
            return;
        }
        need(width > 1, errc_t::unsupported, "single leaf exceeds node capacity");
        ++result.splits;
        const auto half = width / 2;
        const auto cut  = std::min<std::size_t>(half * leaf_pages, pages.size());
        self(self, out, first, half, pages.first(cut));
        if (cut < pages.size())
            self(self, out, first + half, half, pages.subspan(cut));
    };
    // Prior child boundaries constrain subdivision even if one half is a hole.
    auto visit = [&](auto &self, directory_t &out, const directory_t *prior, u32 first, u32 width) -> void {
        if (first >= out.leaves())
            return;
        const entry_t *existing = nullptr;
        if (prior) {
            auto it = std::ranges::lower_bound(prior->entries, first, {}, &entry_t::first);
            if (it != prior->entries.end() && it->kind == kind_t::hole)
                ++it;
            if (it != prior->entries.end() && it->first < std::min<u64>(u64(first) + width, out.leaves()))
                existing = &*it;
        }
        if (existing && existing->width < width) {
            self(self, out, prior, first, width / 2);
            self(self, out, prior, first + width / 2, width / 2);
            return;
        }
        const auto start   = u64(first) * leaf_pages;
        const auto end     = std::min(out.pages(), start + width * leaf_pages);
        auto       change  = replacements.lower_bound(start);
        const bool written = change != replacements.end() && change->first < end;
        if (!existing && !written)
            return;
        const auto valid = existing ? valid_pages(*prior, *existing) : 0;
        if (existing && !written && valid == end - start && !intersects(start, end)) {
            append(out, *existing);
            ++result.children_reused;
            return;
        }
        std::vector<page_ref_t> pages(end - start);
        if (existing) {
            const auto                     limit = std::min<u64>(end, start + valid);
            std::shared_ptr<const child_t> base;
            for (auto i = start; i < limit; ++i) {
                if (intersects(i, i + 1) || replacements.contains(i))
                    continue;
                if (!base)
                    base = reader_.fetch_child(*prior, *existing);
                pages[i - start] = base->pages[i - start];
            }
        }
        for (; change != replacements.end() && change->first < end; ++change)
            pages[change->first - start] = change->second;
        emit(emit, out, first, width, pages);
    };

    // Each step examines at most 256 slots. Empty subtrees need no objects.
    // Use wide ends: even the last aligned four-leaf group ends at 2^32.
    auto rebuild = [&](auto &self, directory_t &out, const directory_t *prior) -> void {
        if (!out.level) {
            for (u64 first = out.first; first < out.leaves(); first += max_width)
                visit(visit, out, prior, u32(first), max_width);
            return;
        }
        const auto stride = dir_leaves(out.level - 1);
        for (u64 first = out.first; first < out.leaves(); first += stride) {
            const auto start   = first * leaf_pages;
            const auto limit   = (first + stride) * leaf_bytes;
            const auto end     = std::min(out.pages(), (first + stride) * leaf_pages);
            const auto change  = replacements.lower_bound(start);
            const bool written = change != replacements.end() && change->first < end;
            const auto clear   = cleared.upper_bound(start);
            if (!written && clear != cleared.begin() && std::prev(clear)->second >= end)
                continue;

            directory_t sub;
            sub.first                                  = u32(first);
            sub.level                                  = out.level - 1;
            sub.eof                                    = std::min(out.eof, limit);
            const bool                         changed = written || intersects(start, end);
            std::shared_ptr<const directory_t> loaded;
            const directory_t                 *base = nullptr;
            if (prior && prior->level == out.level) {
                const auto it = std::ranges::lower_bound(prior->entries, first, {}, &entry_t::first);
                if (it != prior->entries.end() && it->first == first && it->kind == kind_t::directory) {
                    if (!changed && sub.eof == std::min(prior->eof, limit)) {
                        append(out, *it);
                        ++result.directories_reused;
                        continue;
                    }
                    loaded = reader_.descend(*prior, *it);
                    base   = loaded.get();
                }
            }
            else if (prior && first == 0) {
                // Growth: the former root belongs only under the leftmost path.
                if (!changed && prior->level == sub.level && prior->eof == sub.eof) {
                    append(out, {0, sub.leaves(), kind_t::directory, *parent});
                    ++result.directories_reused;
                    continue;
                }
                base = prior;
            }
            if (!base && !written)
                continue;
            self(self, sub, base);
            if (!sub.entries.empty()) {
                gap(sub, sub.leaves());
                const auto id = put_node(encode_directory(sub));
                append(out, {sub.first, sub.leaves() - sub.first, kind_t::directory, id});
                ++result.directories_new;
            }
        }
    };
    d.level    = root_level(d.eof);
    auto prior = old;
    if (!d.eof || prior->entries.empty() ||
        (prior->entries.size() == 1 && prior->entries.front().kind == kind_t::hole))
        prior.reset();
    // Shrink: discard entire upper levels and their right siblings.
    while (prior && prior->level > d.level) {
        const auto &left = prior->entries.front();
        prior            = left.kind == kind_t::hole ? nullptr : reader_.descend(*prior, left);
    }
    rebuild(rebuild, d, prior.get());
    gap(d, d.leaves());
    result.entries = d.entries.size();
    result.root    = put_node(encode_directory(d));
    ++result.directories_new;
    return result;
}
} // namespace scoped
