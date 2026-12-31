#include <fstream>
#include <memory>

#include "replay.hpp"
#include "store_test_common.hpp"

namespace replay {
using nt::bytes_t;
namespace {
using view_t = std::span<const std::byte>;

void
compare(const char *what, uint64_t start, view_t expected, view_t actual)
{
    const auto [a, b] = std::ranges::mismatch(expected, actual);
    if (a == expected.end() && b == actual.end())
        return;
    std::fprintf(stderr, "%s first difference at %zu: expected=%d actual=%d (-1=end), lengths=%zu/%zu\n",
                 what, size_t(start + (a - expected.begin())), a == expected.end() ? -1 : int(*a),
                 b == actual.end() ? -1 : int(*b), expected.size(), actual.size());
    CHECK(false);
}

// Walk the stored radix directly, without using the session's lookup or overlay.
void
walk(object_store_t &store, const sha256_t &id, unsigned height, uint8_t page_log2, uint64_t prefix,
     slots_t &slots)
{
    if (!height) {
        CHECK(is_all_zero(id));
        return;
    }
    const auto node = read_node_with_extents(store, format_hex64(id), page_log2).value();
    CHECK(node.level + 1u == height);
    for (size_t i = 0; i < node.slots.size(); ++i) {
        const auto &slot = node.slots[i];
        if (slot.kind == slot_kind_t::empty)
            continue;
        const auto index = prefix * k_node_fanout_m1 + i;
        if (slot.kind == slot_kind_t::native_extent) {
            CHECK(height == 2);
            // An extent replaces a full leaf, starting at the recorded pack offset.
            for (uint64_t j = 0; j < k_node_fanout_m1; ++j) {
                const auto  offset = slot.byte_offset + (j << page_log2);
                node_slot_t page{slot_kind_t::page, slot.object_id, offset};
                CHECK(slots.emplace(index * k_node_fanout_m1 + j, page).second);
            }
        }
        else if (height > 1) {
            CHECK(slot.kind == slot_kind_t::child);
            walk(store, slot.object_id, height - 1, page_log2, index, slots);
        }
        else
            CHECK(slot.kind == slot_kind_t::page && slots.emplace(index, slot).second);
    }
}

// One entry per visible mapping. No entry means base or hole, never an implicit
// lookup in the parent after a shrink. A new version has no slot until submitted.
struct version_t {
    node_slot_t slot;
    uint64_t    event{}, stage{};
};

struct pages_t {
    const size_t size;
    uint64_t     base_limit;
    bytes_t      image;
    struct traffic_t {
        bool   raw{}, metadata{}, unknown{};
        size_t submitted{}, stored{};
        const char *
        partition() const
        {
            if (unknown)
                return "unknown-bearing";
            if (raw && metadata)
                return "mixed";
            return raw ? "raw-only" : metadata ? "metadata-only" : "boundary-only";
        }
    };
    std::map<uint64_t, traffic_t> traffic;
    std::map<H5FD_mem_t, size_t>  written;
    std::map<uint64_t, version_t> mapped;
    result_t                      result;

    pages_t(object_store_t &store, const commit_t &parent, const bytes_t &bytes)
        : size(size_t{1} << parent.page_log2), base_limit(parent.base_limit), image(bytes)
    {
        slots_t inherited;
        walk(store, parent.root_node_id, parent.height, parent.page_log2, 0, inherited);
        for (const auto &[index, slot] : inherited)
            mapped.emplace(index, version_t{slot});
    }

    void
    replace(uint64_t index, uint64_t order)
    {
        auto &v = mapped[index];
        if (v.stage)
            std::printf("superseded page=%zu stage=%zu by event=%zu\n", size_t(index), size_t(v.stage),
                        size_t(order));
        v = {{}, order};
    }

    void
    boundary(uint64_t end, uint64_t order)
    {
        const auto index = end / size;
        if (end % size && mapped.contains(index)) {
            result.fixups.push_back(index);
            replace(index, order);
            std::printf("boundary event=%zu page=%zu prefix=%zu\n", size_t(order), size_t(index),
                        size_t(end % size));
        }
    }

