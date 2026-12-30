#pragma once

// Test-only S3 conditional-write emulator on IPv4 loopback. It is EVIDENCE ABOUT THE CLIENT AND THE
// QUALIFICATION HARNESS ONLY: every guarantee it shows (atomic conditional create or replace,
// single-key read-after-write, token freshness) holds because a mutex and a counter say so here.
// None of it is evidence about a live S3 service, bucket policy or IAM. See
// docs/history/m7-writable-qualification.md.
//
// Default mode serves refs only. Immutable mode refuses refs and accepts create-only PUT, HEAD and GET.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "objstore/hash.hpp"
#include "store_test_common.hpp"

namespace objstore_test {

struct s3_ref_emulator_t {
    // unique: a fresh counter token per write, never reused. content: token is a digest of the body, like a
    // single-part S3 ETag, so rewriting earlier bytes returns an earlier token (the RFC test 10 hazard).
    enum class tokens_t { unique, content, recycle_third };
    // Deliberately broken servers. The qualifier must reject every one of them.
    enum class defect_t { none, ignore_if_match, ignore_if_none_match, stale_read };
    enum class fault_t {
        none,
        corrupt_after_apply,
        drop_reply_after_apply,
        drop_before_apply,
        delay_until_retry,
        status_409,
        status_503,
        truncated_412
    };

    struct entry_t {
        std::string body, token;
    };
    struct observed_t {
        std::string method, key, if_none_match, if_match;
        std::size_t body_bytes = 0;
        int         status     = 0; // 0: connection closed without a reply.
        bool        applied    = false;
        std::string body;
        std::size_t response_body_bytes = 0; // Framed payload, not advertised Content-Length.
    };

    struct socket_t {
        int fd;
        ~socket_t()
        {
            if (fd >= 0)
                ::close(fd);
        }
    };

    std::string run_prefix; // Optional M7.8 scope, including the trailing slash.
    enum class missing_t {
        normal,
        truncated,
        malformed,
        other,
        denied,
        aws,
        duplicate_code,
        duplicate_key,
        mismatched,
        wrong_prefix,
        wrong_key,
        bad_text,
        trailing,
        delete_marker,
        versioned,
        tagged
    };
    missing_t missing        = missing_t::normal;
    bool      slots          = false; // No mutable refs; only a scoped marker and create-only objects.
    bool      mixed          = false; // Serve refs and create-only immutables together.
    bool      immutable_only = false;
    tokens_t  tokens         = tokens_t::unique;
    defect_t  defect         = defect_t::none;

    // Guarded by `mu` while the server runs; read after stop().
    // Synthetic control plane, not a writable object. Empty means no protection evidence.
    std::string                    slot_contract;
    std::mutex                     mu;
    std::map<std::string, entry_t> objects, previous;
    std::vector<std::pair<std::string, std::string>>
                            history; // every (body, token) pair ever served or written
    std::vector<observed_t> log;
    unsigned                violations = 0, signed_requests = 0;
    std::uint64_t           counter = 0;

    socket_t                 listener{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    unsigned                 port = 0;
    std::vector<std::thread> workers;
    std::thread              acceptor;
    std::atomic<bool>        stopping{false};

    s3_ref_emulator_t()
    {
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size       = sizeof(addr);
        CHECK(listener.fd >= 0);
        CHECK(::bind(listener.fd, reinterpret_cast<sockaddr *>(&addr), size) == 0);
        CHECK(::getsockname(listener.fd, reinterpret_cast<sockaddr *>(&addr), &size) == 0);
        port = ntohs(addr.sin_port);
        CHECK(port != 0 && ::listen(listener.fd, 16) == 0);
    }

    void
    start()
    {
        acceptor = std::thread([this] {
            while (!stopping) {
                int fd = ::accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC);
                if (fd < 0 || stopping) {
                    if (fd >= 0)
                        ::close(fd);
                    break;
                }
                workers.emplace_back([this, fd] { serve(socket_t{fd}); });
            }
        });
    }

    void
    stop()
    {
        if (acceptor.joinable()) {
            {
                std::lock_guard g(stall_mu);
                stopping = true;
            }
            stall_cv.notify_all();
            ::shutdown(listener.fd, SHUT_RDWR);
            acceptor.join();
            for (auto &w : workers)
                w.join();
            workers.clear();
        }
    }
    ~s3_ref_emulator_t()
    {
        stop();
    }

