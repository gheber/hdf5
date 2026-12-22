// M7.3: import a closed Onion pair whose canonical file and sidecar live only on a read-only S3
// source (M7.2 loopback), writing nodes and a commit to a separate local destination.
// See docs/m7-s3.md. The source is never copied locally; no AWS, signing or TLS is involved.
#include <array>
#include <expected>
#include <map>
#include <span>
#include <variant>

#include "objstore/onion.hpp"
#include "objstore/routing_store.hpp"
#include "objstore/s3_store.hpp"
#include "engine_fixture.hpp"
#include "onion_fixtures.hpp"
#include "s3_loopback.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
namespace fs  = std::filesystem;
using bytes_t = std::vector<std::byte>;
using files_t = std::map<std::string, std::string>; // Request path (with query) to object bytes.

constexpr auto canonical = "pair.h5";
constexpr auto sidecar_k = "pair.h5.onion";

enum class mutation_t { none, missing, truncate, corrupt, version };
const char *
name(mutation_t m)
{
    constexpr std::array names{"none", "missing", "truncate", "corrupt", "version"};
    return names[static_cast<int>(m)];
}

struct request_t {
    std::string method, path;
    long long   first = -1, last = -1; // Inclusive range; -1 when absent.
};

struct fault_t {
    std::string target; // Request path to damage; empty for none.
    mutation_t  kind       = mutation_t::none;
    std::size_t corrupt_at = 0;
};

// The remote holds only the two external objects, exactly as S3 would.
struct remote_t {
    const files_t         &objects;
    bool                   pinned;
    fault_t                fault;
    std::string            damaged;
    std::vector<request_t> log; // Read only after finish().
    s3_loopback_t          server;

    remote_t(const files_t &objs, bool pin, fault_t f) : objects(objs), pinned(pin), fault(std::move(f))
    {
        if (!fault.target.empty()) {
            damaged = objects.at(fault.target);
            if (fault.kind == mutation_t::truncate)
                damaged.pop_back();
            if (fault.kind == mutation_t::corrupt)
                damaged.at(fault.corrupt_at) ^= 1;
        }
        server.start([this](const auto &method, const auto &path, const auto &range) -> std::string {
            request_t   entry{method, path};
            std::size_t first = 0, last = 0;
            char        end = 0;
            CHECK(objects.contains(path)); // Nothing else (lineage, refs, listings) may be asked of S3.
            if (method == "GET") {
                CHECK(std::sscanf(range.c_str(), "bytes=%zu-%zu%c", &first, &last, &end) == 3 && end == '\r');
                entry.first = static_cast<long long>(first);
                entry.last  = static_cast<long long>(last);
            }
            log.push_back(entry);
            const bool target = path == fault.target;
            if (target && fault.kind == mutation_t::missing)
                return "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
            const auto      &bytes = target ? damaged : objects.at(path);
            std::string_view body(bytes);
            std::string      status = "200 OK", headers;
            if (method == "GET") {
                CHECK(first <= last && last < bytes.size());
                status  = "206 Partial Content";
                headers = "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" +
                          std::to_string(bytes.size()) + "\r\n";
                body = body.substr(first, last - first + 1);
            }
            if (pinned) {
                std::string pin = path.contains(".onion?") ? "sidecar-id" : "base-id";
                if (target && fault.kind == mutation_t::version)
                    pin = "other";
                headers += "x-amz-version-id: " + pin + "\r\n";
            }
            return "HTTP/1.1 " + status + "\r\nConnection: close\r\n" + headers +
                   "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" +
                   (method == "HEAD" ? "" : std::string(body));
        });
    }

    std::unique_ptr<s3_store_t>
    open() const
    {
        s3_store_config_t config;
        config.bucket        = "bucket";
        config.region        = "us-east-1";
        config.loopback_port = server.port;
        if (!pinned)
            config.immutable_external_keys = {canonical, sidecar_k};
        return s3_store_t::open(config).value();
    }

    void
    finish()
    {
        server.stop();
        if (server.failure)
            std::rethrow_exception(server.failure);
    }
};

struct traffic_t {
    unsigned      heads = 0, gets = 0;
    std::uint64_t get_bytes = 0;
};

traffic_t
count(const std::vector<request_t> &log, std::string_view path = {})
{
    traffic_t t;
    for (const auto &r : log) {
        if (!path.empty() && r.path != path)
            continue;
        CHECK(r.method == "HEAD" || r.method == "GET"); // Read-only: no PUT, POST, DELETE.
        (r.method == "HEAD" ? t.heads : t.gets)++;
        if (r.first >= 0)
            t.get_bytes += r.last - r.first + 1;
    }
    return t;
}

