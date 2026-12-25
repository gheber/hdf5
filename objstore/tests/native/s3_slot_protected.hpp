#pragma once

namespace slot_protected {
using namespace objstore;
using namespace objstore_test;
using server_t = s3_ref_emulator_t;

// Exercise storage directly. The scoped transport must never be able to send these requests.
inline void
probe(server_t &server, const std::string &key, const std::string &method, const std::string &headers,
      int expected)
{
    server_t::socket_t socket{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    sockaddr_in        addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(server.port);
    CHECK(socket.fd >= 0 && ::connect(socket.fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    const std::string body    = method == "PUT" ? "replacement" : "";
    const auto        request = method + " /bucket/" + key + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + headers +
                         "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    std::string_view remaining(request);
    while (!remaining.empty()) {
        const auto n = ::send(socket.fd, remaining.data(), remaining.size(), MSG_NOSIGNAL);
        CHECK(n > 0);
        remaining.remove_prefix(n);
    }
    std::string response;
    for (;;) {
        char       buf[512];
        const auto n = ::recv(socket.fd, buf, sizeof(buf), 0);
        CHECK(n >= 0 && response.size() + n <= 4096);
        if (!n)
            break;
        response.append(buf, n);
    }
    CHECK(response.starts_with("HTTP/1.1 " + std::to_string(expected) + " "));
    std::lock_guard lock(server.mu);
    const auto     &r = server.log.back();
    CHECK(r.method == method && r.key == key && r.body == body && !r.applied && r.status == expected);
}

inline void
exercise(server_t &server, const m7_s3::live_write_config_t &run)
{
    using access_t      = m7_s3::slot_access_t;
    const auto identity = format_hex32(mint_id128().value());
    const auto valid    = server.slot_contract;
    auto       refuse   = [&](access_t access) {
        // Same-length mutations must fail on content, not just HTTP framing.
        for (const auto &bad : {std::string{}, std::string("unknown"),
                                std::string(valid).replace(valid.find("retained"), 8, "erasable"),
                                std::string(valid).replace(valid.find("no-lifecycle"), 12, "on-lifecycle"),
                                std::string(valid).replace(valid.find("us-east-1"), 9, "us-west-2")}) {
            size_t before;
            {
                std::lock_guard lock(server.mu);
                server.slot_contract = bad;
                before               = server.log.size();
            }
            CHECK(!s3_slot_store_t::loopback(run, access, identity));
            std::lock_guard lock(server.mu);
            CHECK(server.log.size() == before + 1 && server.log.back().method == "GET" &&
                          server.log.back().key == server.run_prefix + "_contract");
            server.slot_contract = valid;
        }
    };
    refuse(access_t::provision);
    const auto                     root = server.run_prefix;
    const auto                     hash = std::string(64, 'a');
    const std::vector<std::string> classes{"_reserved", "lineage/packs/", "lineage/nodes/",
                                           "lineage/commits/", "lineage/slots/main/"};
    for (const auto &kind : classes) {
        const auto suffix = kind == "_reserved" ? "" : kind.ends_with("main/") ? "1" : hash;
        probe(server, root + kind + suffix, "PUT", {}, 403);
    }
    {
        std::lock_guard lock(server.mu);
        CHECK(server.objects.empty());
    }
    const auto path = slot_restart::journal_dir();
    const auto base = slot_restart::provision(run, identity, path.c_str());
    CHECK(::rmdir(path.c_str()) == 0);
    std::map<std::string, server_t::entry_t> snapshot;
    {
        std::lock_guard lock(server.mu);
        snapshot = server.objects;
    }
    refuse(access_t::attach);
    for (const auto &kind : classes) {
        const auto it = snapshot.lower_bound(root + kind);
        CHECK(it != snapshot.end() && it->first.starts_with(root + kind));
        const auto &[key, original] = *it;
        probe(server, key, "PUT", {}, 403);
        probe(server, key, "PUT", "If-Match: " + original.token + "\r\n", 403);
        probe(server, key, "DELETE", {}, 403);
        probe(server, key, "PUT", "If-None-Match: *\r\n", 412);
    }
    os_store_t reopened;
    reopened.backend = s3_slot_store_t::loopback(run, access_t::attach, identity);
    CHECK(reopened.backend && reopened.backend->capabilities().writable_refs);
    CHECK(access_file(reopened, "main", false, false) == base);
    server.stop();
    CHECK(!server.signed_requests && server.violations == 4 * classes.size());
    CHECK(server.previous.empty() && server.objects.size() == snapshot.size());
    for (const auto &[key, original] : snapshot) {
        const auto &now = server.objects.at(key);
        CHECK(now.body == original.body && now.token == original.token);
    }
}
} // namespace slot_protected