    // Direct, server-side view for oracles. Call only while no request is in flight.
    entry_t
    peek(const std::string &branch)
    {
        std::lock_guard g(mu);
        auto            it = objects.find("lineage/refs/" + branch);
        return it == objects.end() ? entry_t{} : it->second;
    }

    void
    fault_next(fault_t fault, std::string key = {})
    {
        std::lock_guard g(mu);
        next_fault = fault;
        fault_key  = std::move(key);
    }

    // One-shot damage to the next 200 GET of key: short_body closes a byte early, bad_length sends a
    // non-numeric Content-Length, oversize_length advertises more than any class cap.
    enum class get_defect_t { none, short_body, bad_length, oversize_length };
    void
    defect_get(get_defect_t defect, std::string key)
    {
        std::lock_guard g(mu);
        get_defect     = defect;
        get_defect_key = std::move(key);
    }

    void
    fault_get_503(unsigned count, std::string key = {})
    {
        std::lock_guard g(mu);
        get_503_count = count;
        get_503_key   = std::move(key);
    }

    void
    arm_stall(std::chrono::milliseconds hold, std::string method = {}, std::string key = {},
              unsigned count = 1)
    {
        std::lock_guard g(mu);
        stall_hold   = hold;
        stall_method = std::move(method);
        stall_key    = std::move(key);
        stall_count  = hold.count() > 0 ? count : 0;
    }

    // Bounded rendezvous: hold the first `parties` PUTs to `key` after they are parsed and before any is
    // applied, then release them together. The mutex decides which one applies first. On timeout the
    // gate opens anyway and records it, so a missing party fails the test instead of hanging it.
    struct gate_t {
        std::mutex                mu;
        std::condition_variable   cv;
        std::string               key;
        std::chrono::milliseconds limit{0};
        unsigned parties = 0, arrived = 0, present = 0; // present: key already stored on arrival.
        bool     open = false, timed_out = false;
        // Node HEAD mode: match `key` as a prefix of requests with `method`. Every HEAD of a key in
        // `fail_keys` is answered 503, after the rendezvous releases when it was one of the parties.
        std::string              method = "PUT";
        bool                     prefix = false;
        std::set<std::string>    fail_keys; // Deterministic node keys to refuse.
        std::vector<std::string> seen;      // Key of each held party, in arrival order.
        std::set<std::string>    failed;    // Keys actually refused with 503.
    } gate;

    void
    arm_rendezvous(std::string key, unsigned parties, std::chrono::milliseconds limit)
    {
        std::lock_guard g(gate.mu);
        gate.key     = std::move(key);
        gate.parties = parties;
        gate.limit   = limit;
    }

    // Same rendezvous for HEADs of every key under `key_prefix` (sibling nodes). A HEAD of a key in
    // `fail_keys` is refused with 503.
    void
    arm_head_rendezvous(std::string key_prefix, unsigned parties, std::chrono::milliseconds limit,
                        std::set<std::string> fail_keys = {})
    {
        std::lock_guard g(gate.mu);
        gate.key       = std::move(key_prefix);
        gate.method    = "HEAD";
        gate.prefix    = true;
        gate.parties   = parties;
        gate.limit     = limit;
        gate.fail_keys = std::move(fail_keys);
        gate.arrived = gate.present = 0;
        gate.open = gate.timed_out = false;
        gate.seen.clear();
        gate.failed.clear();
    }

  private:
    std::string               fault_key, get_503_key, stall_method, stall_key, get_defect_key;
    get_defect_t              get_defect    = get_defect_t::none;
    fault_t                   next_fault    = fault_t::none;
    unsigned                  get_503_count = 0, stall_count = 0;
    std::chrono::milliseconds stall_hold{0};
    std::mutex                stall_mu;
    std::condition_variable   stall_cv;
    std::optional<observed_t> delayed;

    // True when this request must be answered 503 (a faulted HEAD role).
    bool
    hold_at_gate(const std::string &method, const std::string &key)
    {
        std::unique_lock lock(gate.mu);
        if (method != gate.method || !(gate.prefix ? key.starts_with(gate.key) : key == gate.key))
            return false;
        if (!gate.parties || gate.open) { // Not held (any more); a faulted key is still refused.
            if (!gate.fail_keys.contains(key))
                return false;
            gate.failed.insert(key);
            return true;
        }
        gate.seen.push_back(key);
        {
            std::lock_guard g(mu); // Order: gate.mu, then mu. Nothing takes them the other way round.
            if (objects.contains(key))
                ++gate.present;
        }
        if (++gate.arrived == gate.parties) {
            gate.open = true;
            gate.cv.notify_all();
        }
        else if (!gate.cv.wait_for(lock, gate.limit, [this] { return gate.open; })) {
            gate.timed_out = gate.open = true;
            gate.cv.notify_all();
        }
        if (gate.fail_keys.contains(key)) {
            gate.failed.insert(key);
            return true;
        }
        return false;
    }