struct scenario_t {
    files_t                   objects;
    bytes_t                   expected; // Logical bytes from the fixture, not from the engine.
    onion_fixtures::fixture_t pair;
    bool                      pinned;
    std::string               base_path, side_path;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> metadata; // [begin, end) sidecar intervals.
};

std::uint64_t
le64(const std::string &s, std::size_t at)
{
    std::uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i)
        v |= static_cast<std::uint64_t>(static_cast<unsigned char>(s.at(at + i))) << (8 * i);
    return v;
}

scenario_t
make_scenario(bool pinned)
{
    scenario_t s{{}, {}, onion_fixtures::make_hdf5(onion_fixtures::layout_t::unaligned), pinned, {}, {}, {}};
    s.expected  = s.pair.expected;
    s.base_path = std::string("/bucket/external/") + canonical + (pinned ? "?versionId=base-id" : "");
    s.side_path = std::string("/bucket/external/") + sidecar_k + (pinned ? "?versionId=sidecar-id" : "");
    auto text   = [](const bytes_t &b) {
        return std::string(reinterpret_cast<const char *>(b.data()), b.size());
    };
    s.objects.emplace(s.base_path, text(s.pair.base));
    s.objects.emplace(s.side_path, text(s.pair.sidecar));
    // Independent walk of the wire layout: header, current history and each pointed-to record.
    const auto &sc = s.objects.at(s.side_path);
    const auto  h = le64(sc, 20), l = le64(sc, 28), n = le64(sc, h + 8);
    s.metadata.push_back({0, 40});
    s.metadata.push_back({h, h + l});
    for (std::uint64_t i = 0; i < n; ++i) {
        const auto a = le64(sc, h + 16 + 20 * i), r = le64(sc, h + 24 + 20 * i);
        s.metadata.push_back({a, a + r});
    }
    return s;
}

onion_import_spec_t
make_spec(const scenario_t &s, map_policy_t policy, base_verify_t verify)
{
    return {{sidecar_k, s.pinned ? "sidecar-id" : "", s.pair.sidecar.size(), sha256(s.pair.sidecar).value()},
            commit_base_binding_t{canonical, s.pinned ? "base-id" : "", s.pair.base.size(),
                                  sha256(s.pair.base).value()},
            1,
            "label",
            verify,
            policy};
}

struct local_t {
    scratch_dir_t                  dir{"s3_routed"};
    std::unique_ptr<local_store_t> store =
        local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    ~local_t() = default;
    // No local source copy may exist: the external root stays empty.
    void
    check_no_source_copy() const
    {
        CHECK(fs::is_empty(dir.external_root()));
    }
};

struct write_set_t {
    unsigned packs, nodes, commits, refs;
};

struct import_outcome_t {
    std::expected<sha256_t, onion_import_error_t> id;
    write_set_t                                   writes;
    std::vector<request_t>                        log;
};

import_outcome_t
run_import(const scenario_t &s, local_t &local, map_policy_t policy, base_verify_t verify, fault_t fault = {})
{
    remote_t         remote(s.objects, s.pinned, std::move(fault));
    auto             s3 = remote.open();
    routed_store_t   routed(*s3, *local.store);
    observed_store_t observed(routed);
    auto             id = import_onion(observed, make_spec(s, policy, verify));
    s3.reset();
    remote.finish();
    local.check_no_source_copy();
    return {std::move(id),
            {observed.packs, observed.nodes, observed.commits, observed.refs},
            std::move(remote.log)};
}

struct export_outcome_t {
    eresult_t<void>        result;
    bytes_t                image;
    write_set_t            writes;
    std::vector<request_t> log;
};

export_outcome_t
run_export(const scenario_t &s, local_t &local, const sha256_t &id, base_verify_t verify, fault_t fault = {})
{
    remote_t         remote(s.objects, s.pinned, std::move(fault));
    auto             s3 = remote.open();
    routed_store_t   routed(*s3, *local.store);
    observed_store_t observed(routed);
    bytes_t          image;
    auto             result =
        export_commit(observed, id, engine_config_t{.base_verify = verify}, [&](auto part) -> result_t<void> {
            image.insert(image.end(), part.begin(), part.end());
            return {};
        });
    s3.reset();
    remote.finish();
    local.check_no_source_copy();
    return {std::move(result),
            std::move(image),
            {observed.packs, observed.nodes, observed.commits, observed.refs},
            std::move(remote.log)};
}

void
check_read_only(const write_set_t &w)
{
    CHECK(w.packs == 0 && w.refs == 0);
}

