#include "test_map.h"
#include <fstream>

#include "test_binding.hpp"
#include "objstore/local_store.hpp"
#include "replay.hpp"
#include "restart.hpp"

namespace restart {
namespace {
namespace fs = std::filesystem;
using nt::bytes_t;
constexpr size_t    tail = 100, cut = page + tail, length = 4 * page + tail;
constexpr std::byte patch{0xee};

// Build with M1: an M2 writer would sanitize the mapped page's nonzero EOF slack.
// In the shrink cases page 0 survives, page 1 straddles the cut, page 2 is a
// committed mapping, page 3 is base-only, and page 4 will have a private stage.
struct fixture_bytes_t {
    bool                shrink, mapped, write;
    bytes_t             base, payload, parent, expected;
    std::vector<size_t> indices{0};

    explicit fixture_bytes_t(string_view test)
        : shrink(test.starts_with("n3_shrink_")), mapped(test == "n3_shrink_mapped"),
          write(test == "n3_slack_write")
    {
        if (shrink) {
            base.resize(length);
            for (size_t i = 0; i < length; ++i)
                base[i] = std::byte(1 + i % 127);
            if (mapped)
                indices.push_back(1);
            indices.push_back(2);
            indices.push_back(4);
        }
        parent = base;
        parent.resize(shrink ? length : tail);
        for (auto p : indices) {
            const auto start = p * page;
            for (size_t i = 0; i < page; ++i) {
                const auto value = std::byte(128 + (start + i) % 127);
                payload.push_back(value);
                if (start + i < parent.size())
                    parent[start + i] = value;
            }
        }
        expected.assign(parent.begin(), parent.begin() + (shrink ? cut : tail));
        expected.resize(shrink ? length : page);
        if (write)
            expected.push_back(patch);
    }

