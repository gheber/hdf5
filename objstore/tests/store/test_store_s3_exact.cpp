// M7.2: read-only exact-commit exports through the S3 adapter against a loopback fixture server.
// See docs/m7-s3.md.
#include <array>
#include <atomic>
#include <fstream>
#include <map>
#include <span>

#include "objstore/onion.hpp"
#include "objstore/s3_store.hpp"
#include "engine_fixture.hpp"
#include "onion_fixtures.hpp"
#include "s3_loopback.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
namespace fs  = std::filesystem;
using bytes_t = std::vector<std::byte>;
using files_t = std::map<std::string, std::string>; // Absolute request path to object bytes.

constexpr auto canonical = "pair.h5";
constexpr auto onion     = "pair.h5.onion";

enum class mutation_t { none, missing, truncate, corrupt, trailing, version };
constexpr std::array bad_mutations{mutation_t::missing, mutation_t::truncate, mutation_t::corrupt,
                                   mutation_t::trailing};
const char *
name(mutation_t m)
{
    constexpr std::array names{"none", "missing", "truncate", "corrupt", "trailing", "version"};
    return names[static_cast<int>(m)];
}

std::string
slurp(const fs::path &path)
{
    std::ifstream file(path, std::ios::binary);
    CHECK(file);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

struct scenario_t {
    files_t  objects;
    sha256_t commit;
    bytes_t  expected;
    bool     versioned = false;
};

constexpr engine_config_t verified{.base_verify = base_verify_t::on};

scenario_t
stage(const scratch_dir_t &dir, object_store_t &store, const sha256_t &id, bytes_t expected,
      bool pinned = false)
{
    scenario_t s{{}, id, std::move(expected), pinned};
    bytes_t    local;
    CHECK(export_commit(store, id, verified, [&](auto part) -> result_t<void> {
        local.insert(local.end(), part.begin(), part.end());
        return {};
    }));
    CHECK(local == s.expected);
    const auto root = dir.lineage_root().parent_path();
    for (std::string kind : {"lineage/commits", "lineage/nodes", "lineage/packs", "external"}) {
        for (const auto &entry : fs::directory_iterator(root / kind)) {
            const auto key = entry.path().filename().string();
            if (kind == "lineage/commits" && key != format_hex64(id))
                continue; // No parent, journal or ref is needed to open the exact snapshot.
            auto bytes = slurp(entry.path());
            auto path  = "/bucket/" + kind + "/" + key;
            if (kind != "external")
                CHECK(sha256_hex(std::as_bytes(std::span(bytes))).value() == key);
            else if (pinned)
                path += key == canonical ? "?versionId=base-id" : "?versionId=sidecar-id";
            s.objects.emplace(path, std::move(bytes));
        }
    }
    CHECK(s.objects.contains("/bucket/lineage/commits/" + format_hex64(id)));
    return s;
}

enum class pack_step_t { bad_page, bad_crc, cold, warm, missing, retry };

void
run(const scenario_t &s, const std::string &target = {}, mutation_t fault = mutation_t::none,
    bool cached = false)
{
    // Change only a private copy of the chosen object, never the staged source.
    std::string damaged;
    if (!target.empty()) {
        damaged = s.objects.at(target);
        if (fault == mutation_t::truncate)
            damaged.pop_back();
        if (fault == mutation_t::trailing)
            damaged += 'x';
        if (fault == mutation_t::corrupt)
            damaged.at(k_pack_header_bytes) ^= 1; // Hit the first pack page, not an unused slice.
    }
    using enum pack_step_t;
    constexpr std::array                  steps{bad_page, bad_crc, cold, warm, missing, retry};
    std::atomic<std::size_t>              access{0};
    std::array<std::string, steps.size()> trace;
    s3_loopback_t                         server;
    server.start([&](const auto &method, const auto &path, const auto &range) -> std::string {
        CHECK(s.objects.contains(path)); // Includes exact version queries; no refs, listings or fallback.
        const bool pack = cached && path.contains("/packs/");
        const auto i    = access.load();
        if (pack && method == "HEAD")
            trace.at(i) += "HEAD";
        if ((pack && steps.at(i) == missing) || (path == target && fault == mutation_t::missing))
            return "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        const auto      &bytes = path == target ? damaged : s.objects.at(path);
        std::string_view body(bytes); // Do not copy an entire pack for every range request.
        std::string      status = "200 OK", headers;
        const bool ranged = method == "GET" && (path.contains("/packs/") || path.contains("/external/"));
        CHECK(ranged == !range.empty());
        if (ranged) {
            std::size_t first, last;
            char        end;
            CHECK(std::sscanf(range.c_str(), "bytes=%zu-%zu%c", &first, &last, &end) == 3 && end == '\r');
            CHECK(first <= last && last < bytes.size());
            auto total = bytes.size();
            if (pack) {
                const auto length = last - first + 1;
                trace.at(i) += first == 0 ? " header" : length == 4 ? " crc" : " page";
                // Keep the stat, payload and checksum valid. Only the GET total disagrees.
                if ((steps.at(i) == bad_page && first == k_pack_header_bytes) ||
                    (steps.at(i) == bad_crc && length == 4))
                    ++total;
            }
            status  = "206 Partial Content";
            headers = "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" +
                      std::to_string(total) + "\r\n";
            body = body.substr(first, last - first + 1);
        }
        if (s.versioned && path.contains("/external/")) {
            std::string pin = path.contains(".onion?") ? "sidecar-id" : "base-id";
            if (path == target && fault == mutation_t::version)
                pin = "other";
            headers += "x-amz-version-id: " + pin + "\r\n";
        }
        return "HTTP/1.1 " + status + "\r\nConnection: close\r\n" + headers +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
               (method == "HEAD" ? "" : std::string(body));
    });
    s3_store_config_t config;
    config.bucket        = "bucket";
    config.region        = "us-east-1";
    config.loopback_port = server.port;
    if (!s.versioned)
        config.immutable_external_keys = {"base", canonical, onion};
    auto store = s3_store_t::open(config).value();
    if (cached) {
        auto options           = verified;
        options.page_cache_max = 1;
        auto reader            = session_t::open_commit(*store, s.commit, options).value();
        CHECK(reader->set_eoa(s.expected.size()));
        const bytes_t sentinel(32, std::byte{0xa5});
        for (std::size_t i = 0; i < steps.size(); ++i) {
            access      = i;
            auto out    = sentinel;
            auto result = reader->read(0, out);
            if (steps[i] == bad_page || steps[i] == bad_crc || steps[i] == missing) {
                check_error(result, steps[i] == missing ? errc_t::not_found : errc_t::corrupt);
                CHECK(out == sentinel);
            }
            else
                CHECK(result && std::ranges::equal(out, std::span(s.expected).first(out.size())));
        }
        server.stop();
        if (server.failure)
            std::rethrow_exception(server.failure);
        CHECK(trace[0] == "HEAD header page");
        CHECK(trace[1] == "HEAD header page crc");
        CHECK(trace[2] == "HEAD header page crc");
        CHECK(trace[3] == "HEAD");
        CHECK(trace[4] == "HEAD");
        CHECK(trace[5] == "HEAD header page crc");
        return;
    }
    bytes_t image;
    auto    result = export_commit(*store, s.commit, verified, [&](auto part) -> result_t<void> {
        image.insert(image.end(), part.begin(), part.end());
        return {};
    });
    if (fault == mutation_t::none) {
        CHECK(result && image == s.expected);
        check_error(session_t::open_branch_read(*store, "main", verified), errc_t::unsupported);
        test_journal_t owner;
        check_error(session_t::open_branch_write(*store, *owner.journal, "main", verified),
                    errc_t::unsupported, reason_t::ref_pre_cas);
    }
    else {
        const auto code = fault == mutation_t::missing    ? errc_t::not_found
                          : fault == mutation_t::truncate ? errc_t::short_object
                                                          : errc_t::corrupt;
        check_error(result, code);
        CHECK(image.empty()); // These fixtures fit in one export chunk.
        auto reader = session_t::open_commit(*store, s.commit, verified);
        if (target.contains("/commits/"))
            check_error(reader, code);
        else {
            CHECK(reader && (*reader)->pinned_commit() == s.commit && (*reader)->set_eoa(s.expected.size()));
            bytes_t out(s.expected.size(), std::byte{0xa5});
            check_error((*reader)->read(0, out), code);
            CHECK(out == bytes_t(s.expected.size(), std::byte{0xa5}));
        }
    }
    store.reset();
    server.stop();
    if (server.failure)
        std::rethrow_exception(server.failure);
    if (target.empty()) {
        for (const auto &[path, data] : s.objects) {
            CHECK(std::ranges::contains(server.requests, "HEAD " + path));
            CHECK(std::ranges::contains(server.requests, "GET " + path));
        }
    }
    else
        CHECK(std::ranges::contains(server.requests, "HEAD " + target));
}

void
matrix(const scenario_t &s)
{
    run(s);
    for (const auto &[path, data] : s.objects) {
        for (auto fault : bad_mutations) {
            std::fprintf(stderr, "%s: %s\n", name(fault), path.c_str());
            run(s, path, fault);
        }
        if (path.contains("?versionId="))
            run(s, path, mutation_t::version);
    }
}

// Disk stands in for two retained S3 versions so an import can encode version bindings.
struct versioned_t : observed_store_t {
    using observed_store_t::observed_store_t;
    store_capabilities_t
    capabilities() const noexcept override
    {
        return {false, false, true};
    }
    static external_ref_t
    local(const external_ref_t &ext)
    {
        CHECK(ext.version == (ext.key == canonical ? "base-id" : "sidecar-id"));
        return {ext.key, {}};
    }
    result_t<object_meta_t>
    stat_external(const external_ref_t &ext) override
    {
        auto meta = observed_store_t::stat_external(local(ext));
        CHECK(meta);
        meta->version = ext.version;
        return meta;
    }
    result_t<void>
    get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out) override
    {
        return observed_store_t::get_external_range(local(ext), offset, out);
    }
};

