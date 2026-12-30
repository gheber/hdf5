#include <filesystem>
#include <iostream>
#include <random>
#include <type_traits>

#include "objstore/local_store.hpp"
#include "scoped.hpp"

namespace {
using namespace scoped;
namespace fs         = std::filesystem;
constexpr u64 leaf   = leaf_pages * page_bytes;
constexpr u64 extent = max_width * leaf;
static_assert(!std::is_copy_constructible_v<lru_t<int>> && !std::is_copy_assignable_v<lru_t<int>>);
static_assert(!std::is_copy_constructible_v<reader_t>);

void
check(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}

void
rejects(errc_t code, auto action)
{
    try {
        action();
    }
    catch (const failure_t &f) {
        if (f.code != code)
            throw;
        return;
    }
    throw std::runtime_error("expected failure, operation succeeded");
}

struct counts_t {
    u64 commits = 0, splits = 0, reused = 0, ranges = 0, bytes = 0;
    u64 corruptions = 0, read_faults = 0, write_faults = 0;

    void
    compare(reader_t &r, const sha256_t &root, view_t model, u64 offset, u64 length)
    {
        auto data = r.read(root, offset, length);
        if (!std::ranges::equal(data, model.subspan(offset, length)))
            throw std::runtime_error("range mismatch: root=" + hex(root) + " offset=" +
                                     std::to_string(offset) + " length=" + std::to_string(length));
        ++ranges;
        bytes += length;
    }
};

void
adaptive_reads(object_store_t &store, const sha256_t &root, view_t model, counts_t &counts)
{
    reader_options_t opts{.page_cache_pages = 8, .adaptive = true};
    reader_t         r(store, opts);
    const auto      &s    = r.stats;
    auto             read = [&](u64 n) { counts.compare(r, root, model, n * page_bytes, 1); };
    read(0);
    read(40); // Leave all three predictions from the first stream unused.
    read(41);
    read(41);
    check(s.spec_hits == 1 && !s.window_grows && s.spec_pages == 6 && r.readahead_pages() == 4,
          "repeated demand hit trained the window twice");
    read(42);
    read(43);
    check(s.window_grows == 1 && r.readahead_pages() == 8 && !s.spec_evictions, "no adaptive growth");
    read(44); // Eight pages displace the old stream and four consumed pages.
    check(s.range_gets == 3 && s.payload_bytes == 16 * page_bytes && s.metadata_gets == 2 &&
              s.spec_evictions == 3 && s.window_shrinks == 1 && r.readahead_pages() == 4,
          "unused eviction did not halve the grown window once");
    for (u64 n = 45; n <= 52; ++n)
        read(n);
    check(s.window_grows == 2 && s.peak_window_pages == 8 && s.window_shrinks == 1 &&
              s.payload_bytes == 24 * page_bytes,
          "consumed victims penalized the stream");
    read(100);
    check(s.window_resets == 2 && s.payload_bytes == 28 * page_bytes && r.readahead_pages() == 2,
          "jump carried a large prediction or failed to back off");
    read(101);
    read(102);
    read(103);
    check(r.readahead_pages() == 8, "did not recover from backoff");
    reader_t   base(store);
    writer_t   writer(store, base);
    const auto other = writer.commit(root, std::array{op_t::p(extent - page_bytes, page_bytes)}).root;
    counts.compare(r, other, model, 104 * page_bytes, 1);
    check(s.window_resets == 3 && s.payload_bytes == 32 * page_bytes, "root change retained window");
    counts.compare(r, root, model, 105 * page_bytes, 2 * page_bytes);
    check(r.readahead_pages() == 4 && s.payload_bytes == 32 * page_bytes, "old root trained new stream");
    reader_t tiny(store, {.page_cache_pages = 1, .adaptive = true});
    counts.compare(tiny, root, model, 0, 1);
    check(tiny.stats.payload_bytes == page_bytes && !tiny.stats.spec_pages, "cache cap ignored");
    opts.readahead_pages = 4;
    rejects(errc_t::invalid_argument, [&] { reader_t conflict(store, opts); });
}

void
corruption(object_store_t &store, const sha256_t &root, view_t model, counts_t &counts)
{
    constexpr auto node = immutable_kind_t::node;
    auto           put  = [&](view_t wire) {
        auto id = digest(wire);
        take(store.put_immutable(node, hex(id), wire));
        return id;
    };
    auto reject = [&](const sha256_t &bad) {
        rejects(errc_t::corrupt, [&] { reader_t(store).read(bad, 0, 1); });
        ++counts.corruptions;
    };
    // Recompute both integrity layers so malformed lengths reach the decoder.
    auto append = [&](const sha256_t &id) {
        auto wire = take(store.get_immutable(node, hex(id), k_max_node_bytes));
        wire.insert(wire.end() - 4, 4, std::byte{0x5a});
        auto crc = crc32c(view_t(wire).first(wire.size() - 4));
        for (unsigned i = 0; i < 4; ++i)
            wire[wire.size() - 4 + i] = std::byte((crc >> (8 * i)) & 255);
        return put(wire);
    };
    reject(append(root));
    reader_t clean(store);
    auto     original = clean.directory(root);
    auto     d        = *original;
    auto    &entry    = d.entries.at(0);
    auto     child    = *clean.child(d, entry);
    reject(entry.id); // A child is not a directory.
    entry.id = append(entry.id);
    reject(put(encode_directory(d)));

    // Shorten only the directory EOF. The page CRC is valid, but the second
    // byte now lies in padding. Warm the page under the original EOF first.
    writer_t   writer(store, clean);
    const auto full    = writer.commit(std::nullopt, std::array{op_t::w(0, {std::byte{1}, std::byte{2}})});
    auto       clipped = *clean.directory(full.root);
    check(clean.read(full.root, 1, 1) == bytes_t{std::byte{2}}, "missing tail fixture");
    clipped.eof         = 1;
    const auto bad_tail = put(encode_directory(clipped));
    for (const auto &op : {op_t::t(2), op_t::w(extent, {std::byte{3}})}) {
        rejects(errc_t::corrupt, [&] { writer.commit(bad_tail, std::array{op}); });
        ++counts.corruptions;
    }
    const auto replaced = writer.commit(bad_tail, std::array{op_t::w(0, bytes_t(page_bytes, std::byte{4}))});
    check(clean.read(replaced.root, 0, page_bytes) == bytes_t(page_bytes, std::byte{4}), "tail replacement");
    const auto cleared = writer.commit(bad_tail, std::array{op_t::p(0, 1), op_t::t(page_bytes)});
    check(clean.read(cleared.root, 0, page_bytes) == bytes_t(page_bytes), "tail clear");

    // Demand and speculative bytes have separate admission rules.
    reader_options_t opts{256 * 1024, 4, 4};
    reader_t         ahead(store, opts);
    counts.compare(ahead, root, model, 1, 3);
    counts.compare(ahead, root, model, page_bytes + 3, 7);
    const auto &s = ahead.stats;
    check(s.metadata_gets == 2 && s.pack_heads == 1 && s.range_gets == 1 &&
              s.payload_bytes == 4 * page_bytes && s.useful_bytes == 10 && s.page_misses == 1 &&
              s.page_hits == 1 && ahead.pages_used() == 4,
          "incorrect read-ahead accounting");
    // A store that confirms the total in each range reply needs no separate pack HEAD.
    reader_options_t confirmed{256 * 1024, 4, 0, true};
    reader_t         no_head(store, confirmed);
    counts.compare(no_head, root, model, 1, 3);
    check(no_head.stats.pack_heads == 0 && no_head.stats.range_gets == 1, "pack HEAD not skipped");
    counts.compare(ahead, root, model, extent - 1, 1);
    check(s.payload_bytes == 5 * page_bytes, "read-ahead crossed EOF");
    fault_store_t inject(store);
    inject.arm(fault_t::short_read, 2);
    reader_t fallback(inject, opts);
    counts.compare(fallback, root, model, 0, 1);
    check(inject.fired && fallback.stats.range_gets == 2 && fallback.pages_used() == 1,
          "failed speculative fetch did not retry demand alone");
    auto speculative = child;
    speculative.pages.at(1).crc ^= 1;
    entry.id        = put(encode_child(speculative).value().bytes);
    auto     broken = put(encode_directory(d));
    reader_t limited_ahead(store, opts);
    counts.compare(limited_ahead, broken, model, 0, 1);
    check(limited_ahead.pages_used() == 1, "bad speculative CRC admitted");
    rejects(errc_t::corrupt, [&] { limited_ahead.read(broken, page_bytes, 1); });

    opts.readahead_pages = 0;
    opts.adaptive        = true;
    inject.arm(fault_t::short_read, 2);
    reader_t adaptive(inject, opts);
    counts.compare(adaptive, root, model, 0, 1);
    check(inject.fired && adaptive.stats.spec_fallbacks == 1 && !adaptive.stats.spec_pages &&
              adaptive.pages_used() == 1,
          "adaptive demand retry");
    reader_t clipped_ahead(store, opts);
    counts.compare(clipped_ahead, broken, model, 0, 1);
    check(clipped_ahead.pages_used() == 1 && clipped_ahead.stats.spec_pages == 3, "adaptive CRC admission");
    rejects(errc_t::corrupt, [&] { clipped_ahead.read(broken, page_bytes, 1); });
    counts.compare(adaptive, root, model, extent - 1, 1);
    check(adaptive.stats.payload_bytes == 2 * page_bytes, "adaptive read crossed EOF");

    auto bad_crc = child;
    bad_crc.pages.at(0).crc ^= 1;
    auto wire = encode_child(bad_crc);
    check(wire.has_value(), "cannot encode changed CRC");
    entry.id           = put(wire->bytes);
    auto     wrong_crc = put(encode_directory(d));
    reader_t retry(store);
    rejects(errc_t::corrupt, [&] { retry.read(wrong_crc, 0, 1); });
    ++counts.corruptions;
    check(!retry.pages_used(), "failed CRC admitted a page");
    counts.compare(retry, root, model, 0, page_bytes);
    rejects(errc_t::corrupt, [&] { reader_t(store).verify_deep(wrong_crc); });
    ++counts.corruptions;
    entry.kind      = kind_t::sparse;
    auto wrong_kind = put(encode_directory(d));
    rejects(errc_t::corrupt, [&] { reader_t(store).child(d, entry); });
    reject(wrong_kind);

    auto bad_size = child;
    for (auto &p : bad_size.pages)
        ++p.pack_pages;
    const auto changed      = encode_child(bad_size).value();
    entry.kind              = changed.kind;
    entry.id                = put(changed.bytes);
    const auto bad_geometry = put(encode_directory(d));
    reader_t   geometry(store);
    rejects(errc_t::short_object, [&] { geometry.read(bad_geometry, 0, 1); });
    ++counts.corruptions;
    counts.compare(geometry, root, model, 0, page_bytes);
    // A verified page from the good root cannot vouch for a different pack size.
    rejects(errc_t::corrupt, [&] { geometry.read(bad_geometry, 0, 1); });
    ++counts.corruptions;
    check(std::ranges::equal(geometry.page(*original, 0).value(), model.first(page_bytes)),
          "failed to switch back to retained directory");

    // Alias physical pages across two children. Reloading the directory evicts
    // the first child; the second must still fail before any payload read.
    for (auto *other : {&bad_crc, &bad_size}) {
        other->first       = max_width;
        const auto  second = encode_child(*other).value();
        directory_t pair   = *original;
        pair.eof           = 2 * extent;
        pair.entries.push_back({max_width, max_width, second.kind, put(second.bytes)});
        const auto id = put(encode_directory(pair));
        reader_t   limited(store, {second.bytes.size(), 0});
        auto       snapshot = limited.directory(id);
        limited.child(*snapshot, snapshot->entries.front());
        snapshot = limited.directory(id);
        check(limited.meta_evictions() == 2, "expected directory and first child eviction");
        rejects(errc_t::corrupt, [&] { limited.child(*snapshot, snapshot->entries.back()); });
        ++counts.corruptions;
    }
}

void
faults(object_store_t &store, const sha256_t &root, view_t model, counts_t &counts)
{
    fault_store_t injected(store);
    // The first two pages are in separate packs. Include failure after a good run.
    auto read_fault = [&](fault_t fault, u64 target, errc_t code) {
        reader_t   r(injected);
        bytes_t    out(2 * page_bytes, std::byte{0xa5});
        const auto before = out;
        injected.arm(fault, target);
        rejects(code, [&] { r.read(root, 0, out); });
        check(injected.fired && out == before && !r.pages_used(), "read fault exposed partial data");
        injected.disarm();
        counts.compare(r, root, model, 0, out.size());
        ++counts.read_faults;
    };
    // Two node GETs, then a stat and a range GET for each pack.
    for (u64 i = 0; i < 6; ++i) {
        read_fault(fault_t::fail_io, i, errc_t::io_error);
        read_fault(fault_t::fail_not_found, i, errc_t::not_found);
    }
    for (u64 i = 0; i < 4; ++i) {
        read_fault(fault_t::short_read, i, errc_t::short_object);
        read_fault(fault_t::flip_bit, i, errc_t::corrupt);
    }
    for (u64 i = 0; i < 2; ++i)
        read_fault(fault_t::size_lie, i, errc_t::corrupt);

    // Keep parent reads outside the injector. Target pack, child and directory PUTs.
    reader_t parent(store);
    writer_t w(injected, parent);
    for (auto fault : {fault_t::fail_io, fault_t::lost_reply}) {
        for (unsigned i = 0; i < 3; ++i) {
            const auto       offset = 17 + counts.write_faults;
            auto             value  = model[offset] ^ std::byte{0xff};
            const std::array ops{op_t::w(offset, {value})};
            injected.arm(fault, i);
            rejects(errc_t::io_error, [&] { w.commit(root, ops); });
            check(injected.fired, "write fault not reached");
            injected.disarm();
            reader_t fresh(store);
            counts.compare(fresh, root, model, 0, page_bytes);
            auto retry       = w.commit(root, ops);
            auto expected    = bytes_t(model.begin(), model.begin() + page_bytes);
            expected[offset] = value;
            counts.compare(fresh, retry.root, expected, 0, page_bytes);
            check(w.commit(root, ops).root == retry.root, "retry changed root");
            ++counts.write_faults;
        }
    }
}

constexpr u64 window = dir_leaves(0) * leaf;

void
directory_corruption(object_store_t &store, const sha256_t &root, counts_t &counts)
{
    constexpr auto node = immutable_kind_t::node;
    auto           put  = [&](view_t wire) {
        const auto id = digest(wire);
        take(store.put_immutable(node, hex(id), wire));
        return id;
    };
    reader_t   r(store);
    const auto good   = *r.directory(root);
    auto       bad    = good;
    auto       reject = [&](const sha256_t &id) {
        bad.entries.at(1).id = id;
        const auto broken    = put(encode_directory(bad));
        // The first path remains usable. The second must check its binding even
        // when its ID hits the first directory in the cache.
        check(r.read(broken, 0, 1) == bytes_t{std::byte{1}}, "read traversed corrupt sibling");
        rejects(errc_t::corrupt, [&] { r.read(broken, window, 1); });
        rejects(errc_t::corrupt, [&] { r.verify_deep(broken); });
        ++counts.corruptions;
    };
    reject(good.entries.front().id);
    reject(root); // directory at the wrong level
    auto wire      = take(store.get_immutable(node, hex(good.entries.at(1).id), k_max_node_bytes));
    auto wrong_end = decode_directory(wire);
    --wrong_end.eof; // same leaf and page counts, different byte binding
    reject(put(encode_directory(wrong_end)));
    wire.back() ^= std::byte{1};
    reject(put(wire)); // correct SHA, bad CRC
    for (auto pos : {std::size_t{7}, std::size_t{24}, dir_header, dir_header + 4, dir_header + 8}) {
        auto malformed = encode_directory(good);
        malformed[pos] ^= std::byte{0x80};
        const auto crc = crc32c(view_t(malformed).first(malformed.size() - 4));
        for (unsigned i = 0; i < 4; ++i)
            malformed[malformed.size() - 4 + i] = std::byte((crc >> (8 * i)) & 255);
        rejects(errc_t::corrupt, [&] { r.directory(put(malformed)); });
        ++counts.corruptions;
    }
    fault_store_t injected(store);
    injected.arm(fault_t::flip_bit, 1);
    rejects(errc_t::corrupt, [&] { reader_t(injected).read(root, 0, 1); });
    check(injected.fired, "directory fault not reached");
    ++counts.read_faults;
}

void
sparse_levels(object_store_t &store)
{
    reader_t                            r(store);
    writer_t                            writer(store, r);
    std::array<sha256_t, max_level + 1> roots;
    auto offset = [](unsigned level) -> u64 { return level ? dir_leaves(level - 1) * leaf : 0; };
    std::optional<sha256_t> parent;
    // A distinct one-page pack per bottom directory makes a skipped branch
    // visible in the audit even though it counts physical, not logical, pages.
    for (unsigned level = 0; level <= max_level; ++level) {
        const auto next = writer.commit(parent, std::array{op_t::w(offset(level), {std::byte(level + 1)})});
        roots[level]    = next.root;
        parent          = next.root;
        check(r.directory(next.root)->level == level, "sparse root promotion");
        for (unsigned i = 0; i <= level; ++i)
            check(r.read(next.root, offset(i), 1) == bytes_t{std::byte(i + 1)}, "lost sparse marker");
        const auto audit = r.verify_deep(next.root);
        check(audit.packs == level + 1 && audit.pages == level + 1, "incomplete sparse directory audit");
    }
    for (unsigned level = max_level; level > 0; --level) {
        const auto smaller = writer.commit(parent, std::array{op_t::t(offset(level - 1) + 1)});
        check(smaller.root == roots[level - 1], "sparse shrink did not restore prior root");
        parent = smaller.root;
    }
    const auto grown = writer.commit(parent, std::array{op_t::t(offset(max_level) + 1)});
    for (unsigned level = 1; level <= max_level; ++level)
        check(r.read(grown.root, offset(level), 1) == bytes_t(1), "sparse regrowth revived marker");
    check(r.verify_deep(grown.root).packs == 1, "discarded sparse pack still reachable");
}

void
multilevel(object_store_t &store, counts_t &counts)
{
    constexpr auto   node = immutable_kind_t::node;
    constexpr auto   pack = immutable_kind_t::pack;
    counting_store_t io(store);
    reader_t         base(io);
    writer_t         writer(io, base);
    // One physical page per four-leaf region exercises the same directory
    // fanout as a dense image, without requiring a multi-gigabyte fixture.
    constexpr u64     regions = 14 * 1024 * leaf / extent + 1;
    std::vector<op_t> marks;
    for (u64 i = 0; i < regions; ++i)
        marks.push_back(op_t::w(i * extent, {std::byte(i % 251 + 1)}));
    const auto seed = writer.commit(std::nullopt, marks);
    check(seed.children_new == regions && regions > dir_max_entries, "missing large directory");
    reader_t r(io);
    io.counts    = {};
    const auto d = r.directory(seed.root);
    check(d->level == 1 && d->entries.size() == 57 && io.counts.read_calls() == 1, "eager tree open");
    check(r.read(seed.root, window, 1) == marks[window / extent].data && io.counts.of(node).get_calls == 3 &&
              io.counts.of(pack).range_bytes == page_bytes,
          "point read fetched unrelated paths");
    check(r.verify_deep(seed.root).pages == regions, "incomplete directory audit");
    directory_corruption(store, seed.root, counts);

    const std::array patch{op_t::w(window - 3, bytes_t(6, std::byte{42}))};
    io.counts         = {};
    const auto edited = writer.commit(seed.root, patch);
    check(edited.directories_new == 3 && edited.directories_reused == d->entries.size() - 2 &&
              io.counts.of(node).get_calls == 5 && io.counts.of(node).put_calls == 5,
          "boundary edit did not copy exactly two paths");
    const auto next = r.directory(edited.root);
    check(
        std::equal(d->entries.begin() + 2, d->entries.end(), next->entries.begin() + 2, next->entries.end()),
        "unchanged directory IDs not preserved");
    io.counts = {};
    check(r.read(edited.root, window - 3, 6) == patch[0].data && io.counts.of(pack).range_calls == 1,
          "cross-directory run not coalesced");
    const auto punched  = writer.commit(edited.root, std::array{op_t::p(window - 2, 4)});
    auto       expected = patch[0].data;
    std::fill_n(expected.begin() + 1, 4, std::byte{});
    check(r.read(punched.root, window - 3, 6) == expected, "boundary punch");
    const auto small = writer.commit(punched.root, std::array{op_t::t(window - 1)});
    check(r.directory(small.root)->level == 0, "root not demoted");
    const auto high = writer.commit(small.root, std::array{op_t::w(max_eof - 1, {std::byte{99}})});
    expected.back() = std::byte{};
    check(r.read(high.root, window - 3, 6) == expected, "regrowth revived discarded bytes");
    check(r.read(high.root, max_eof - 1, 1) == bytes_t{std::byte{99}} &&
              r.read(high.root, max_eof, 0).empty(),
          "maximum EOF");
    rejects(errc_t::invalid_argument, [&] { r.read(high.root, max_eof, 1); });
    rejects(errc_t::invalid_argument, [&] { writer.commit(high.root, std::array{op_t::t(max_eof + 1)}); });
    io.counts = {};
    check(reader_t(io).read(high.root, max_eof / 2, 9) == bytes_t(9) && io.counts.read_calls() == 1,
          "hole fetched descendants");
    check(r.verify_deep(high.root).packs == 3, "maximum EOF deep audit");
    const auto empty = writer.commit(high.root, std::array{op_t::p(0, max_eof)});
    check(empty.directories_new == 1 && !r.verify_deep(empty.root).packs &&
              r.read(empty.root, max_eof - 1, 1) == bytes_t(1),
          "whole-tree punch");
    check(r.read(edited.root, window - 3, 6) == patch[0].data &&
              r.read(seed.root, (regions - 1) * extent, 1) == marks.back().data &&
              r.page(*d, 0).value().front() == std::byte{1},
          "historical multilevel read");
    std::cout << "tree_children=" << seed.children_new << " tree_eof=" << d->eof
              << " directories_reused=" << edited.directories_reused << '\n';
}

void
qualify(counting_store_t &store)
{
    counts_t                   counts;
    reader_t                   base(store);
    writer_t                   writer(store, base);
    constexpr reader_options_t limits{k_max_node_bytes, 3};
    reader_t                   probe(store, limits);
    std::mt19937               rng(0x53434452);
    bytes_t                    model(extent);
    for (auto &b : model)
        b = std::byte(rng() & 255);
    const std::array seed{op_t::w(0, model)};
    const auto       initial = writer.commit(std::nullopt, seed).root;
    ++counts.commits;
    auto root = initial;
    auto prev = probe.directory(root);
    check(prev->entries.size() == 1 && prev->entries.front().kind == kind_t::dense, "not a dense seed");
    adaptive_reads(store, initial, model, counts);
    corruption(store, initial, model, counts);

    // A different page in each commit keeps all the new pack IDs live. Grow the
    // dictionary past capacity at width four, then again at width two.
    for (unsigned i = 0; i < 320; ++i) {
        const u64 offset = u64(i) * page_bytes + rng() % (page_bytes - 32);
        bytes_t   patch(32);
        for (auto &b : patch)
            b = std::byte(rng() & 255);
        patch.front() = model[offset] ^ std::byte{1};
        std::copy(patch.begin(), patch.end(), model.begin() + offset);
        const std::array ops{op_t::w(offset, std::move(patch))};
        auto             result = writer.commit(root, ops);
        root                    = result.root;
        ++counts.commits;
        counts.splits += result.splits;
        auto d = probe.directory(root);
        check(d->eof == extent && result.mapped_pages == 1, "unexpected edit geometry");
        u64 reused = 0;
        for (const auto &e : prev->entries) {
            if (i >= e.first * leaf_pages && i < (e.first + e.width) * leaf_pages)
                continue;
            check(std::ranges::find(d->entries, e) != d->entries.end(), "untouched sibling changed");
            ++reused;
        }
        check(reused == result.children_reused, "incorrect reuse count");
        counts.reused += reused;
        prev = d;
        counts.compare(probe, root, model, i * page_bytes, page_bytes);
        for (unsigned j = 0; j < 8; ++j) {
            const u64 start = rng() % extent;
            counts.compare(probe, root, model, start,
                           std::min<u64>(extent - start, rng() % (4 * page_bytes)));
        }
        if (result.splits)
            counts.compare(probe, root, model, 0, extent);
    }
    check(counts.splits >= 2 && counts.reused && prev->entries.front().width == 1, "missing split or reuse");
    for (u64 boundary = leaf; boundary < extent; boundary += leaf)
        counts.compare(probe, root, model, boundary - 13, page_bytes + 21);
    counts.compare(probe, root, model, extent, 0);
    rejects(errc_t::invalid_argument, [&] { probe.read(root, extent, 1); });
    counts.compare(probe, root, model, 0, extent);
    counts.compare(probe, initial, seed.front().data, 0, extent);
    check(probe.meta_evictions() && probe.page_evictions() && probe.meta_used() <= limits.meta_cache_bytes &&
              probe.pages_used() <= limits.page_cache_pages,
          "cache eviction or budget failure");
    auto deep = probe.verify_deep(root);
    check(deep.packs == counts.commits && deep.pages == extent / page_bytes + counts.commits - 1,
          "unexpected live pack inventory");
    faults(store, root, model, counts);
    sparse_levels(store);
    multilevel(store, counts);
    std::cout << "commits=" << counts.commits << " splits=" << counts.splits << " reused=" << counts.reused
              << " ranges=" << counts.ranges << " bytes=" << counts.bytes << '\n'
              << "corruptions=" << counts.corruptions << " read_faults=" << counts.read_faults
              << " write_faults=" << counts.write_faults << '\n'
              << "meta_evictions=" << probe.meta_evictions() << " page_evictions=" << probe.page_evictions()
              << " deep_packs=" << deep.packs << " deep_pages=" << deep.pages << '\n'
              << format_counts(store.counts);
}
} // namespace

int
main(int argc, char **argv)
{
    try {
        check(argc == 2, "usage: qualify NEW_SCRATCH_DIRECTORY");
        const fs::path scratch(argv[1]);
        check(fs::create_directories(scratch), "scratch directory must not already exist");
        fs::create_directory(scratch / "external");
        auto             local = take(local_store_t::open({scratch / "lineage", scratch / "external"}));
        counting_store_t store(*local);
        qualify(store);
        return 0;
    }
    catch (const std::exception &e) {
        std::cerr << "qualify: " << e.what() << '\n';
        return 1;
    }
}