    void
    apply(const nt::event_t &e, uint64_t eoa)
    {
        const uint64_t eof = image.size();
        if (e.op == "write" && e.length) {
            written[e.type] += e.length;
            const uint64_t end = e.address + e.length;
            if (e.address / size > eof / size)
                boundary(eof, e.order);
            for (auto p = e.address / size; p <= (end - 1) / size; ++p) {
                auto &t = traffic[p];
                if (e.type == H5FD_MEM_DEFAULT)
                    t.unknown = true;
                else if (e.type == H5FD_MEM_DRAW)
                    t.raw = true;
                else
                    t.metadata = true;
                result.touched.insert(p);
                // Only an identical partial patch within the old EOF can retain a stage.
                const auto start = std::max(e.address, p * size);
                const auto n     = std::min(end - start, size - start % size);
                const auto prior = mapped.find(p);
                if (n < size && start + n <= eof && prior != mapped.end() && prior->second.stage &&
                    std::ranges::equal(view_t(e.bytes).subspan(start - e.address, n),
                                       view_t(image).subspan(start, n)))
                    continue;
                replace(p, e.order);
            }
            image.resize(std::max(eof, end));
            std::ranges::copy(e.bytes, image.begin() + e.address);
        }
        if (e.op == "truncate") {
            if (eoa % size) {
                result.touched.insert(eoa / size);
                traffic.try_emplace(eoa / size);
            }
            if (eoa != eof)
                boundary(std::min(eoa, eof), e.order);
            if (eoa < eof) {
                base_limit  = std::min(base_limit, eoa);
                auto suffix = mapped.lower_bound(eoa / size + (eoa % size != 0));
                for (auto it = suffix; it != mapped.end(); ++it)
                    if (it->second.stage)
                        std::printf("trimmed page=%zu stage=%zu by event=%zu\n", size_t(it->first),
                                    size_t(it->second.stage), size_t(e.order));
                mapped.erase(suffix, mapped.end());
            }
            image.resize(eoa);
        }
    }

    void
    submit(object_store_t &store, const nt::request_t &r)
    {
        CHECK(!r.threw && r.error == errc_t::ok && r.receipt && r.length == r.bytes.size());
        CHECK(r.receipt->size == r.length && r.receipt->sha256 == sha256(r.bytes).value());
        CHECK(r.key == format_hex64(r.receipt->sha256));
        const auto header = decode_pack_header(r.bytes).value();
        CHECK((size_t{1} << header.page_log2) == size && header.page_count == r.slices.size());
        CHECK(!r.slices.empty() && r.length == k_pack_header_bytes + (size + 4) * r.slices.size());
        std::printf("pack stage=%zu phase=%s payload=%zu header=%zu integrity=%zu submitted=%zu stored=%zu\n",
                    size_t(r.order), r.phase.c_str(), size * r.slices.size(), k_pack_header_bytes,
                    4 * r.slices.size(), size_t(r.length), r.receipt->created ? size_t(r.length) : 0);
        size_t offset = k_pack_header_bytes;
        for (const auto &slice : r.slices) {
            CHECK(slice.offset == offset && slice.size == size);
            CHECK(mapped.contains(slice.page));
            auto &v = mapped.at(slice.page);
            CHECK(v.event && !v.stage && v.event < r.order);
            const auto start = slice.page * size;
            CHECK(start < image.size());
            bytes_t assembled(size);
            std::copy_n(image.begin() + start, std::min(size, image.size() - start), assembled.begin());
            std::printf("version=%zu stage=%zu page=%zu pack=%s offset=%zu\n", size_t(v.event),
                        size_t(r.order), size_t(slice.page), r.key.c_str(), offset);
            compare("submitted page", start, assembled, view_t(r.bytes).subspan(offset, size));
            // Reread even superseded and discarded stages after publication.
            bytes_t stored(size);
            CHECK(read_pack_page(store, r.key, offset, size, stored));
            compare("stored page", start, assembled, stored);
            traffic[slice.page].submitted += size;
            if (r.receipt->created)
                traffic[slice.page].stored += size;
            v.slot  = {slot_kind_t::page, r.receipt->sha256, offset};
            v.stage = r.order;
            offset += size;
        }
    }

