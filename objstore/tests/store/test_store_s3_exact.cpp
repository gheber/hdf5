// M7.2: read-only exact-commit exports through the S3 adapter against a loopback fixture server.
// See docs/history/m7-s3.md.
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
dense(map_policy_t policy, bool conventional = false)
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
    auto c    = read_commit(*store, format_hex64(r.commit_id)).value();
    auto root = read_node_with_extents(*store, format_hex64(c.root_node_id), 12).value();
    if (policy == map_policy_t::fixed) {
        CHECK(c.height == 1 && root.packs.size() == 1);
        for (const auto &slot : root.slots)
            CHECK(slot.kind == slot_kind_t::page);
    }
    else
        CHECK(c.height == 2 && root.slots[0].kind == slot_kind_t::native_extent);
    if (!conventional)
        return stage(dir, *store, r.commit_id, std::move(expected));

    // Preserve the physical CRC range tests with the same pack and a conventional leaf.
    CHECK(policy == map_policy_t::fixed);
    const auto compact = format_hex64(c.root_node_id);
    root.packs.clear();
    c.root_node_id = write_node(*store, root).value().id;
    c.op_id        = mint_id128().value();
    auto s         = stage(dir, *store, write_commit(*store, c).value().id, std::move(expected));
    CHECK(s.objects.erase("/bucket/lineage/nodes/" + compact) == 1); // Only reachable objects in matrix.
    return s;
}

