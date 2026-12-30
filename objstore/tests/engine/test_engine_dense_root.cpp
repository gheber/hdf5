#include <algorithm>
#include <vector>

#include "counted_store.hpp"
#include "engine_fixture.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {
constexpr std::size_t page = 4096;
using bytes_t              = std::vector<std::byte>;

void
codec()
{
    dense_root_t input{{{1}, 65536, 65534, 0}, {{1}, 65536, 65535, 7}, {{1}, 65536, 1, 9}};
    const auto   wire = encode_dense_root(input).value().value();
    const auto   id   = sha256(wire).value();
    CHECK(wire.size() == 32 + 36 + 16 + 12);
    CHECK(decode_dense_root(wire, id, 3).value() == input);
    CHECK(!decode_dense_root(wire, id, 2));
    CHECK(!decode_dense_root(wire, id, 4));
    CHECK(!decode_dense_root(wire, {}, 3));
    for (std::size_t n = 0; n < wire.size(); ++n) {
        auto truncated = decode_dense_root(std::span(wire).first(n), id, 3);
        CHECK(!truncated && truncated.error().code == errc_t::short_object);
    }
    base_fixture_t  fixture;
    counted_store_t calls(*fixture.store);
    auto            reject = [&](const bytes_t &bad) {
        CHECK(!decode_dense_root(bad, sha256(bad).value(), 3));
        CHECK(!write_dense_root(calls, bad));
    };
    for (auto i : {0, 10, 24, 28, 32, 66, 68, 70, 72, 76, 78}) {
        auto bad = wire;
        bad[i] ^= std::byte{1};
        reject(bad);
    }
    auto bad = wire;
    std::copy_n(wire.begin() + 72, 4, bad.begin() + 80); // Duplicate physical ordinal, valid hash.
    reject(bad);
    bad = wire;
    bad.pop_back();
    reject(bad);
    bad.resize(wire.size() + 1);
    reject(bad);
    bad.resize(k_max_node_bytes + 1);
    reject(bad);
    reject({});
    CHECK(calls.nodes == 0);
    CHECK(write_dense_root(calls, wire));
    CHECK(calls.nodes == 1);
    input.back().pages--;
    CHECK(!encode_dense_root(input));
    input.back() = input.front();
    CHECK(!encode_dense_root(input).value()); // Aliasing can be represented by v3 only.
    input.back().crc++;
    CHECK(!encode_dense_root(input));

    dense_root_t limit;
    for (unsigned i = 0; i < k_max_dense_pages; ++i)
        limit.push_back({{2}, 65536, i, 0});
    CHECK(encode_dense_root(limit).value()->size() == k_max_node_bytes);
    std::swap(limit[0], limit[1]); // Still fully mapped; two extra runs overflow the object.
    CHECK(!encode_dense_root(limit).value());
}

struct fixture_t : base_fixture_t {
    test_journal_t  owner;
    engine_config_t cfg;
    fixture_t()
    {
        cfg.map_policy        = map_policy_t::scoped_adaptive;
        cfg.pack_target_bytes = 16 << 20;
        genesis_spec_t spec;
        spec.branch = "adaptive";
        CHECK(create_genesis(*store, *owner.journal, spec).status == publish_status_t::published);
    }
    auto
    open(object_store_t &target, std::size_t size)
    {
        auto writer = session_t::open_branch_write(target, *owner.journal, "adaptive", cfg).value();
        CHECK(writer->set_eoa(size));
        return writer;
    }
    auto
    publish(session_t &writer, bool dense)
    {
        auto result = writer.publish();
        CHECK(result.status == publish_status_t::published);
        auto commit = read_commit(*store, format_hex64(result.commit_id)).value();
        CHECK(commit.scoped && commit.dense_root == dense && commit.parent_id == writer.pinned_commit());
        CHECK(!dense || commit.height == 1);
        return result.commit_id;
    }
    void
    verify(const sha256_t &pin, const bytes_t &expected)
    {
        auto reader = session_t::open_commit(*store, pin, {}).value();
        check_reader(*reader, pin, expected, 0);
    }
};

