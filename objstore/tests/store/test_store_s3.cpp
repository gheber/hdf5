#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "objstore/s3_store.hpp"
#include "engine_fixture.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;

constexpr auto version = "v+/=%&?";
constexpr auto encoded = "/bucket/external/a%20b/file%23?versionId=v%2B%2F%3D%25%26%3F";

struct socket_t {
    int fd;
    ~socket_t()
    {
        ::close(fd);
    }
};

struct server_t {
    socket_t                           listener{::socket(AF_INET, SOCK_STREAM, 0)};
    unsigned                           port;
    std::map<std::string, std::string> objects;
    std::vector<std::string>           requests;
    unsigned                           early_closes = 0;
    std::exception_ptr                 failure;
    std::jthread                       worker;

    server_t()
    {
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size       = sizeof(addr);
        CHECK(listener.fd >= 0);
        CHECK(::bind(listener.fd, reinterpret_cast<sockaddr *>(&addr), size) == 0);
        CHECK(::getsockname(listener.fd, reinterpret_cast<sockaddr *>(&addr), &size) == 0);
        port = ntohs(addr.sin_port);
        CHECK(port != 0 && ::listen(listener.fd, 8) == 0);
    }

    void
    start()
    {
        worker = std::jthread([this](std::stop_token stop) {
            try {
                while (!stop.stop_requested()) {
                    socket_t client{::accept(listener.fd, nullptr, nullptr)};
                    if (stop.stop_requested())
                        break;
                    CHECK(client.fd >= 0);
                    std::string request;
                    while (!request.contains("\r\n\r\n")) {
                        char buf[4096];
                        auto n = ::recv(client.fd, buf, sizeof(buf), 0);
                        CHECK(n > 0 && request.size() < 16384);
                        request.append(buf, n);
                    }
                    auto             reply = respond(request);
                    std::string_view remaining(reply);
                    while (!remaining.empty()) {
                        auto n = ::send(client.fd, remaining.data(), remaining.size(), MSG_NOSIGNAL);
                        CHECK(n > 0);
                        remaining.remove_prefix(n);
                    }
                    if (request.starts_with("GET /bucket/external/fault/oversized-")) {
                        // Withhold the rest. A buffering client waits for the whole body;
                        // a streaming client cancels without waiting for EOF.
                        timeval timeout{5, 0};
                        CHECK(::setsockopt(client.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ==
                              0);
                        char byte;
                        auto n = ::recv(client.fd, &byte, 1, 0);
                        CHECK(n == 0 || (n < 0 && errno == ECONNRESET));
                        ++early_closes;
                    }
                }
            }
            catch (...) {
                failure = std::current_exception();
                ::shutdown(listener.fd, SHUT_RDWR);
            }
        });
    }

    void
    stop()
    {
        if (worker.joinable()) {
            worker.request_stop();
            ::shutdown(listener.fd, SHUT_RDWR);
            worker.join();
        }
    }
    ~server_t()
    {
        stop();
    }

    std::string
    respond(const std::string &request)
    {
        std::istringstream input(request);
        std::string        method, path, line, range;
        CHECK(input >> method >> path);
        requests.push_back(method + " " + path);
        CHECK(method == "HEAD" || method == "GET");
        while (std::getline(input, line)) {
            for (auto &c : line)
                c = std::tolower(static_cast<unsigned char>(c));
            CHECK(!line.starts_with("authorization:") && !line.starts_with("x-amz-security-token:"));
            if (line.starts_with("range:"))
                range = line.substr(line.find_first_not_of(" \t", 6));
        }
        auto error = [](std::string status) {
            return "HTTP/1.1 " + status + "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        };
        if (path == "/bucket/external/forbidden?versionId=id")
            return error("403 Forbidden");
        if (path == "/bucket/external/missing?versionId=id")
            return error("404 Not Found");

        const bool fault = path.starts_with("/bucket/external/fault/") && path.ends_with("?versionId=id");
        CHECK(fault || path == encoded || objects.contains(path));
        std::string bytes  = fault || path == encoded ? "abcdef" : objects.at(path);
        std::string pin    = path == encoded ? version : "id";
        std::string status = "200 OK", headers;
        if ((fault || path == encoded) && method == "GET")
            CHECK(range == "bytes=2-4\r");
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
    server_t server;
    sha256_t commit{};
    if (test == "commit") {
        c1_fixture_t fixture;
        commit          = fixture.c1;
        const auto root = fixture.dir.lineage_root().parent_path();
        for (auto kind : {"lineage/commits", "lineage/nodes", "lineage/packs", "external"}) {
            for (const auto &entry : std::filesystem::directory_iterator(root / kind)) {
                std::ifstream file(entry.path(), std::ios::binary);
                CHECK(file);
                server.objects["/bucket/" + entry.path().lexically_relative(root).string()] =
                    std::string(std::istreambuf_iterator<char>(file), {});
            }
        }
    }
    server.start();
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
        CHECK(requests.size() == 18);
        CHECK(server.early_closes == 3);
    }
    else
        CHECK(requests.size() == (test == "status" ? 2u : 0u));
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