// Observe the actual response body after slicing pack ranges. HEAD advertises size but sends no body.
auto
open_dense_store(s3_loopback_t &server, const files_t &objects, auto observe)
{
    server.start([&objects, observe](const auto &method, const auto &path, const auto &range) {
        const auto      &bytes = objects.at(path);
        std::string_view body(bytes);
        std::string      status = "200 OK", headers;
        std::size_t      first  = 0;
        const bool       ranged = method == "GET" && path.contains("/packs/");
        CHECK(ranged == !range.empty());
        if (ranged) {
            std::size_t last;
            char        end;
            CHECK(std::sscanf(range.c_str(), "bytes=%zu-%zu%c", &first, &last, &end) == 3 && end == '\r');
            CHECK(first <= last && last < bytes.size());
            body    = body.substr(first, last - first + 1);
            status  = "206 Partial Content";
            headers = "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" +
                      std::to_string(bytes.size()) + "\r\n";
        }
        std::string payload = method == "HEAD" ? "" : std::string(body);
        observe(method, path, first, payload);
        return "HTTP/1.1 " + status + "\r\nConnection: close\r\n" + headers +
               "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + payload;
    });
    s3_store_config_t config;
    config.bucket        = "bucket";
    config.region        = "us-east-1";
    config.loopback_port = server.port;
    return s3_store_t::open(config).value();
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
    auto                    store = open_dense_store(
        server, s.objects, [&](const auto &method, const auto &path, std::size_t first, std::string &body) {
            if (!path.contains("/packs/"))
                return;
            const auto i = phase.load();
            if (method == "HEAD")
                trace.at(i).push_back("HEAD");
            else {
                const auto last = first + body.size() - 1;
                trace.at(i).push_back("GET " + std::to_string(first) + "-" + std::to_string(last));
                if (i == bad && first >= k_pack_header_bytes + span_pages * page)
                    body.at(4 * crc_page) ^= 1;
            }
        });
    auto options           = verified;
    options.page_cache_max = 16;
    auto reader            = session_t::open_commit(*store, s.commit, options).value();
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
shared_nodes()
{
    // Sparse writes keep both children as leaves even with hybrid promotion enabled.
    constexpr auto            right = span_pages * page;
    constexpr engine_config_t options{.map_policy = map_policy_t::hybrid};
    scratch_dir_t             dir("s3_exact_nodes");
    auto                      disk = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    test_journal_t            owner;
    CHECK(create_genesis(*disk, *owner.journal, {"main", 12, {}, {}}).status == publish_status_t::published);
    bytes_t expected(right + page);
    auto    publish = [&](bool initial) {
        auto writer = session_t::open_branch_write(*disk, *owner.journal, "main", options).value();
        CHECK(writer->set_eoa(expected.size()));
        auto write = [&](std::size_t offset, std::uint64_t seed) {
            const auto data = contents(seed);
            CHECK(writer->write(offset, data));
            std::ranges::copy(data, expected.begin() + offset);
        };
        if (initial)
            write(0, 0);
        write(right, initial ? 1 : 2);
        const auto r = writer->publish();
        CHECK(r.status == publish_status_t::published);
        writer.reset();
        return stage(dir, *disk, r.commit_id, expected);
    };
    auto a = publish(true);
    auto b = publish(false);
    CHECK(!std::ranges::equal(std::span(a.expected).last(page), std::span(b.expected).last(page)));
    b.objects.merge(a.objects); // Serve both exact commits from the same endpoint.

    using paths_t = std::vector<std::string>;
    auto nodes    = [&](const scenario_t &s) {
        const auto c = read_commit(*disk, format_hex64(s.commit)).value();
        CHECK(c.height == 2);
        const auto root = read_node(*disk, format_hex64(c.root_node_id)).value();
        CHECK(root.slots[0].kind == slot_kind_t::child && root.slots[1].kind == slot_kind_t::child);
        auto path = [](const auto &id) { return "/bucket/lineage/nodes/" + format_hex64(id); };
        return paths_t{path(c.root_node_id), path(root.slots[0].object_id), path(root.slots[1].object_id)};
    };
    const auto na = nodes(a), nb = nodes(b);
    CHECK(na[0] != nb[0] && na[1] == nb[1] && na[2] != nb[2]);

    enum phase_t { off_a, cold_a, warm_a, mixed_b, warm_b, off_b, phases };
    struct traffic_t {
        paths_t     node_heads, node_gets;
        std::size_t node_bytes = 0, heads = 0, gets = 0, bytes = 0;
    };
    std::array<traffic_t, phases> trace;
    std::atomic<phase_t>          phase{phases};
    s3_loopback_t                 server;
    auto                          store = open_dense_store(
        server, b.objects, [&](const auto &method, const auto &path, std::size_t, const std::string &body) {
            auto      &t    = trace.at(phase.load());
            const bool head = method == "HEAD";
            ++(head ? t.heads : t.gets);
            t.bytes += body.size();
            if (path.contains("/nodes/")) {
                (head ? t.node_heads : t.node_gets).push_back(path);
                t.node_bytes += body.size();
            }
        });
    constexpr std::size_t capacity = 5; // Both roots and all three distinct leaves.
    node_cache_t          cache(*store, capacity);
    auto                  read = [&](phase_t p, const scenario_t &s, node_cache_t *shared) {
        phase                 = p;
        auto cfg              = options;
        cfg.shared_node_cache = shared;
        auto reader           = session_t::open_commit(*store, s.commit, cfg).value();
        CHECK(reader->pinned_commit() == s.commit && reader->set_eoa(s.expected.size()));
        check_bytes(*reader, 0, std::span(s.expected).first(page));
        check_bytes(*reader, right, std::span(s.expected).last(page));
    }; // Destroy the session (including its private node and pack header caches) before the next open.
    read(off_a, a, nullptr);
    read(cold_a, a, &cache);
    read(warm_a, a, &cache);
    read(mixed_b, b, &cache);
    read(warm_b, b, &cache);
    read(off_b, b, nullptr);
    server.stop();
    if (server.failure)
        std::rethrow_exception(server.failure);

    auto check = [&](phase_t p, phase_t control, const paths_t &gets) {
        constexpr std::array labels{"A-off", "A-cold", "A-warm", "B-mixed", "B-warm", "B-off"};
        const auto          &t = trace[p], &base = trace[control];
        std::printf("nodes[%zu] %s HEAD/GET/body-bytes: nodes=%zu/%zu/%zu all=%zu/%zu/%zu\n", capacity,
                    labels[p], t.node_heads.size(), t.node_gets.size(), t.node_bytes, t.heads, t.gets,
                    t.bytes);
        CHECK(t.node_heads == (control == off_a ? na : nb));
        std::size_t expected_bytes = 0;
        // The original leaves each carry both pack CRCs. Only the new right leaf has one CRC.
        for (const auto &path : gets)
            expected_bytes += (path == na[0] || path == nb[0]) ? 160 : (path == nb[2] ? 88 : 92);
        CHECK(t.node_gets == gets && t.node_bytes == expected_bytes);
        CHECK(t.heads == base.heads && t.gets - gets.size() == base.gets - base.node_gets.size());
        CHECK(t.bytes - t.node_bytes == base.bytes - base.node_bytes);
    };
    check(off_a, off_a, na);
    check(cold_a, off_a, na);
    check(warm_a, off_a, {});
    check(mixed_b, off_b, {nb[0], nb[2]});
    check(warm_b, off_b, {});
    check(off_b, off_b, nb);
}

void
exercise(std::string_view test)
{
    if (test == "dense") {
        shared_nodes();
        matrix(dense(map_policy_t::fixed));
        const auto fixed  = dense(map_policy_t::fixed, true);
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