void
history()
{
    fixture_t f;
    bytes_t   original(1025 * page - 7, std::byte{33});
    original[256 * page] = std::byte{55};
    counted_store_t initial(*f.store);
    auto            writer = f.open(initial, original.size());
    CHECK(writer->write(0, original));
    const auto a = f.publish(*writer, true);
    CHECK(initial.nodes == 1 && initial.packs == 1);
    const auto first = read_commit(*f.store, format_hex64(a)).value();
    auto       root =
        f.store->get_immutable(immutable_kind_t::node, format_hex64(first.root_node_id), k_max_node_bytes)
            .value();
    CHECK(root.size() == 32 + 36 + 8 + 4 * 1025);
    const auto pages = decode_dense_root(root, first.root_node_id, 1025).value();
    CHECK(pages.back().pages == 1025 && pages.back().ordinal == 1024);
    CHECK(!session_t::open_branch_write(*f.store, *f.owner.journal, "adaptive", {}));

    counted_store_t update(*f.store);
    writer                  = f.open(update, original.size());
    auto changed            = original;
    changed[256 * page + 1] = std::byte{44};
    CHECK(writer->write(256 * page + 1, std::span(changed).subspan(256 * page + 1, 1)));
    CHECK(writer->flush());
    check_bytes(*writer, 256 * page, std::span(changed).subspan(256 * page, page));
    const auto b = f.publish(*writer, true);
    CHECK(update.nodes == 1 && update.pack_sizes == std::vector<std::size_t>{64 + page + 4});

    counted_store_t fallback(*f.store);
    auto            extended = changed;
    extended.resize(1027 * page);
    extended.back() = std::byte{22};
    writer          = f.open(fallback, extended.size());
    CHECK(writer->write(extended.size() - 1, std::span(extended).last(1)));
    const auto c = f.publish(*writer, false);
    // Growth also zeroes the old partial page's slack; the other 1,024 pages stay in place.
    CHECK(fallback.nodes == 6);
    CHECK(fallback.pack_sizes == std::vector<std::size_t>{64 + 2 * (page + 4)});
    writer              = f.open(*f.store, extended.size());
    auto filled         = extended;
    filled[1025 * page] = std::byte{99};
    CHECK(writer->write(1025 * page, std::span(filled).subspan(1025 * page, 1)));
    const auto d = f.publish(*writer, false); // Filling the gap must not trigger promotion.
    f.verify(a, original);
    f.verify(b, changed);
    f.verify(c, extended);
    f.verify(d, filled);
}

void
overflow()
{
    fixture_t f;
    bytes_t   original(k_max_dense_pages * page, std::byte{1});
    auto      writer = f.open(*f.store, original.size());
    CHECK(writer->write(0, original));
    const auto      a = f.publish(*writer, true);
    counted_store_t calls(*f.store);
    writer       = f.open(calls, original.size());
    auto changed = original;
    std::fill_n(changed.begin() + page, page, std::byte{2});
    CHECK(writer->write(page, std::span(changed).subspan(page, page)));
    const auto b = f.publish(*writer, false);
    CHECK(calls.pack_sizes == std::vector<std::size_t>{64 + page + 4});
    f.verify(a, original);
    f.verify(b, changed);
}

struct damaged_t : counted_store_t {
    using counted_store_t::counted_store_t;
    bool damage_root = false, damage_payload = false;
    result_t<bytes_t>
    get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        auto wire = counted_store_t::get_immutable(kind, id, limit);
        if (wire && kind == immutable_kind_t::node && damage_root)
            wire->back() ^= std::byte{1};
        return wire;
    }
    result_t<void>
    get_checked_pack_range(std::string_view id, std::uint64_t total, std::uint64_t offset,
                           std::span<std::byte> out) override
    {
        auto result = counted_store_t::get_checked_pack_range(id, total, offset, out);
        if (result && damage_payload)
            out.back() ^= std::byte{1};
        return result;
    }
};

void
corruption()
{
    fixture_t f;
    bytes_t   data(2 * page, std::byte{42});
    auto      writer = f.open(*f.store, data.size());
    CHECK(writer->write(0, data));
    const auto pin = f.publish(*writer, true);
    damaged_t  calls(*f.store);
    auto       reader = session_t::open_commit(calls, pin, {}).value();
    CHECK(reader->set_eoa(data.size()));
    bytes_t out(data.size(), std::byte{17});
    calls.damage_root = true;
    check_error(reader->read(0, out), errc_t::corrupt);
    CHECK(!calls.pack_stats);
    calls.damage_root    = false;
    calls.damage_payload = true;
    check_error(reader->read(0, out), errc_t::corrupt);
    CHECK(out == bytes_t(data.size(), std::byte{17}));
    calls.damage_payload = false;
    check_bytes(*reader, 0, data);
    writer = f.open(calls, data.size());
    check_bytes(*writer, 0, data);
    CHECK(writer->write(0, bytes_t(page, std::byte{8})));
    calls.damage_root = true; // Publication must verify the parent again, even on a warm cache.
    CHECK(writer->publish().status != publish_status_t::published);
    CHECK(!calls.refs && read_ref(*f.store, "adaptive").value().head.tip_commit_id == pin);
}
} // namespace

int
main()
{
    return run_test_main([] {
        codec();
        history();
        overflow();
        corruption();
    });
}
