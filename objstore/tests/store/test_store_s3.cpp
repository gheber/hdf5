#include <array>
#include <cstring>
#include <fstream>
#include <algorithm>
#include <cstdio>
#include <functional>
#include <map>
#include <vector>

#include "s3_loopback.hpp"
#include "objstore/s3_store.hpp"
#include "objstore/store_io.hpp"
#include "engine_fixture.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;

constexpr auto version = "v+/=%&?";
constexpr auto encoded = "/bucket/external/a%20b/file%23?versionId=v%2B%2F%3D%25%26%3F";

struct responder_t {
    std::map<std::string, std::string> objects;
    // The loopback runs one worker. Read this only after the server has stopped.
    mutable std::vector<std::string> gets;
    // When set, every pack GET after the first one is served from this body: the object changed in between.
    mutable std::string late;

    std::string
    operator()(const std::string &method, const std::string &path, const std::string &range) const
    {
        auto error = [](std::string status) {
            return "HTTP/1.1 " + status + "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        };
        if (path == "/bucket/external/forbidden?versionId=id")
            return error("403 Forbidden");
        if (path == "/bucket/external/missing?versionId=id")
            return error("404 Not Found");

        const bool fault = path.starts_with("/bucket/external/fault/") && path.ends_with("?versionId=id");
        CHECK(fault || path == encoded || objects.contains(path));
        std::string bytes = fault || path == encoded ? "abcdef" : objects.at(path);
        if (method == "GET" && !late.empty() && !gets.empty() && path.contains("/packs/"))
            bytes = late;
        std::string pin    = path == encoded ? version : "id";
        std::string status = "200 OK", headers;
        if ((fault || path == encoded) && method == "GET")
            CHECK(range == "bytes=2-4\r");
        if (method == "GET")
            gets.push_back(range.empty() ? "" : range.substr(0, range.find('\r')));
        if (!range.empty()) {
            CHECK(method == "GET");
            std::size_t first, last;
            char        end;
            CHECK(std::sscanf(range.c_str(), "bytes=%zu-%zu%c", &first, &last, &end) == 3 && end == '\r');
            CHECK(first <= last && last < bytes.size());
            if (path.contains("/oversized-")) {
                if (path.contains("/oversized-error?"))
                    status = "403 Forbidden";
                if (path.contains("/oversized-partial?")) {
                    status  = "206 Partial Content";
                    headers = "Content-Range: bytes 2-4/6\r\n";
                }
                return "HTTP/1.1 " + status + "\r\nx-amz-version-id: id\r\n" + headers +
                       "Content-Length: 67108864\r\n\r\nabcdef";
            }
            if (path.contains("/unavailable?"))
                return error("416 Range Not Satisfiable");
            if (!path.contains("/ignored?")) {
                status     = "206 Partial Content";
                auto total = bytes.size();
                bytes      = bytes.substr(first, last - first + 1);
                if (path.contains("/wrong-total?"))
                    ++total;
                if (path.contains("/short?"))
                    bytes.pop_back();
                if (path.contains("/version?"))
                    pin = "other";
                if (!path.contains("/no-range?"))
                    headers = "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) +
                              "/" + std::to_string(total) + "\r\n";
            }
        }
        return "HTTP/1.1 " + status + "\r\nConnection: close\r\nx-amz-version-id: " + pin + "\r\n" + headers +
               "Content-Length: " + std::to_string(bytes.size()) + "\r\n\r\n" +
               (method == "HEAD" ? "" : bytes);
    }
};

void
exercise(std::string_view test)
{
    responder_t   respond;
    s3_loopback_t server;
    sha256_t      commit{};
    if (test == "commit") {
        c1_fixture_t fixture;
        commit          = fixture.c1;
        const auto root = fixture.dir.lineage_root().parent_path();
        for (auto kind : {"lineage/commits", "lineage/nodes", "lineage/packs", "external"}) {
            for (const auto &entry : std::filesystem::directory_iterator(root / kind)) {
                std::ifstream file(entry.path(), std::ios::binary);
                CHECK(file);
                respond.objects["/bucket/" + entry.path().lexically_relative(root).string()] =
                    std::string(std::istreambuf_iterator<char>(file), {});
            }
        }
    }
    server.start(std::cref(respond));
    s3_store_config_t config;
    config.bucket        = "bucket";
    config.region        = "us-east-1";
    config.loopback_port = server.port;
    config.immutable_external_keys.insert("base");
    auto opened = s3_store_t::open(config);
    CHECK(opened);
    auto                    &store = **opened;
    std::array<std::byte, 3> out{};
    if (test == "commit") {
        auto reader = session_t::open_commit(store, commit, {.base_verify = base_verify_t::on});
        CHECK(reader);
        check_reader(**reader, commit, reference_snapshots().front());
    }
    else if (test == "version") {
        CHECK(store.get_external_range({"a b/file#", version}, 2, out));
        CHECK(std::memcmp(out.data(), "cde", out.size()) == 0);
    }
    else if (test == "ranges") {
        auto reject = [&](std::string name, errc_t code) {
            std::fprintf(stderr, "range fault: %s\n", name.c_str());
            out.fill(std::byte{0xa5});
            const auto before = out;
            auto       result = store.get_external_range({"fault/" + name, "id"}, 2, out);
            CHECK(!result && result.error().code == code && out == before);
            const commit_base_binding_t binding{"fault/" + name, "id", 6, {}};
            result = read_base_range(store, binding, 2, out, base_verify_t::off, nullptr);
            CHECK(!result && result.error().code == code && out == before);
        };
        reject("ignored", errc_t::corrupt);
        reject("oversized-ignored", errc_t::corrupt);
        reject("oversized-error", errc_t::io_error);
        reject("oversized-partial", errc_t::corrupt);
        reject("wrong-total", errc_t::corrupt);
        reject("no-range", errc_t::corrupt);
        reject("short", errc_t::short_object);
        reject("unavailable", errc_t::short_object);
        reject("version", errc_t::corrupt);
    }
    else if (test == "status") {
        // Tearing down one client must not wait for or invalidate the other.
        auto other = s3_store_t::open(config);
        CHECK(other);
        auto forbidden = (*other)->stat_external({"forbidden", "id"});
        CHECK(!forbidden && forbidden.error().code == errc_t::io_error);
        other->reset();
        auto missing = store.stat_external({"missing", "id"});
        CHECK(!missing && missing.error().code == errc_t::not_found);
    }
    else {
        CHECK(test == "readonly");
        CHECK(!store.capabilities().writable_refs);
        auto put = store.put_immutable(immutable_kind_t::pack, sha256_hex(out).value(), out);
        CHECK(!put && put.error().code == errc_t::unsupported);
        auto ref = store.get_ref("main");
        CHECK(!ref && ref.error().code == errc_t::unsupported);
        auto cas = store.put_ref("main", out, if_none_match_star_t{});
        CHECK(cas.outcome == cas_outcome_t::failed_pre_cas && cas.err == errc_t::unsupported);
        for (auto pin : {"", "null"}) {
            auto stat = store.stat_external({"mutable", pin});
            CHECK(!stat && stat.error().code == errc_t::unsupported);
        }
    }
    opened->reset();
    server.stop();
    if (server.failure)
        std::rethrow_exception(server.failure);
    const auto &requests = server.requests;
    if (test == "version") {
        CHECK(requests.size() == 2);
        CHECK(requests[0] == std::string("HEAD ") + encoded && requests[1] == std::string("GET ") + encoded);
    }
    else if (test == "commit") {
        CHECK(std::ranges::find(requests, "GET /bucket/lineage/commits/" + format_hex64(commit)) !=
              requests.end());
    }
    else if (test == "ranges") {
        CHECK(requests.size() == 36); // One HEAD and one GET per raw or bound read.
        CHECK(server.early_closes == 6);
    }
    else
        CHECK(requests.size() == (test == "status" ? 2u : 0u));
}

constexpr std::size_t crc_page  = 4096;
constexpr std::size_t crc_pages = 8;
constexpr auto        crc_table = k_pack_header_bytes + crc_pages * crc_page; // 32832
constexpr auto        crc_total = crc_table + 4 * crc_pages;

std::string
page_range(std::size_t first, std::size_t count)
{
    const auto begin = k_pack_header_bytes + first * crc_page;
    return "bytes=" + std::to_string(begin) + "-" + std::to_string(begin + count * crc_page - 1);
}

std::string
span_range(std::uint64_t begin, std::uint64_t size)
{
    return "bytes=" + std::to_string(begin) + "-" + std::to_string(begin + size - 1);
}

// One cold read through a direct S3 store that checks sizes on GET. mutate edits the served object.
struct crc_run_t {
    std::vector<std::byte>   original;
    std::string              id;
    std::vector<std::string> gets;
    std::vector<std::string> requests;
};

template <class body_t>
crc_run_t
crc_scenario(auto mutate, body_t body, std::function<void(std::vector<std::byte> &)> late_mutate = {})
{
    std::vector<std::byte> payload(crc_pages * crc_page);
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<std::byte>((i * 131 + i / 7 + 1) & 0xff);
    auto packed = encode_pack(12, payload);
    CHECK(packed && packed->size() == crc_total);
    crc_run_t run;
    run.original = *packed;
    auto served  = *packed;
    mutate(served);
    run.id = format_hex64(sha256(*packed).value());

    responder_t respond;
    respond.objects["/bucket/lineage/packs/" + run.id] =
        std::string(reinterpret_cast<const char *>(served.data()), served.size());
    if (late_mutate) {
        auto changed = *packed;
        late_mutate(changed);
        respond.late = std::string(reinterpret_cast<const char *>(changed.data()), changed.size());
    }
    s3_loopback_t server;
    server.start(std::cref(respond));
    s3_store_config_t config;
    config.bucket                 = "bucket";
    config.region                 = "us-east-1";
    config.loopback_port          = server.port;
    config.check_pack_size_on_get = true;
    auto opened                   = s3_store_t::open(config);
    CHECK(opened);
    body(**opened, run);
    opened->reset();
    server.stop();
    if (server.failure)
        std::rethrow_exception(server.failure);
    run.gets     = respond.gets;
    run.requests = server.requests;
    return run;
}

std::span<const std::byte>
crc_expected(const crc_run_t &run, std::size_t first, std::size_t count)
{
    return std::span(run.original).subspan(k_pack_header_bytes + first * crc_page, count * crc_page);
}

result_t<void>
crc_read(object_store_t &store, const crc_run_t &run, pack_header_cache_t &cache, std::size_t first,
         std::size_t count, std::vector<std::byte> &out)
{
    out.assign(count * crc_page, std::byte{0});
    return read_pack_pages(store, run.id, k_pack_header_bytes + first * crc_page, crc_page, count, out,
                           &cache);
}

pack_header_cache_t
crc_cache(bool reuse_crc = true)
{
    pack_header_cache_t cache;
    cache.reuse_page_stat = true;
    cache.reuse_crc       = reuse_crc;
    return cache;
}

void
check_all_gets(const crc_run_t &run, std::vector<std::string> expected)
{
    CHECK(run.gets == expected);
    // Every request is a GET: the size is confirmed by Content-Range, never by a HEAD.
    CHECK(run.requests.size() == expected.size());
    for (const auto &request : run.requests)
        CHECK(request.starts_with("GET "));
}

void
exercise_crc(std::string_view test)
{
    std::vector<std::byte> out;
    const auto             nop = [](auto &) {};
    if (test == "crc_merged") {
        // Payload that ends at the table: one GET carries payload and the whole needed table.
        auto run = crc_scenario(nop, [&](object_store_t &store, crc_run_t &r) {
            auto cache = crc_cache();
            CHECK(crc_read(store, r, cache, 4, 4, out));
            CHECK(std::ranges::equal(out, crc_expected(r, 4, 4)));
            CHECK(cache.find_crc(r.id).size() == 4 * crc_pages);
            // The cached table now serves a payload-only read.
            CHECK(crc_read(store, r, cache, 0, 2, out));
            CHECK(std::ranges::equal(out, crc_expected(r, 0, 2)));
            // The whole pack from a cold cache is also one range after the header.
            auto cold = crc_cache();
            CHECK(crc_read(store, r, cold, 0, crc_pages, out));
            CHECK(std::ranges::equal(out, crc_expected(r, 0, crc_pages)));
            // Without table reuse only the needed entries are read. They are adjacent only from page zero.
            auto exact = crc_cache(false);
            CHECK(crc_read(store, r, exact, 0, crc_pages, out));
            CHECK(std::ranges::equal(out, crc_expected(r, 0, crc_pages)));
            CHECK(exact.find_crc(r.id).empty());
        });
        check_all_gets(run,
                       {span_range(0, 64), span_range(k_pack_header_bytes + 4 * crc_page, 4 * crc_page + 32),
                        page_range(0, 2), span_range(0, 64),
                        span_range(k_pack_header_bytes, crc_pages * crc_page + 32), span_range(0, 64),
                        span_range(k_pack_header_bytes, crc_pages * crc_page + 32)});
    }
    else if (test == "crc_unmerged") {
        auto run = crc_scenario(nop, [&](object_store_t &store, crc_run_t &r) {
            // The payload stops short of the table: two ranges, and nothing bridges the gap.
            auto cache = crc_cache();
            CHECK(crc_read(store, r, cache, 1, 2, out));
            CHECK(std::ranges::equal(out, crc_expected(r, 1, 2)));
            // One whole page short of the table is still a gap.
            auto near = crc_cache();
            CHECK(crc_read(store, r, near, 5, 2, out));
            CHECK(std::ranges::equal(out, crc_expected(r, 5, 2)));
            // Without table reuse the payload ends at the table, but its entries start 24 bytes in.
            auto exact = crc_cache(false);
            CHECK(crc_read(store, r, exact, 6, 2, out));
            CHECK(std::ranges::equal(out, crc_expected(r, 6, 2)));
        });
        check_all_gets(run, {span_range(0, 64), page_range(1, 2), span_range(crc_table, 4 * crc_pages),
                             span_range(0, 64), page_range(5, 2), span_range(crc_table, 4 * crc_pages),
                             span_range(0, 64), page_range(6, 2), span_range(crc_table + 24, 8)});
    }
    else {
        CHECK(test == "crc_integrity");
        // A bad table entry in a merged read: reject, and do not admit the table.
        auto run = crc_scenario([](auto &bytes) { bytes[crc_table + 4 * 5] ^= std::byte{1}; },
                                [&](object_store_t &store, crc_run_t &r) {
                                    auto cache = crc_cache();
                                    auto bad   = crc_read(store, r, cache, 4, 4, out);
                                    CHECK(!bad && bad.error().code == errc_t::corrupt);
                                    CHECK(cache.find_crc(r.id).empty());
                                    // Pages whose entries are intact still read, and then admit the table.
                                    CHECK(crc_read(store, r, cache, 0, 2, out));
                                    CHECK(std::ranges::equal(out, crc_expected(r, 0, 2)));
                                    CHECK(cache.find_crc(r.id).size() == 4 * crc_pages);
                                    // A hit that fails the check evicts the table and the header.
                                    bad = crc_read(store, r, cache, 4, 4, out);
                                    CHECK(!bad && bad.error().code == errc_t::corrupt);
                                    CHECK(cache.find_crc(r.id).empty() && !cache.by_pack_id.contains(r.id));
                                });
        CHECK(run.gets.size() >= 4);

        // A bad payload byte in a merged read.
        crc_scenario([](auto &bytes) { bytes[k_pack_header_bytes + 6 * crc_page + 17] ^= std::byte{0x80}; },
                     [&](object_store_t &store, crc_run_t &r) {
                         auto cache = crc_cache();
                         auto bad   = crc_read(store, r, cache, 4, 4, out);
                         CHECK(!bad && bad.error().code == errc_t::corrupt);
                         CHECK(cache.find_crc(r.id).empty());
                     });
        // An object that is longer or shorter than its header claims never reaches the merged range.
        crc_scenario([](auto &bytes) { bytes.push_back(std::byte{0}); },
                     [&](object_store_t &store, crc_run_t &r) {
                         auto cache = crc_cache();
                         auto bad   = crc_read(store, r, cache, 4, 4, out);
                         CHECK(!bad && bad.error().code == errc_t::corrupt);
                         CHECK(cache.find_crc(r.id).empty() && !cache.by_pack_id.contains(r.id));
                     });
        crc_scenario([](auto &bytes) { bytes.pop_back(); },
                     [&](object_store_t &store, crc_run_t &r) {
                         auto cache = crc_cache();
                         auto bad   = crc_read(store, r, cache, 4, 4, out);
                         CHECK(!bad && bad.error().code == errc_t::short_object);
                         CHECK(cache.find_crc(r.id).empty() && !cache.by_pack_id.contains(r.id));
                     });
        // The object grows after the header was read. The merged GET's Content-Range total no longer matches.
        crc_scenario(
            nop,
            [&](object_store_t &store, crc_run_t &r) {
                auto cache = crc_cache();
                auto bad   = crc_read(store, r, cache, 4, 4, out);
                CHECK(!bad && bad.error().code == errc_t::corrupt);
                CHECK(cache.find_crc(r.id).empty());
            },
            [](auto &bytes) { bytes.push_back(std::byte{0}); });
    }
}

} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 2);
        if (std::string_view(argv[1]).starts_with("crc_"))
            exercise_crc(argv[1]);
        else
            exercise(argv[1]);
    });
}