bool
inside_metadata(const scenario_t &s, const request_t &r)
{
    for (const auto &[b, e] : s.metadata)
        if (static_cast<std::uint64_t>(r.first) >= b && static_cast<std::uint64_t>(r.last) < e)
            return true;
    return false;
}

template <class C>
const C *
cause_as(const onion_import_error_t &e)
{
    return std::get_if<C>(&e.cause);
}

// First sidecar offset outside every metadata interval, i.e. a payload byte.
std::size_t
payload_offset(const scenario_t &s)
{
    for (std::uint64_t at = 0; at < s.pair.sidecar.size(); ++at) {
        bool meta = false;
        for (const auto &[b, e] : s.metadata)
            meta = meta || (at >= b && at < e);
        if (!meta)
            return at;
    }
    CHECK(false);
    return 0;
}

// Number of GETs that cover the whole object: each one is a full verification scan.
unsigned
full_scans(const std::vector<request_t> &log, const std::string &path, std::size_t size)
{
    unsigned n = 0;
    for (const auto &r : log)
        if (r.method == "GET" && r.path == path && r.first == 0 && r.last + 1 == static_cast<long long>(size))
            ++n;
    return n;
}

void
report(const char *label, const scenario_t &s, map_policy_t policy, const std::vector<request_t> &log)
{
    const auto base = count(log, s.base_path), side = count(log, s.side_path);
    std::fprintf(stderr, "%s %s %s: sidecar HEAD %u GET %u (%llu B); base HEAD %u GET %u (%llu B)\n", label,
                 s.pinned ? "versions" : "immutable-keys", policy == map_policy_t::fixed ? "fixed" : "hybrid",
                 side.heads, side.gets, static_cast<unsigned long long>(side.get_bytes), base.heads,
                 base.gets, static_cast<unsigned long long>(base.get_bytes));
}