    sha256_t
    setup() const
    {
        auto     store = local_store_t::open({fs::absolute("lineage"), fs::absolute("external")}).value();
        commit_t c;
        c.branch = "main";
        c.op_id  = mint_id128().value();
        c.eof    = parent.size();
        if (shrink) {
            std::ofstream out(base_path, std::ios::binary);
            out.write(reinterpret_cast<const char *>(base.data()), base.size());
            out.close();
            CHECK(out);
            c.base       = commit_base_binding_t{"base.h5", {}, base.size(), sha256(base).value()};
            c.base_limit = base.size();
        }
        node_t     leaf;
        const auto pack = write_pack(*store, 12, payload).value();
        for (size_t i = 0; i < indices.size(); ++i)
            leaf.slots[indices[i]] = {slot_kind_t::page, pack.id, k_pack_header_bytes + i * page};
        c.height           = 1;
        c.root_node_id     = write_node(*store, leaf).value().id;
        const auto id      = write_commit(*store, c).value().id;
        auto       journal = objstore_test::native_journal(".");
        CHECK(fork_branch(*store, *journal, id, "main").status == publish_status_t::published);
        CHECK(replay::exported(*store, id) == parent);
        return id;
    }
};

void
read_bytes(nt::callbacks_t cb, const bytes_t &expected, size_t extra = 0)
{
    const auto [cls, file] = cb;
    CHECK(cls->get_eof(file, H5FD_MEM_DEFAULT) == expected.size());
    CHECK(cls->get_eoa(file, H5FD_MEM_DEFAULT) == expected.size() + extra);
    bytes_t got(expected.size() + extra, std::byte{0xff});
    CHECK(cls->read(file, H5FD_MEM_DRAW, H5P_DEFAULT, 0, got.size(), got.data()) == 0);
    auto want = expected;
    want.resize(got.size());
    CHECK(got == want);
}

void
edit(nt::callbacks_t cb, const fixture_bytes_t &s)
{
    const auto [cls, file] = cb;
    trace().phase          = "probe";
    CHECK(cls->set_eoa(file, H5FD_MEM_DEFAULT, s.parent.size() + 73) == 0);
    read_bytes(cb, s.parent, 73);
    if (s.shrink) {
        trace().phase = "discarded-stage";
        // Make the discarded stage differ from both the committed page and a hole.
        CHECK(s.parent.back() != patch);
        CHECK(cls->write(file, H5FD_MEM_DRAW, H5P_DEFAULT, length - 1, 1, &patch) == 0);
        CHECK(cls->flush(file, H5P_DEFAULT, false) == 0);
        trace().phase = "shrink";
        CHECK(cls->set_eoa(file, H5FD_MEM_DEFAULT, cut) == 0);
        CHECK(cls->truncate(file, H5P_DEFAULT, false) == 0);
        read_bytes(cb, bytes_t(s.parent.begin(), s.parent.begin() + cut));
        CHECK(cls->flush(file, H5P_DEFAULT, false) == 0);
    }
    trace().phase = "grow";
    CHECK(cls->set_eoa(file, H5FD_MEM_DEFAULT, s.expected.size()) == 0);
    CHECK(cls->get_eof(file, H5FD_MEM_DEFAULT) == (s.shrink ? cut : tail));
    if (s.write)
        CHECK(cls->write(file, H5FD_MEM_DRAW, H5P_DEFAULT, page, 1, &patch) == 0);
    else
        CHECK(cls->truncate(file, H5P_DEFAULT, false) == 0);
    read_bytes(cb, s.expected);
}
} // namespace

void
synthetic(string_view test, bool writer)
{
    const fixture_bytes_t s(test);
    sha256_t              parent{}, child{};
    if (writer)
        parent = s.setup();
    else {
        std::string id;
        CHECK(std::ifstream("published") >> id);
        child = parse_hex64(id).value();
    }
    os_store_t *store{};
    CHECK(os_store_open(fs::absolute("lineage").c_str(), fs::absolute("external").c_str(), &store) == OS_OK);
    CHECK(objstore_test::bind_native(store, ".") == OS_OK);
    trace().enabled = true;
    trace().phase   = "begin";
    os_txn_t  *t{};
    const auto selector = writer ? "main" : format_hex64(child);
    CHECK(test_begin(store, writer ? OS_UPDATE : OS_COMMIT, selector.c_str(), nullptr, "bytes", 0, &t) ==
          OS_OK);
    os_info_t info;
    CHECK(os_info(t, &info) == OS_OK && info.pin == format_hex64(writer ? parent : child));
    const auto cb = nt::callbacks(t);
    CHECK(cb.cls && cb.file && !cb.cls->get_eoa(cb.file, H5FD_MEM_DEFAULT));
    if (writer)
        edit(cb, s);
    else {
        trace().phase = "verify";
        CHECK(cb.cls->set_eoa(cb.file, H5FD_MEM_DEFAULT, s.expected.size()) == 0);
        read_bytes(cb, s.expected);
    }
    CHECK(cb.cls->close(cb.file) == 0);
    CHECK(os_info(t, &info) == OS_OK && info.state == OS_FAILED && !info.attachments && !info.first_failure);
    if (writer) {
        trace().phase     = "publish";
        const auto result = nt::publish_synthetic(t);
        CHECK(result.status == publish_status_t::published);
        child = result.commit_id;
    }
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK && os_store_free(&store) == OS_OK && !trace().lost);
    auto backend = local_store_t::open({fs::absolute("lineage"), fs::absolute("external"), false}).value();
    CHECK(read_ref(*backend, "main").value().head.tip_commit_id == child);
    if (writer) {
        std::printf("synthetic application=%zu\n", size_t(s.shrink || s.write));
        const auto result = replay::check(trace(), info.serial, *backend, parent, s.parent, child);
        CHECK(result.image == s.expected);
        if (s.shrink) {
            CHECK((result.touched == std::set<uint64_t>{1, 4}));
            CHECK(result.slots.size() == 1 + size_t(s.mapped) && result.slots.contains(0));
            CHECK(result.slots.contains(1) == s.mapped);
            CHECK(result.fixups == std::vector<uint64_t>(s.mapped ? 2 : 0, 1));
        }
        else {
            CHECK(result.fixups == std::vector<uint64_t>{0} && !result.touched.contains(0));
            CHECK(result.touched.size() == size_t(s.write) && result.touched.contains(1) == s.write);
            CHECK(result.slots.contains(0) && result.slots.contains(1) == s.write);
        }
        std::ofstream out("published");
        out << format_hex64(child) << '\n';
        out.close();
        CHECK(out);
    }
    else
        CHECK(replay::exported(*backend, child) == s.expected);
    std::printf("%s id=%s length=%zu SHA-256=%s\n", writer ? "published" : "reopened",
                format_hex64(child).c_str(), s.expected.size(), sha256_hex(s.expected).value().c_str());
}
} // namespace restart