scenario_t
onion_pair(map_policy_t policy, bool pinned)
{
    scratch_dir_t dir("s3_exact_onion");
    auto          disk = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    auto          pair = onion_fixtures::make_hdf5(onion_fixtures::layout_t::unaligned);
    pair.write_pair(dir.external_root() / canonical);
    versioned_t         versions(*disk);
    object_store_t     &store = pinned ? static_cast<object_store_t &>(versions) : *disk;
    onion_import_spec_t spec{
        {onion, pinned ? "sidecar-id" : "", pair.sidecar.size(), sha256(pair.sidecar).value()},
        commit_base_binding_t{canonical, pinned ? "base-id" : "", pair.base.size(),
                              sha256(pair.base).value()},
        1,
        "label",
        base_verify_t::on,
        policy};
    const auto id = import_onion(store, spec).value();
    const auto c  = read_commit(store, format_hex64(id)).value();
    CHECK(c.base && c.base->version == spec.base->version);
    CHECK(c.onion_v1 && c.onion_v1->version == spec.sidecar.version);
    return stage(dir, store, id, std::move(pair.expected), pinned);
}

constexpr std::uint64_t page = 4096, span_pages = 256;

std::array<std::byte, page>
contents(std::uint64_t number)
{
    // Per-page seeded splitmix64, so every page differs at every byte position.
    std::array<std::byte, page> b;
    std::uint64_t               state = number * 0x9e3779b97f4a7c15ULL + 1;
    for (std::size_t i = 0; i < page; i += 8) {
        std::uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z               = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z               = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        z ^= z >> 31;
        for (unsigned k = 0; k < 8; ++k)
            b[i + k] = static_cast<std::byte>((z >> (8 * k)) & 255);
    }
    return b;
}