    std::string
    fresh_token(const std::string &body)
    {
        if (tokens == tokens_t::content) {
            auto hex = objstore::sha256_hex(std::as_bytes(std::span(body.data(), body.size())));
            CHECK(hex.has_value());
            return "\"" + hex->substr(0, 32) + "\"";
        }
        ++counter;
        // Reuse the first token on write three without weakening the If-Match check.
        if (tokens == tokens_t::recycle_third && counter == 3)
            return "\"u1\"";
        return "\"u" + std::to_string(counter) + "\"";
    }

    static std::string
    reply(int code, const char *text, const std::string &etag, const std::string &body)
    {
        std::string out = "HTTP/1.1 " + std::to_string(code) + " " + text + "\r\nConnection: close\r\n";
        if (!etag.empty())
            out += "ETag: " + etag + "\r\n";
        return out + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    static void
    send_all(int fd, const std::string &data)
    {
        std::string_view rest(data);
        while (!rest.empty()) {
            auto n = ::send(fd, rest.data(), rest.size(), MSG_NOSIGNAL);
            if (n <= 0)
                return;
            rest.remove_prefix(n);
        }
    }

    void
    serve(socket_t client)
    {
        std::string request;
        while (!request.contains("\r\n\r\n")) {
            char buf[4096];
            auto n = ::recv(client.fd, buf, sizeof(buf), 0);
            if (n <= 0 || request.size() > 16384)
                return;
            request.append(buf, n);
        }
        const auto         split = request.find("\r\n\r\n") + 4;
        std::string        head = request.substr(0, split), body = request.substr(split);
        std::istringstream in(head);
        std::string        method, path, line, if_none_match, if_match, range;
        in >> method >> path;
        std::size_t length     = 0;
        unsigned    conditions = 0;
        bool        signed_req = false;
        std::getline(in, line);
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            auto colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            std::string name = line.substr(0, colon), value = line.substr(colon + 1);
            for (auto &c : name)
                c = std::tolower(static_cast<unsigned char>(c));
            value.erase(0, value.find_first_not_of(" \t"));
            if (name == "if-match" || name == "if-none-match")
                ++conditions;
            if (name == "content-length")
                length = std::stoul(value);
            else if (name == "range")
                range = value;
            else if (name == "if-none-match")
                if_none_match = value;
            else if (name == "if-match")
                if_match = value;
            else if (name == "authorization" || name.starts_with("x-amz-"))
                signed_req = true;
        }
        while (body.size() < length) {
            char buf[4096];
            auto n = ::recv(client.fd, buf, sizeof(buf), 0);
            if (n <= 0)
                return;
            body.append(buf, n);
        }

        const std::string prefix = "/bucket/";
        std::string       key    = path.starts_with(prefix) ? path.substr(prefix.size()) : std::string{};
        observed_t        obs{method, key, if_none_match, if_match, body.size(), 0, false, body};
        if (hold_at_gate(method, key)) {
            obs.status              = 503;
            auto refused            = reply(503, "Service Unavailable", {}, "SlowDown");
            obs.response_body_bytes = 8;
            if (method == "HEAD")
                refused.resize(refused.find("\r\n\r\n") + 4);
            {
                std::lock_guard g(mu);
                log.push_back(obs);
            }
            send_all(client.fd, refused);
            return;
        }
        std::string               out;
        bool                      drop = false;
        std::chrono::milliseconds hold{0};
        {
            std::lock_guard g(mu);
            if (signed_req)
                ++signed_requests;
            std::string_view relative(key);
            if (relative.starts_with(run_prefix))
                relative.remove_prefix(run_prefix.size());
            else
                relative = {};
            const bool marker    = !run_prefix.empty() && relative == "_reserved";
            const bool immutable = relative.starts_with("lineage/packs/") ||
                                   relative.starts_with("lineage/nodes/") ||
                                   relative.starts_with("lineage/commits/");
            const bool create   = method == "PUT" && conditions == 1 && if_none_match == "*";
            const bool contract = slots && !run_prefix.empty() && relative == "_contract" && method == "GET";
            const bool slot     = slots && !run_prefix.empty() && relative.starts_with("lineage/slots/");
            const bool allowed =
                (marker && (create || (slots && method == "GET"))) || (slot && (create || method == "GET")) ||
                ((immutable_only || mixed) && immutable && (method == "HEAD" || method == "GET" || create)) ||
                (!slots && !immutable_only && relative.starts_with("lineage/refs/") &&
                 (method == "GET" || method == "PUT"));
            const bool valid_req = (contract || allowed) && !signed_req;
            if (valid_req && stall_count && (stall_method.empty() || stall_method == method) &&
                (stall_key.empty() || stall_key == key)) {
                --stall_count;
                hold = stall_hold;
                drop = true;
            }
            else if (valid_req && method == "GET" && get_503_count &&
                     (get_503_key.empty() || get_503_key == key)) {
                --get_503_count;
                out        = reply(503, "Service Unavailable", {}, "SlowDown");
                obs.status = 503;
            }
            else if (contract && !signed_req) {
                obs.status = slot_contract.empty() ? 404 : 200;
                out        = reply(obs.status, slot_contract.empty() ? "Not Found" : "OK", {}, slot_contract);
            }
            else if (!allowed || signed_req) {
                ++violations;
                out        = reply(403, "Forbidden", {}, "denied");
                obs.status = 403;
            }
            else if (method == "GET" || method == "HEAD") {
                auto it = objects.find(key);
                if (it == objects.end() && slot && missing == missing_t::denied) {
                    out        = reply(403, "Forbidden", {}, "AccessDenied");
                    obs.status = 403;
                }
                else if (it == objects.end()) {
                    std::string error = "<Error><Code>NoSuchKey</Code></Error>";
                    if (missing == missing_t::other)
                        error = "<Error><Code>NoSuchBucket</Code></Error>";
                    else if (missing == missing_t::malformed)
                        error = "<Error><Code>NoSuchKey</Code><Broken></Error>";
                    else if (slot && missing != missing_t::normal && missing != missing_t::truncated) {
                        error = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Error><Code>NoSuchKey</Code>";
                        if (missing == missing_t::duplicate_code)
                            error += "<Code>NoSuchKey</Code>";
                        error += "<Message>The specified key does not exist.</Message><Key>";
                        if (missing == missing_t::wrong_prefix)
                            error += "other/";
                        error += key;
                        if (missing == missing_t::wrong_key)
                            error += "0";
                        if (missing == missing_t::bad_text)
                            error += "&broken";
                        error += missing == missing_t::mismatched ? "</Message>" : "</Key>";
                        if (missing == missing_t::duplicate_key)
                            error += "<Key>other</Key>";
                        error += "<RequestId>ABC123</RequestId><HostId>a+b/c==</HostId></Error>\r\n";
                        if (missing == missing_t::trailing)
                            error += "<Error><Code>AccessDenied</Code></Error>";
                    }
                    out = reply(404, "Not Found", {}, slot ? error : "NoSuchKey");
                    if (slot && missing == missing_t::delete_marker)
                        out.insert(out.find("Content-Length:"), "x-amz-delete-marker: true\r\n");
                    if (slot && missing == missing_t::versioned)
                        out.insert(out.find("Content-Length:"), "x-amz-version-id: v1\r\n");
                    if (slot && missing == missing_t::tagged)
                        out.insert(out.find("Content-Length:"), "ETag: \"v1\"\r\n");
                    if (slot && missing == missing_t::truncated)
                        out.pop_back();
                    obs.status = 404;
                }
                else if (immutable && !range.empty()) {
                    const auto &bytes = it->second.body;
                    std::size_t first, last;
                    char        extra;
                    if (std::sscanf(range.c_str(), "bytes=%zu-%zu%c", &first, &last, &extra) != 2 ||
                        first > last || last >= bytes.size()) {
                        ++violations;
                        obs.status = 416;
                        out        = reply(416, "Invalid Range", {}, {});
                    }
                    else {
                        obs.status = 206;
                        out        = reply(206, "Partial Content", it->second.token,
                                           bytes.substr(first, last - first + 1));
                        out.insert(out.find("Content-Length:"), "Content-Range: bytes " + range.substr(6) +
                                                                    "/" + std::to_string(bytes.size()) +
                                                                    "\r\n");
                    }
                }
                else {
                    auto served = it->second;
                    if (defect == defect_t::stale_read && previous.contains(key))
                        served = previous.at(key); // Read-after-write violation.
                    history.emplace_back(served.body, served.token);
                    out        = reply(200, "OK", served.token, served.body);
                    obs.status = 200;
                    if (method == "GET" && get_defect != get_defect_t::none && get_defect_key == key) {
                        const auto defect = std::exchange(get_defect, get_defect_t::none);
                        const auto field  = out.find("Content-Length: ") + 16;
                        const auto end    = out.find("\r\n", field);
                        if (defect == get_defect_t::short_body)
                            out.pop_back();
                        else
                            out.replace(field, end - field,
                                        defect == get_defect_t::bad_length ? "x" : "99999999");
                    }
                }
                if (method == "HEAD")
                    out.resize(out.find("\r\n\r\n") + 4);
            }
            else {
                auto fault = fault_key.empty() || fault_key == key ? std::exchange(next_fault, fault_t::none)
                                                                   : fault_t::none;
                if (fault == fault_t::delay_until_retry) {
                    // Disconnect, but retain the parsed PUT. Let the retry's GET see the old head.
                    delayed = obs;
                    return;
                }
                if (delayed && delayed->key == key) {
                    // Linearize the original immediately before the retry under the same lock.
                    auto retry = obs;
                    obs        = std::move(*delayed);
                    delayed.reset();
                    apply_put(obs, fault_t::drop_reply_after_apply, out, drop);
                    log.push_back(obs);
                    obs  = std::move(retry);
                    drop = false;
                }
                apply_put(obs, fault, out, drop);
            }
            if (!drop)
                obs.response_body_bytes = out.size() - (out.find("\r\n\r\n") + 4);
            log.push_back(obs);
        }
        if (hold.count() > 0) {
            std::unique_lock lock(stall_mu);
            stall_cv.wait_for(lock, hold, [this] { return stopping.load(); });
        }
        if (!drop)
            send_all(client.fd, out);
    }