void
exercise(map_policy_t policy, bool pinned)
{
    const auto s = make_scenario(pinned);
    local_t    local;

    // 0. Merged capabilities: refs and token semantics from the destination, versions from the source.
    {
        remote_t       remote(s.objects, pinned, {});
        auto           s3 = remote.open();
        routed_store_t routed(*s3, *local.store);
        const auto caps = routed.capabilities(), dst = local.store->capabilities(), src = s3->capabilities();
        CHECK(caps.writable_refs == dst.writable_refs && caps.writable_refs);
        CHECK(caps.non_reusable_tokens == dst.non_reusable_tokens && caps.non_reusable_tokens);
        CHECK(caps.supports_external_versions == src.supports_external_versions &&
              caps.supports_external_versions && !dst.supports_external_versions);
        s3.reset();
        remote.finish();
    }

    // 1. Trusted import: metadata ranges of the sidecar only, never base payload, no packs or refs.
    auto imported = run_import(s, local, policy, base_verify_t::off);
    CHECK(imported.id);
    check_read_only(imported.writes);
    CHECK(imported.writes.nodes > 0 && imported.writes.commits == 1);
    const auto trusted = count(imported.log);
    CHECK(trusted.gets > 0 && count(imported.log, s.side_path).gets == trusted.gets); // No base GET.
    CHECK(count(imported.log, s.base_path).heads == 1 && count(imported.log, s.base_path).gets == 0);
    for (const auto &r : imported.log) {
        CHECK(r.path == s.base_path || r.path == s.side_path);
        if (r.method == "GET")
            CHECK(r.path == s.side_path && inside_metadata(s, r));
        else
            CHECK(r.method == "HEAD");
    }
    report("import trusted", s, policy, imported.log);
    const auto id = *imported.id;

    // 2. Export, trusted then verified, against the independent fixture bytes. Verification
    // scans are counted apart from the metadata-only import above.
    auto trusted_export = run_export(s, local, id, base_verify_t::off);
    CHECK(trusted_export.result && trusted_export.image == s.expected);
    CHECK(trusted_export.writes.packs + trusted_export.writes.nodes + trusted_export.writes.commits +
              trusted_export.writes.refs ==
          0);
    report("export trusted", s, policy, trusted_export.log);
    auto verified_export = run_export(s, local, id, base_verify_t::on);
    CHECK(verified_export.result && verified_export.image == s.expected);
    CHECK(count(verified_export.log, s.side_path).get_bytes >= s.pair.sidecar.size()); // Whole-object scan.
    report("export verified", s, policy, verified_export.log);

    // A verified import scans both objects in full before writing nodes.
    local_t verified_local;
    auto    verified_import = run_import(s, verified_local, policy, base_verify_t::on);
    CHECK(verified_import.id && verified_import.writes.packs == 0 && verified_import.writes.refs == 0);
    CHECK(count(verified_import.log, s.side_path).get_bytes >= s.pair.sidecar.size());
    report("import verified", s, policy, verified_import.log);
    // Base: one full scan either way. Sidecar: a retained version caches the verified digest, so
    // the scan happens once; without a version every metadata read repeats it.
    CHECK(full_scans(verified_import.log, s.base_path, s.pair.base.size()) == 1);
    const auto side_scans = full_scans(verified_import.log, s.side_path, s.pair.sidecar.size());
    CHECK(pinned ? side_scans == 1 : side_scans > 1);

    // 3. Import failures: no fallback, no writes, no local source copy.
    const std::array targets{s.side_path, s.base_path};
    for (const auto &target : targets) {
        const bool is_side = target == s.side_path;
        for (auto kind :
             {mutation_t::missing, mutation_t::truncate, mutation_t::corrupt, mutation_t::version}) {
            if (kind == mutation_t::version && !pinned)
                continue;
            // Header checksum byte: damaged metadata. Base payload changes are the trusted limit.
            if (kind == mutation_t::corrupt && !is_side)
                continue;
            std::fprintf(stderr, "import %s: %s\n", name(kind), target.c_str());
            auto bad = run_import(s, local, policy, base_verify_t::off, {target, kind, 36});
            CHECK(!bad.id);
            CHECK(bad.writes.packs + bad.writes.nodes + bad.writes.commits + bad.writes.refs == 0);
            for (const auto &r : bad.log)
                CHECK(r.path == s.base_path || r.path == s.side_path);
            const auto &err = bad.id.error();
            if (kind == mutation_t::missing) {
                CHECK(cause_as<objstore::error_t>(err) &&
                      cause_as<objstore::error_t>(err)->code == errc_t::not_found);
            }
            else if (kind == mutation_t::version) {
                CHECK(cause_as<objstore::error_t>(err) &&
                      cause_as<objstore::error_t>(err)->code == errc_t::corrupt);
            }
            else if (kind == mutation_t::truncate) {
                // Pinned size catches it before content: sidecar by read_base_range, base by the
                // pairing check.
                if (is_side)
                    CHECK(cause_as<objstore::error_t>(err) &&
                          cause_as<objstore::error_t>(err)->code == errc_t::short_object);
                else
                    CHECK(cause_as<onion_rejection_t>(err) &&
                          *cause_as<onion_rejection_t>(err) == onion_rejection_t::inconsistent);
            }
            else if (kind == mutation_t::corrupt) {
                CHECK(cause_as<onion_rejection_t>(err) &&
                      *cause_as<onion_rejection_t>(err) == onion_rejection_t::malformed);
            }
        }
    }
    // Verified import rejects a payload-only change in either object by digest: corrupt, no writes.
    const std::array<std::pair<const std::string *, std::size_t>, 2> payload_faults{
        {{&s.side_path, payload_offset(s)}, {&s.base_path, s.pair.base.size() / 2}}};
    for (const auto &[target, at] : payload_faults) {
        std::fprintf(stderr, "verified import corrupt payload: %s @%zu\n", target->c_str(), at);
        auto bad = run_import(s, local, policy, base_verify_t::on, {*target, mutation_t::corrupt, at});
        CHECK(!bad.id);
        CHECK(cause_as<objstore::error_t>(bad.id.error()) &&
              cause_as<objstore::error_t>(bad.id.error())->code == errc_t::corrupt);
        CHECK(bad.writes.packs + bad.writes.nodes + bad.writes.commits + bad.writes.refs == 0);
    }

    // 4. Export failures after a successful import: verified reads must fail without fallback and
    // without writing, leaving the destination commit untouched.
    for (const auto &target : targets) {
        for (auto kind :
             {mutation_t::missing, mutation_t::truncate, mutation_t::corrupt, mutation_t::version}) {
            if (kind == mutation_t::version && !pinned)
                continue;
            std::fprintf(stderr, "export %s: %s\n", name(kind), target.c_str());
            auto bad =
                run_export(s, local, id, base_verify_t::on, {target, kind, s.objects.at(target).size() / 2});
            const auto code = kind == mutation_t::missing    ? errc_t::not_found
                              : kind == mutation_t::truncate ? errc_t::short_object
                                                             : errc_t::corrupt;
            check_error(bad.result, code);
            CHECK(bad.image.empty());
            CHECK(bad.writes.packs + bad.writes.nodes + bad.writes.commits + bad.writes.refs == 0);
        }
    }
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 2);
        const std::string_view test = argv[1];
        CHECK(test == "fixed" || test == "hybrid");
        const auto policy = test == "fixed" ? map_policy_t::fixed : map_policy_t::hybrid;
        exercise(policy, false);
        exercise(policy, true);
    });
}