scenario_t
dense(map_policy_t policy)
{
    scratch_dir_t  dir("s3_exact_dense");
    auto           store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    test_journal_t owner;
    auto           genesis = create_genesis(*store, *owner.journal, {"main", 12, {}, {}});
    CHECK(genesis.status == publish_status_t::published);
    const engine_config_t config{.pack_target_bytes = k_pack_header_bytes + span_pages * (page + 4),
                                 .map_policy        = policy};
    auto writer = session_t::open_branch_write(*store, *owner.journal, "main", config).value();
    CHECK(writer->set_eoa(span_pages * page));
    bytes_t expected;
    for (std::uint64_t p = 0; p < span_pages; ++p) {
        const auto bytes = contents(p);
        CHECK(writer->write(p * page, bytes));
        expected.insert(expected.end(), bytes.begin(), bytes.end());
    }
    const auto r = writer->publish();
    CHECK(r.status == publish_status_t::published);
    writer.reset();
    const auto c    = read_commit(*store, format_hex64(r.commit_id)).value();
    const auto root = read_node_with_extents(*store, format_hex64(c.root_node_id), 12).value();
    if (policy == map_policy_t::fixed) {
        CHECK(c.height == 1);
        for (const auto &slot : root.slots)
            CHECK(slot.kind == slot_kind_t::page);
    }
    else
        CHECK(c.height == 2 && root.slots[0].kind == slot_kind_t::native_extent);
    return stage(dir, *store, r.commit_id, std::move(expected));
}