    void
    apply_put(observed_t &obs, fault_t fault, std::string &out, bool &drop)
    {
        const auto &key = obs.key, &body = obs.body;
        const auto &if_match = obs.if_match, &if_none_match = obs.if_none_match;
        auto        it   = objects.find(key);
        bool        pass = true;
        int         code = 200;
        if (fault == fault_t::drop_before_apply) {
            drop = true;
        }
        else if (fault == fault_t::status_409) {
            out  = reply(409, "Conflict", {}, "ConditionalRequestConflict");
            code = 409;
        }
        else if (fault == fault_t::status_503) {
            out  = reply(503, "Service Unavailable", {}, "SlowDown");
            code = 503;
        }
        else {
            if (!if_none_match.empty()) {
                if (if_none_match != "*" || it != objects.end()) {
                    pass = defect == defect_t::ignore_if_none_match && if_none_match == "*";
                    code = 412;
                }
            }
            else if (!if_match.empty()) {
                if (it == objects.end()) {
                    pass = defect == defect_t::ignore_if_match;
                    code = 404;
                }
                else if (it->second.token != if_match) {
                    pass = defect == defect_t::ignore_if_match;
                    code = 412;
                }
            }
            else {
                pass = false; // Unconditional ref writes are never allowed.
                code = 428;
                ++violations;
            }
            if (pass) {
                if (it != objects.end())
                    previous[key] = it->second;
                entry_t next{body, fresh_token(body)};
                if (fault == fault_t::corrupt_after_apply && !next.body.empty())
                    next.body.front() ^= 1;
                objects[key] = next;
                history.emplace_back(next.body, next.token);
                obs.applied = true;
                code        = 200;
                if (fault == fault_t::drop_reply_after_apply)
                    drop = true;
                else
                    out = reply(200, "OK", next.token, {});
            }
            else if (code == 412) {
                out = reply(412, "Precondition Failed", {}, "PreconditionFailed");
                if (fault == fault_t::truncated_412)
                    out.pop_back(); // Close one byte short of Content-Length.
            }
            else if (code == 404)
                out = reply(404, "Not Found", {}, "NoSuchKey");
            else
                out = reply(428, "Precondition Required", {}, "denied");
        }
        obs.status = drop ? 0 : code;
    }
};

} // namespace objstore_test
