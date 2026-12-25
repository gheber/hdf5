#include <array>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <vector>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "store_test_process.hpp"

namespace {

using namespace objstore;
using namespace objstore_test;
namespace fs = std::filesystem;

constexpr std::size_t page_size = 4096;

struct range_t {
    std::size_t offset, size;
};

std::vector<range_t>
ranges(immutable_kind_t kind, std::size_t size)
{
    if (kind == immutable_kind_t::pack) {
        CHECK(size == 12364);
        return {{0, 64}, {64, page_size}, {4160, page_size}, {8256, page_size}, {12352, 12}};
    }
    if (kind == immutable_kind_t::node) {
        CHECK(size == 256); // Header, bitmap and records for slots 0, 1, 2 and 255.
        return {{0, 32}, {32, 32}, {64, 48}, {112, 48}, {160, 48}, {208, 48}};
    }
    CHECK(size >= 180 + k_min_commit_var_bytes && size <= k_max_commit_bytes);
    return {{0, 176}, {176, size - 176}};
}

// Derive the manifest from the writer's input, never from a read of the stored object.
void
record_object(std::ostream &out, immutable_kind_t kind, const write_object_result_t &object,
              std::span<const std::byte> encoded)
{
    CHECK(sha256_hex(encoded).value() == object.id_hex);
    out << object.id_hex << ' ' << encoded.size();
    for (auto [offset, size] : ranges(kind, encoded.size()))
        out << ' ' << sha256_hex(encoded.subspan(offset, size)).value();
    out << '\n';
}

std::string
check_ranges(object_store_t &store, std::istream &in, immutable_kind_t kind)
{
    std::string id, digest;
    std::size_t length;
    CHECK(in >> id >> length);
    CHECK(store.stat_immutable(kind, id).value().size == length);
    for (auto [offset, size] : ranges(kind, length)) {
        CHECK(in >> digest);
        std::vector<std::byte> bytes(size, std::byte{0xa5});
        CHECK(store.get_immutable_range(kind, id, offset, bytes));
        CHECK(sha256_hex(bytes).value() == digest);
        if (kind == immutable_kind_t::pack && size == page_size) {
            std::array<std::byte, page_size> page{};
            CHECK(read_pack_page(store, id, offset, page_size, page));
            CHECK(std::ranges::equal(page, bytes));
        }
    }
    return id;
}

void
record_ref(std::ostream &out, const write_ref_result_t &result, const sha256_t &tip)
{
    CHECK(result.outcome == cas_outcome_t::ok && result.err == errc_t::ok);
    CHECK(!result.version_token.empty() && result.attempted_head.tip_commit_id == tip);
    const auto &head = result.attempted_head;
    out << format_hex64(head.tip_commit_id) << ' ' << format_hex32(head.generation) << ' '
        << format_hex32(head.incarnation) << ' ' << std::quoted(result.version_token) << '\n';
}

loaded_ref_t
load_ref(std::istream &in, const std::string &commit_id)
{
    std::string tip, generation, incarnation, token;
    CHECK(in >> tip >> generation >> incarnation >> std::quoted(token));
    CHECK(tip == commit_id && !token.empty());
    return {{parse_hex64(tip).value(), parse_hex32(generation).value(), parse_hex32(incarnation).value()},
            token};
}

void
check_ref(object_store_t &store, const loaded_ref_t &expected)
{
    const auto actual = read_ref(store, "main").value();
    CHECK(actual.head == expected.head && actual.version_token == expected.version_token);
}

void
save(const fs::path &path, const std::ostringstream &out, int flags)
{
    CHECK(out.good());
    const fd_t file(::open(path.c_str(), O_WRONLY | O_CLOEXEC | flags, 0600));
    file.write_bytes(out.view().data(), out.view().size());
}

void
write_initial(object_store_t &store, const fs::path &path)
{
    std::ostringstream     out;
    std::vector<std::byte> pages(3 * page_size);
    for (std::size_t i = 0; i < pages.size(); ++i)
        pages[i] = static_cast<std::byte>((i + i / page_size) % 251);
    const auto pack = write_pack(store, 12, pages).value();
    record_object(out, immutable_kind_t::pack, pack, encode_pack(12, pages).value());

    node_t leaf;
    for (std::size_t i = 0; i < 3; ++i)
        leaf.slots[i] = {slot_kind_t::page, pack.id, 64 + i * page_size};
    // Reuse a real pack page so the last slot cannot be mistaken for an empty neighbor.
    leaf.slots[255] = leaf.slots[1];
    const auto node = write_node(store, leaf).value();
    record_object(out, immutable_kind_t::node, node, encode_node(leaf).value());

    commit_t root;
    root.op_id        = mint_id128().value();
    root.branch       = "main";
    root.eof          = leaf.slots.size() * page_size;
    root.root_node_id = node.id;
    root.height       = 1;
    root.provenance   = "reopen writer";
    const auto commit = write_commit(store, root).value();
    record_object(out, immutable_kind_t::commit, commit, encode_commit(root).value());
    record_ref(out, create_ref(store, "main", commit.id), commit.id);
    save(path, out, O_CREAT | O_EXCL);
}

bool
lost(const auto &result)
{
    return result.outcome == cas_outcome_t::lost && result.err == errc_t::precondition_failed &&
           result.version_token.empty();
}

void
reopen(object_store_t &store, const fs::path &path, bool advance)
{
    std::string text(fs::file_size(path), '\0');
    const fd_t  file(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    CHECK(::read(file.fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()));
    std::istringstream in(text);
    const auto         pack_id = check_ranges(store, in, immutable_kind_t::pack);
    const auto         node_id = check_ranges(store, in, immutable_kind_t::node);
    const auto         root_id = check_ranges(store, in, immutable_kind_t::commit);
    const auto         prior   = load_ref(in, root_id);

    const auto pack = read_pack(store, pack_id).value();
    CHECK(pack.header.page_log2 == 12 && pack.header.page_count == 3);
    CHECK(sha256_hex(encode_pack(12, pack.pages).value()).value() == pack_id);
    const auto node = read_node(store, node_id).value();
    CHECK(node.level == 0 && sha256_hex(encode_node(node).value()).value() == node_id);
    for (std::size_t i = 0; i < 3; ++i) {
        CHECK(node.slots[i].kind == slot_kind_t::page && format_hex64(node.slots[i].object_id) == pack_id);
        CHECK(node.slots[i].byte_offset == 64 + i * page_size);
    }
    const auto &last = node.slots[255];
    CHECK(last.kind == slot_kind_t::page && format_hex64(last.object_id) == pack_id);
    CHECK(last.byte_offset == 64 + page_size);
    auto commit = read_commit(store, root_id).value();
    CHECK(!commit.parent_id && commit.branch == "main" && commit.eof == 256 * page_size);
    CHECK(sha256_hex(encode_commit(commit).value()).value() == root_id);
    CHECK(commit.height == 1 && format_hex64(commit.root_node_id) == node_id);
    if (advance) {
        CHECK((in >> std::ws).eof());
        check_ref(store, prior);
        commit.parent_id         = prior.head.tip_commit_id;
        commit.op_id             = mint_id128().value();
        commit.provenance        = "reopen advance";
        const auto         child = write_commit(store, commit).value();
        std::ostringstream out;
        record_object(out, immutable_kind_t::commit, child, encode_commit(commit).value());
        const auto next = advance_ref(store, "main", prior, child.id);
        record_ref(out, next, child.id);
        CHECK(next.version_token != prior.version_token);
        CHECK(next.attempted_head.incarnation == prior.head.incarnation);
        CHECK(next.attempted_head.generation != prior.head.generation);
        CHECK(lost(advance_ref(store, "main", prior, prior.head.tip_commit_id)));
        CHECK(lost(create_ref(store, "main", child.id)));
        save(path, out, O_APPEND);
    }
    else {
        const auto child_id = check_ranges(store, in, immutable_kind_t::commit);
        const auto current  = load_ref(in, child_id);
        CHECK((in >> std::ws).eof());
        CHECK(read_commit(store, child_id).value().parent_id == prior.head.tip_commit_id);
        check_ref(store, current);
        CHECK(lost(store.put_ref("main", encode_ref(prior.head).value(), if_match_t{prior.version_token})));
        check_ref(store, current);
    }
}

} // namespace

int
main(int argc, char **argv)
{
    return run_test_main([&] {
        if (argc == 1) {
            const scratch_dir_t dir("reopen");
            auto                lineage  = dir.lineage_root().string();
            auto                external = dir.external_root().string();
            auto                manifest = (dir.lineage_root().parent_path() / "manifest.txt").string();
            children_t          children;
            for (std::string phase : {"--write", "--advance", "--verify"}) {
                char *args[]{argv[0],         phase.data(),    lineage.data(),
                             external.data(), manifest.data(), nullptr};
                children.start([&] {
                    ::execv(args[0], args);
                    throw std::system_error(errno, std::generic_category(), "execv");
                });
                children.wait_last();
            }
            return;
        }
        CHECK(argc == 5);
        const std::string_view phase(argv[1]);
        CHECK(phase == "--write" || phase == "--advance" || phase == "--verify");
        const auto store = local_store_t::open({argv[2], argv[3], phase == "--write"}).value();
        if (phase == "--write")
            write_initial(*store, argv[4]);
        else
            reopen(*store, argv[4], phase == "--advance");
    });
}