// One cold read of nine adjacent pages must cost one HEAD, one payload range and one CRC range.
void
coalesce(const scenario_t &s)
{
    enum phase_t : std::size_t { prime, cold, warm, bad, refill, retry, rewarm, phases };
    std::atomic<std::size_t>                     phase{prime};
    std::array<std::vector<std::string>, phases> trace;
    constexpr std::uint64_t pages = 9, crc_page = 5; // Corrupt the CRC of the sixth page of the run.
    s3_loopback_t           server;
    server.start([&](const auto &method, const auto &path, const auto &range) -> std::string {
        CHECK(s.objects.contains(path));
        const auto      &bytes = s.objects.at(path);
        const bool       pack  = path.contains("/packs/");
        const auto       i     = phase.load();
        std::string_view body(bytes);
        std::string      status = "200 OK", headers;
        std::string      copy;
        if (pack && method == "HEAD")
            trace.at(i).push_back("HEAD");
        if (method == "GET" && pack) {
            std::size_t first, last;
            char        end;
            CHECK(std::sscanf(range.c_str(), "bytes=%zu-%zu%c", &first, &last, &end) == 3 && end == '\r');
            CHECK(first <= last && last < bytes.size());
            trace.at(i).push_back("GET " + std::to_string(first) + "-" + std::to_string(last));
            body = body.substr(first, last - first + 1);
            if (i == bad && first >= k_pack_header_bytes + span_pages * page) {
                copy = std::string(body);
                copy.at(4 * crc_page) ^= 1;
                body = copy;
            }
            status  = "206 Partial Content";
            headers = "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" +
                      std::to_string(bytes.size()) + "\r\n";
        }
        else if (method == "GET")
            CHECK(range.empty() || !pack);
        return "HTTP/1.1 " + status + "\r\nConnection: close\r\n" + headers +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
               (method == "HEAD" ? "" : std::string(body));
    });
    s3_store_config_t config;
    config.bucket                  = "bucket";
    config.region                  = "us-east-1";
    config.loopback_port           = server.port;
    config.immutable_external_keys = {"base", canonical, onion};
    auto store                     = s3_store_t::open(config).value();
    auto options                   = verified;
    options.page_cache_max         = 16;
    auto reader                    = session_t::open_commit(*store, s.commit, options).value();
    CHECK(reader->set_eoa(s.expected.size()));

    std::size_t packs = 0, pack_size = 0;
    for (const auto &[path, data] : s.objects)
        if (path.contains("/packs/"))
            ++packs, pack_size = data.size();
    CHECK(packs == 1);
    CHECK(pack_size == k_pack_header_bytes + span_pages * (page + 4));
    const auto crcs = k_pack_header_bytes + span_pages * page;
    auto       get  = [](std::uint64_t first, std::uint64_t len) {
        return "GET " + std::to_string(first) + "-" + std::to_string(first + len - 1);
    };
    auto pages_at = [&](std::uint64_t p) { return get(k_pack_header_bytes + p * page, pages * page); };
    auto crc_at   = [&](std::uint64_t p) { return get(crcs + 4 * p, 4 * pages); };
    auto read_run = [&](phase_t ph, std::uint64_t first, bool expect_ok) {
        phase              = ph;
        const auto    addr = first * page + 7; // Partial endpoints on both ends.
        const auto    len  = pages * page - 50;
        const bytes_t sentinel(len, std::byte{0xa5});
        auto          out = sentinel;
        auto          r   = reader->read(addr, out);
        if (expect_ok)
            CHECK(r && std::ranges::equal(out, std::span(s.expected).subspan(addr, len)));
        else {
            check_error(r, errc_t::corrupt);
            CHECK(out == sentinel); // Caller buffer is untouched on failure.
        }
    };

    // Prime the pack header with page zero.
    phase = prime;
    bytes_t zero(page);
    CHECK(reader->read(0, zero));
    CHECK(std::ranges::equal(zero, std::span(s.expected).first(page)));
    read_run(cold, 10, true);
    read_run(warm, 10, true);
    read_run(bad, 30, false);
    read_run(refill, 10, true); // The failure evicted the pack, so this is cold again with a header read.
    read_run(retry, 30, true);
    read_run(rewarm, 30, true);
    reader.reset();
    store.reset();
    server.stop();
    if (server.failure)
        std::rethrow_exception(server.failure);

    CHECK(trace[prime].size() == 4 && trace[prime][0] == "HEAD" && trace[prime][1].starts_with("GET 0-"));
    CHECK(trace[prime][2] == get(k_pack_header_bytes, page));
    CHECK(trace[prime][3] == get(crcs, 4));
    CHECK((trace[cold] == std::vector<std::string>{"HEAD", pages_at(10), crc_at(10)}));
    CHECK((trace[warm] == std::vector<std::string>{"HEAD"}));
    CHECK((trace[bad] == std::vector<std::string>{"HEAD", pages_at(30), crc_at(30)}));
    CHECK(trace[refill].size() == 4 && trace[refill][0] == "HEAD" && trace[refill][1].starts_with("GET 0-"));
    CHECK(trace[refill][2] == pages_at(10) && trace[refill][3] == crc_at(10));
    CHECK((trace[retry] == std::vector<std::string>{"HEAD", pages_at(30), crc_at(30)}));
    CHECK((trace[rewarm] == std::vector<std::string>{"HEAD"}));
}

void
exercise(std::string_view test)
{
    if (test == "dense") {
        const auto fixed  = dense(map_policy_t::fixed);
        const auto hybrid = dense(map_policy_t::hybrid);
        CHECK(fixed.expected == hybrid.expected);
        for (const auto *s : {&fixed, &hybrid})
            run(*s, {}, mutation_t::none, true);
        coalesce(fixed);
        coalesce(hybrid);
        matrix(fixed);
        matrix(hybrid);
    }
    else if (test == "t1") {
        const auto base = [] {
            base_fixture_t f;
            return stage(f.dir, *f.store, f.genesis, t1_base());
        }();
        CHECK(base.objects.contains("/bucket/external/base"));
        matrix(base);
    }
    else {
        CHECK(test == "onion_fixed" || test == "onion_hybrid");
        const auto policy = test == "onion_fixed" ? map_policy_t::fixed : map_policy_t::hybrid;
        matrix(onion_pair(policy, false));
        matrix(onion_pair(policy, true));
    }
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 2);
        exercise(argv[1]);
    });
}
