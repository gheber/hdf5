#include <algorithm>
#include <map>
#include <set>

#include "restart.hpp"

namespace restart {
namespace {
using kind_t = immutable_kind_t;
using nt::bytes_t;
using nt::request_t;

bool
covers(uint64_t start, uint64_t len, uint64_t target, uint64_t size)
{
    return start <= target && len >= size && target - start <= len - size;
}

void
check_word(const bytes_t &bytes, uint64_t offset, int32_t value)
{
    CHECK(covers(0, bytes.size(), offset, 4));
    for (unsigned i = 0; i < 4; ++i)
        CHECK(bytes[offset + i] == std::byte((uint32_t(value) >> (8 * i)) & 255));
}

const request_t &
stage_put(uint64_t serial)
{
    const request_t *found = nullptr;
    for (const auto &r : trace().requests) {
        if (r.serial != serial)
            continue;
        CHECK(r.op != "put_ref");
        if (r.op == "put_immutable") {
            CHECK(!found && r.phase == "stage" && r.kind == kind_t::pack);
            found = &r;
        }
    }
    CHECK(found && found->receipt && found->slices.size() == 1);
    return *found;
}

void
check_pack(const request_t &r)
{
    CHECK(!r.threw && r.error == errc_t::ok && r.receipt && r.receipt->size == r.length);
    CHECK(r.receipt->sha256 == sha256(r.bytes).value() && r.key == format_hex64(r.receipt->sha256));
    auto header = decode_pack_header(r.bytes).value();
    CHECK(header.page_log2 == 12 && header.page_count == r.slices.size() && !r.slices.empty());
    CHECK(r.length == r.bytes.size() && r.length == 64 + (page + 4) * r.slices.size());
    size_t ordinal = 0;
    for (const auto &slice : r.slices)
        CHECK(slice.offset == 64 + page * ordinal++ && slice.size == page);
}

struct totals_t {
    size_t count{}, submitted{}, stored{};
    void
    add(const request_t &r, bool created)
    {
        CHECK(r.length && r.length == r.bytes.size());
        ++count;
        submitted += r.length;
        if (created)
            stored += r.length;
    }
    void
    report(const char *name) const
    {
        std::printf(" %s=%zu/%zu/%zu", name, count, submitted, stored);
    }
};
} // namespace

void
check_stage(uint64_t serial, const fixture_t &s, int32_t expected)
{
    CHECK(!trace().lost);
    const auto &put = stage_put(serial);
    check_pack(put);
    const auto &slice = put.slices.front();
    CHECK(slice.page == s.address / page);
    size_t writes = 0;
    for (const auto &e : trace().events) {
        if (e.serial != serial || e.op != "write")
            continue;
        CHECK(e.order < put.order && e.result == 0 && e.type == H5FD_MEM_DRAW);
        CHECK(e.address == s.address && e.length == 4);
        check_word(e.bytes, 0, writes++ ? expected : interim);
    }
    CHECK(writes == (expected == interim ? 1u : 2u));
    check_word(put.bytes, slice.offset + s.address % page, expected);
    CHECK(std::ranges::any_of(trace().events, [&](const auto &e) {
        return e.serial == serial && e.sequence == put.sequence && e.order < put.order &&
               e.phase == "stage" && e.op == "flush" && !e.closing && e.result == 0;
    }));
    std::printf(
        "serial=%zu DRAW=%zu staged pack=%s offset=%zu payload=%zu header=64 integrity=4 stored=%zu refs=0\n",
        size_t(serial), writes * sizeof(int32_t), put.key.c_str(), size_t(slice.offset), size_t(slice.size),
        size_t(put.receipt->created ? put.length : 0));
}

void
check_read(uint64_t serial, hid_t d, const fixture_t &s, int32_t expected, bool staged)
{
    trace().phase          = staged ? "staged-read" : "cold-read";
    const auto first_event = trace().events.size(), first_request = trace().requests.size();
    CHECK(read_value(d) == expected && !trace().lost);
    // Restrict both streams to this H5Dread and the very same callback. In
    // particular, neither a partial write's read-modify-write nor a CRC counts.
    const auto *put    = staged ? &stage_put(serial) : nullptr;
    const auto  offset = put ? put->slices.front().offset : s.address;
    for (size_t i = first_event; i < trace().events.size(); ++i) {
        const auto &e = trace().events[i];
        if (e.serial != serial || e.op != "read" || e.type != H5FD_MEM_DRAW ||
            !covers(e.address, e.length, s.address, 4))
            continue;
        CHECK(e.result == 0 && e.bytes.size() == e.length);
        check_word(e.bytes, s.address - e.address, expected);
        for (size_t j = first_request; j < trace().requests.size(); ++j) {
            const auto &r = trace().requests[j];
            if (r.serial != serial || r.sequence != e.sequence || r.order <= e.order)
                continue;
            if (put ? (r.op != "get_immutable_range" || r.kind != kind_t::pack || r.key != put->key)
                    : (r.op != "get_external_range" || r.key != "base.h5"))
                continue;
            if (!covers(r.offset, r.length, offset, put ? page : sizeof(expected)))
                continue;
            CHECK(!r.threw && r.error == errc_t::ok && r.bytes.size() == r.length);
            check_word(r.bytes, offset - r.offset + (put ? s.address % page : 0), expected);
            if (put)
                CHECK(std::equal(put->bytes.begin() + offset, put->bytes.begin() + offset + page,
                                 r.bytes.begin() + (offset - r.offset)));
            std::printf("serial=%zu %s sequence=%zu DRAW=%zu+%zu key=%s range=%zu+%zu value=%d\n",
                        size_t(serial), e.phase.c_str(), size_t(e.sequence), size_t(e.address), e.length,
                        r.key.c_str(), size_t(r.offset), size_t(r.length), int(expected));
            return;
        }
    }
    CHECK(false && "missing raw callback and matching payload range");
}

void
check_publication(const os_info_t &i, string_view branch, bool fork, bool lost)
{
    CHECK(!trace().lost && is_lower_hex64(i.attempted));
    totals_t    packs, nodes, commits, refs;
    std::string token;
    for (const auto &r : trace().requests) {
        if (r.serial != i.serial)
            continue;
        CHECK(!r.threw);
        if (r.op == "get_ref") {
            CHECK(!fork && r.key == branch && token.empty() && !r.version.empty() && r.phase == "begin");
            token = r.version;
            CHECK(format_hex64(decode_ref(r.bytes).value().tip_commit_id) == i.pin);
        }
        if (r.op == "put_ref") {
            CHECK(r.phase == "publish" && r.key == branch && r.length == k_ref_encoded_size && r.condition);
            CHECK(r.outcome == (lost ? cas_outcome_t::lost : cas_outcome_t::ok));
            CHECK(format_hex64(decode_ref(r.bytes).value().tip_commit_id) == i.attempted);
            if (fork) {
                CHECK(std::holds_alternative<if_none_match_star_t>(*r.condition));
                CHECK(string_view(i.attempted) == i.pin);
            }
            else {
                CHECK(!token.empty() && std::get<if_match_t>(*r.condition).expected_token == token);
                CHECK(lost || (!r.version.empty() && r.version != token));
            }
            refs.add(r, !lost);
        }
        if (r.op == "put_immutable") {
            CHECK(!fork && r.kind && r.receipt && r.error == errc_t::ok && !refs.count);
            CHECK(r.receipt->size == r.length && r.key == sha256_hex(r.bytes).value());
            if (r.kind == kind_t::pack) {
                check_pack(r);
                packs.add(r, r.receipt->created);
            }
            else if (r.kind == kind_t::node) {
                const auto leaf  = decode_node(r.bytes).value();
                const auto count = std::ranges::count_if(
                    leaf.slots, [](const auto &slot) { return slot.kind != slot_kind_t::empty; });
                CHECK(r.phase == "publish" && leaf.level == 0 && count > 0 && count < 256);
                CHECK(!leaf.packs.empty());
                size_t expected = k_node_header_bytes + 4 + 8 * size_t(count);
                for (const auto &pack : leaf.packs) {
                    CHECK(pack.header.page_log2 == 12);
                    expected += 40 + 4 * pack.header.page_count;
                }
                CHECK(r.length == expected);
                nodes.add(r, r.receipt->created);
            }
            else {
                CHECK(r.kind == kind_t::commit && r.phase == "publish" && r.key == i.attempted);
                commits.add(r, r.receipt->created);
            }
        }
    }
    std::printf("serial=%zu %s %.*s %s requests/submitted/stored:", size_t(i.serial), fork ? "fork" : "edit",
                int(branch.size()), branch.data(), lost ? "lost" : "published");
    packs.report("packs");
    nodes.report("nodes");
    commits.report("commits");
    refs.report("refs");
    std::puts("");
    CHECK(refs.count == 1);
    CHECK(fork ? !packs.count && !nodes.count && !commits.count
               : packs.count && nodes.count == 1 && commits.count == 1);
}

// Fixture-specific proof: aligned, constant EOF, empty parent radix, one leaf.
// The general sec2 replay and boundary model can run here on the same inputs.
void
check_edit(const nt::trace_t &log, const edit_t &edit, object_store_t &store, const fixture_t &s,
           const bytes_t &parent, const bytes_t &exported)
{
    const auto serial = edit.info.serial, raw = s.address / page;
    CHECK(!log.lost && edit.info.eoa == s.length && edit.info.eof == s.length && edit.info.pin == s.id());
    const bool                   supersede = edit.test == "n1_flush";
    std::set<uint64_t>           touched, data, metadata;
    std::map<H5FD_mem_t, size_t> written;
    uint64_t                     close_flush = 0, flush_sequence = 0, super_write = 0, detach = 0;
    for (const auto &e : log.events) {
        if (e.serial != serial)
            continue;
        CHECK(e.before.eof == s.length && e.after.eof == s.length);
        if (e.op == "close")
            detach = e.order;
        if (e.op == "truncate")
            CHECK(e.result == 0 && e.after.eoa == s.length && e.after.eoa % page == 0);
        if (e.op == "flush" && e.closing) {
            CHECK(e.result == 0);
            close_flush    = e.order;
            flush_sequence = e.sequence;
        }
        if (e.op != "write" || !e.length)
            continue;
        CHECK(e.result == 0 && e.bytes.size() == e.length && covers(0, s.length, e.address, e.length));
        CHECK(e.type != H5FD_MEM_DEFAULT);
        written[e.type] += e.length;
        if (e.type == H5FD_MEM_SUPER && !e.address)
            super_write = e.order;
        for (uint64_t p = e.address / page; p <= (e.address + e.length - 1) / page; ++p) {
            touched.insert(p);
            (e.type == H5FD_MEM_DRAW ? data : metadata).insert(p);
        }
        std::printf("serial=%zu write order=%zu type=%d range=%zu+%zu\n", size_t(serial), size_t(e.order),
                    int(e.type), size_t(e.address), e.length);
    }
    CHECK(close_flush && close_flush < super_write && super_write < detach);
    CHECK(data == std::set<uint64_t>{raw} && metadata == std::set<uint64_t>{0});
    const size_t application = edit.test == "n1_strict" ? 4 : 8;
    CHECK(written[H5FD_MEM_DRAW] == application);
    CHECK(touched.size() == 2 && raw < k_node_fanout_m1);
    const auto child = read_commit(store, edit.info.attempted).value();
    CHECK(child.height == 1);
    const auto leaf = read_node(store, format_hex64(child.root_node_id)).value();
    CHECK(leaf.level == 0);
    std::map<uint64_t, size_t> submissions;
    size_t                     packs = 0, payload = 0;
    auto                       image = parent;
    auto                       event = log.events.begin();
    for (const auto &r : log.requests) {
        if (r.serial != serial || r.op != "put_immutable")
            continue;
        if (r.kind == kind_t::node)
            CHECK(r.key == format_hex64(child.root_node_id));
        if (r.kind != kind_t::pack)
            continue;
        ++packs;
        for (; event != log.events.end() && event->order < r.order; ++event)
            if (event->serial == serial && event->op == "write" && event->length)
                std::copy(event->bytes.begin(), event->bytes.end(), image.begin() + event->address);
        for (const auto &slice : r.slices) {
            const auto p = slice.page;
            const auto n = ++submissions[p];
            std::printf("serial=%zu stage=%s order=%zu page=%zu submission=%zu pack=%s offset=%zu\n",
                        size_t(serial), r.phase.c_str(), size_t(r.order), size_t(p), n, r.key.c_str(),
                        size_t(slice.offset));
            CHECK(touched.contains(p) && n <= (supersede && p == raw ? 2u : 1u));
            CHECK(std::equal(image.begin() + p * page, image.begin() + (p + 1) * page,
                             r.bytes.begin() + slice.offset));
            payload += slice.size;
            if (!p)
                CHECK(r.phase == "publish" && r.order > detach);
            else if (edit.test == "n1_strict" || n == 2)
                CHECK(r.phase == "close" && r.sequence == flush_sequence && r.order > close_flush &&
                      r.order < super_write);
            else
                CHECK(r.phase == "stage");
            const auto &slot   = leaf.slots[p];
            const bool  mapped = slot.kind == slot_kind_t::page && format_hex64(slot.object_id) == r.key &&
                                slot.byte_offset == slice.offset;
            if (supersede && p == raw && n == 1) {
                CHECK(!mapped);
                auto later = std::find_if(event, log.events.end(), [&](const auto &e) {
                    return e.serial == serial && e.op == "write" && covers(e.address, e.length, s.address, 4);
                });
                CHECK(later != log.events.end());
                std::printf("superseded stage=%zu by write=%zu extra=%zu\n", size_t(r.order),
                            size_t(later->order), size_t(slice.size));
            }
            else
                CHECK(mapped);
        }
    }
    CHECK(submissions.size() == touched.size() && submissions[0] == 1 &&
          submissions[raw] == (supersede ? 2 : 1));
    CHECK(payload == (touched.size() + supersede) * page && packs == 2 + size_t(supersede));
    for (size_t p = 0; p < leaf.slots.size(); ++p)
        if (!touched.contains(p))
            CHECK(leaf.slots[p].kind == slot_kind_t::empty);
    CHECK(exported == image);
    check_word(exported, s.address, edit.value);
    std::printf("serial=%zu application=%zu", size_t(serial), application);
    for (const auto &[type, bytes] : written)
        std::printf(" callback[%d]=%zu", int(type), bytes);
    std::printf(" T=%zu raw-only=%zu metadata-only=%zu mixed/unknown/boundary=0 payload=%zu headers=%zu "
                "integrity=%zu trimmed=0\n",
                touched.size(), size_t(page * submissions[raw]), size_t(page * submissions[0]), payload,
                64 * packs, 4 * (payload / page));
}
} // namespace restart