    void
    flushed() const
    {
        for (const auto &[index, version] : mapped)
            CHECK(!version.event || version.stage);
    }

    void
    finish(object_store_t &store, const commit_t &child)
    {
        CHECK(child.eof == image.size() && child.base_limit == base_limit);
        std::erase_if(result.touched, [&](auto p) { return image.empty() || p > (image.size() - 1) / size; });
        for (const auto &[type, bytes] : written)
            std::printf("callback type=%d bytes=%zu\n", int(type), bytes);
        for (const auto &[index, t] : traffic)
            std::printf("page=%zu in-T=%d raw=%d metadata=%d %s payload submitted=%zu stored=%zu\n",
                        size_t(index), int(result.touched.contains(index)), int(t.raw), int(t.metadata),
                        t.partition(), t.submitted, t.stored);
        walk(store, child.root_node_id, child.height, child.page_log2, 0, result.slots);
        CHECK(result.slots.size() == mapped.size());
        for (const auto &[p, v] : mapped) {
            CHECK((!v.event || v.stage) && result.slots.contains(p));
            const auto &slot = result.slots.at(p);
            CHECK(slot.object_id == v.slot.object_id && slot.byte_offset == v.slot.byte_offset);
            bytes_t stored(size);
            CHECK(read_pack_page(store, format_hex64(slot.object_id), slot.byte_offset, size, stored));
            CHECK(!image.empty() && p <= (image.size() - 1) / size);
            // An unchanged parent slot can legally contain nonzero slack.
            auto visible = view_t(image).subspan(p * size, std::min(size, image.size() - p * size));
            compare("child page", p * size, visible, view_t(stored).first(visible.size()));
        }
    }
};

void
sizes(H5FD_t *file, const os_info_t &observed, uint64_t eoa, uint64_t eof)
{
    CHECK(observed.eoa == eoa && observed.eof == eof);
    CHECK(H5FDget_eoa(file, H5FD_MEM_DEFAULT) == eoa && H5FDget_eof(file, H5FD_MEM_DEFAULT) == eof);
}
} // namespace

nt::bytes_t
exported(object_store_t &store, const sha256_t &id)
{
    bytes_t bytes;
    CHECK(export_commit(store, id, {.base_verify = base_verify_t::on},
                        [&](auto block) -> objstore::result_t<void> {
                            bytes.insert(bytes.end(), block.begin(), block.end());
                            return {};
                        }));
    return bytes;
}

result_t
check(const nt::trace_t &log, uint64_t serial, object_store_t &store, const sha256_t &parent_id,
      const bytes_t &parent, const sha256_t &child_id)
{
    CHECK(serial && !log.lost);
    const auto from = read_commit(store, format_hex64(parent_id)).value();
    const auto to   = read_commit(store, format_hex64(child_id)).value();
    CHECK(from.eof == parent.size() && to.parent_id == parent_id && from.page_log2 == to.page_log2);
    pages_t                      pages(store, from, parent);
    objstore_test::scratch_dir_t scratch("native_replay", false);
    const auto                   path = scratch.lineage_root();
    std::ofstream                out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(parent.data()), parent.size());
    out.close();
    CHECK(out);
    auto fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(fapl >= 0 && H5Pset_fapl_sec2(fapl) >= 0);
    std::unique_ptr<H5FD_t, decltype(&H5FDclose)> file(H5FDopen(path.c_str(), H5F_ACC_RDWR, fapl, INT64_MAX),
                                                       H5FDclose);
    CHECK(H5Pclose(fapl) >= 0 && file);
    uint64_t eoa = 0, eof = parent.size(), order = 0;
    bool     committed     = false;
    auto     request       = log.requests.begin();
    auto     submit_before = [&](uint64_t limit) {
        for (; request != log.requests.end() && request->order < limit; ++request) {
            if (request->serial != serial || request->op != "put_immutable")
                continue;
            CHECK(!committed);
            if (request->kind == immutable_kind_t::pack)
                pages.submit(store, *request);
            if (request->kind == immutable_kind_t::commit) {
                CHECK(request->key == format_hex64(child_id));
                committed = true;
            }
        }
    };
    bool   closed = false, flush = false;
    size_t reads = 0;
    try {
        for (const auto &e : log.events) {
            if (e.serial != serial)
                continue;
            CHECK(e.order > order);
            order = e.order;
            submit_before(order);
            if (flush)
                pages.flushed();
            flush = e.op == "flush";
            sizes(file.get(), e.before, eoa, eof);
            // Wrapper events are stamped at entry. Their exit snapshots already
            // include the nested VFD callbacks that follow them in this stream.
            if (e.op == "H5Fopen" || e.op == "H5Fclose")
                continue;
            if (e.op == "get_eoa")
                CHECK(e.address == eoa);
            if (e.op == "get_eof")
                CHECK(e.address == eof);
            if (e.op == "close") {
                CHECK(!closed && e.result == 0);
                closed = true;
            }
            if (e.op == "set_eoa" || e.op == "read" || e.op == "write" || e.op == "flush" ||
                e.op == "truncate") {
                CHECK(!closed && e.result == 0);
                if (e.op == "set_eoa") {
                    eoa = e.address;
                    CHECK(H5FDset_eoa(file.get(), e.type, eoa) >= 0);
                }
                else if (e.op == "flush")
                    CHECK(H5FDflush(file.get(), H5P_DEFAULT, e.closing) >= 0);
                else if (e.op == "truncate") {
                    CHECK(H5FDtruncate(file.get(), H5P_DEFAULT, e.closing) >= 0);
                    eof = eoa;
                }
                else {
                    CHECK(e.address <= eoa && e.length <= eoa - e.address && e.length == e.bytes.size());
                    if (e.op == "read") {
                        bytes_t bytes(e.length, std::byte{0xa5});
                        if (e.length)
                            CHECK(H5FDread(file.get(), e.type, H5P_DEFAULT, e.address, e.length,
                                           bytes.data()) >= 0);
                        compare("callback read", e.address, bytes, e.bytes);
                        ++reads;
                    }
                    else if (e.length) {
                        CHECK(H5FDwrite(file.get(), e.type, H5P_DEFAULT, e.address, e.length,
                                        e.bytes.data()) >= 0);
                        eof = std::max(eof, e.address + e.length);
                    }
                }
                pages.apply(e, eoa);
            }
            sizes(file.get(), e.after, eoa, eof);
        }
        CHECK(closed && H5FDclose(file.release()) >= 0);
        submit_before(UINT64_MAX);
        CHECK(committed);
        pages.finish(store, to);
        bytes_t       bytes(std::filesystem::file_size(path));
        std::ifstream in(path, std::ios::binary);
        CHECK(in.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
        compare("sec2 replay", 0, pages.image, bytes);
        pages.result.image = exported(store, child_id);
        compare("export", 0, bytes, pages.result.image);
    }
    catch (...) {
        for (const auto &e : log.events)
            if (e.serial == serial && e.order <= order)
                std::fprintf(stderr, "serial=%zu order=%zu %s %zu+%zu eoa=%zu eof=%zu closing=%d result=%d\n",
                             size_t(serial), size_t(e.order), e.op.c_str(), size_t(e.address), e.length,
                             size_t(e.after.eoa), size_t(e.after.eof), int(e.closing), e.result);
        throw;
    }
    std::printf("sec2 serial=%zu reads=%zu EOF=%zu T=%zu fixups=%zu mappings=%zu\n", size_t(serial), reads,
                size_t(eof), pages.result.touched.size(), pages.result.fixups.size(),
                pages.result.slots.size());
    return std::move(pages.result);
}
} // namespace replay
