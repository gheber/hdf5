#pragma once

// Test-only. A scripted object store layered over any object_store_t (in practice a
// persistent local_store_t). The authoritative state lives in the backend. Four append-only
// trace files live in a separate directory and outlive the client, which a test may abandon
// with _exit(). They record, independently and under one sequence counter:
//   requests.log   what the client sent (exact ref bytes and condition, immutable digests)
//   delivery.log   what reached the server (parked at a barrier, arrived, dropped)
//   mutation.log   what the server actually did (applied or unchanged)
//   client.log     what the client was told
// Ordinals count calls per instance, so a restarted client starts again at 1.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "objstore/format.hpp"
#include "objstore/hash.hpp"
#include "objstore/object_store.hpp"
#include "store_test_common.hpp"

namespace objstore_test {

enum class delivery_t { deliver, drop };
enum class reply_t { real, lost_reply, timeout, conflict_409, server_5xx };

// One rule per put_ref ordinal (1-based). A dropped request never reaches the backend and a
// real reply to a dropped request is reported as a timeout.
struct rule_t {
    unsigned    ordinal  = 0;
    delivery_t  delivery = delivery_t::deliver;
    reply_t     reply    = reply_t::real;
    std::string hold; // Nonempty: park before delivery until release(hold).
};

inline std::string
hex_of(std::span<const std::byte> bytes)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string           out;
    for (auto b : bytes) {
        out.push_back(digits[std::to_integer<unsigned>(b) >> 4]);
        out.push_back(digits[std::to_integer<unsigned>(b) & 15]);
    }
    return out.empty() ? "-" : out;
}

inline std::string
hex_of(std::string_view text)
{
    return hex_of(std::as_bytes(std::span(text.data(), text.size())));
}

inline std::vector<std::byte>
bytes_of_hex(std::string_view hex)
{
    std::vector<std::byte> out;
    if (hex == "-")
        return out;
    CHECK(hex.size() % 2 == 0);
    auto nibble = [](char c) {
        CHECK((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
        return c <= '9' ? c - '0' : c - 'a' + 10;
    };
    for (std::size_t i = 0; i < hex.size(); i += 2)
        out.push_back(static_cast<std::byte>(nibble(hex[i]) * 16 + nibble(hex[i + 1])));
    return out;
}

inline std::string
string_of_hex(std::string_view hex)
{
    auto b = bytes_of_hex(hex);
    if (b.empty())
        return {};
    return {reinterpret_cast<const char *>(b.data()), b.size()};
}

struct request_rec_t {
    std::uint64_t             seq     = 0;
    bool                      is_ref  = false;
    unsigned                  ordinal = 0;
    std::string               branch;   // Ref requests.
    std::vector<std::byte>    body;     // Ref requests: the exact bytes sent.
    objstore::ref_condition_t cond;     // Ref requests.
    std::string               kind, id; // Immutable requests.
    std::uint64_t             size = 0;
    std::string               sha256_hex;
};

struct delivery_rec_t {
    std::uint64_t seq     = 0;
    unsigned      ordinal = 0;
    std::string   what; // parked | arrived | dropped
};

struct mutation_rec_t {
    std::uint64_t seq     = 0;
    unsigned      ordinal = 0;
    bool          applied = false;
    std::string   cas;
    std::string   token;
};

struct observation_rec_t {
    std::uint64_t seq     = 0;
    unsigned      ordinal = 0;
    std::string   cas, err;
};

struct trace_t {
    std::vector<request_rec_t>     requests;
    std::vector<delivery_rec_t>    deliveries;
    std::vector<mutation_rec_t>    mutations;
    std::vector<observation_rec_t> observations;

    unsigned
    ref_requests() const
    {
        unsigned n = 0;
        for (const auto &r : requests)
            n += r.is_ref;
        return n;
    }

    const request_rec_t &
    ref_request(unsigned ordinal) const
    {
        for (const auto &r : requests)
            if (r.is_ref && r.ordinal == ordinal)
                return r;
        CHECK(!"no such ref request");
        std::abort();
    }

    const mutation_rec_t *
    mutation(unsigned ordinal) const
    {
        for (const auto &m : mutations)
            if (m.ordinal == ordinal)
                return &m;
        return nullptr;
    }

    const observation_rec_t &
    observation(unsigned ordinal) const
    {
        for (const auto &o : observations)
            if (o.ordinal == ordinal)
                return o;
        CHECK(!"no such observation");
        std::abort();
    }

    std::vector<std::string>
    delivery_events(unsigned ordinal) const
    {
        std::vector<std::string> out;
        for (const auto &d : deliveries)
            if (d.ordinal == ordinal)
                out.push_back(d.what);
        return out;
    }

    const delivery_rec_t &
    delivery(unsigned ordinal, std::string_view what) const
    {
        for (const auto &d : deliveries)
            if (d.ordinal == ordinal && d.what == what)
                return d;
        CHECK(!"no such delivery event");
        std::abort();
    }
};

inline std::vector<std::string>
read_lines(const std::filesystem::path &file)
{
    std::vector<std::string> lines;
    std::ifstream            in(file);
    CHECK(in.is_open() || !std::filesystem::exists(file));
    for (std::string line; std::getline(in, line);)
        lines.push_back(line);
    CHECK(!in.bad());
    return lines;
}

inline trace_t
load_trace(const std::filesystem::path &dir)
{
    trace_t t;
    for (const auto &line : read_lines(dir / "requests.log")) {
        std::istringstream in(line);
        request_rec_t      r;
        std::string        tag;
        in >> r.seq >> tag >> r.ordinal;
        if (tag == "ref") {
            std::string body, cond;
            in >> r.branch >> body >> cond;
            r.is_ref = true;
            r.body   = bytes_of_hex(body);
            if (cond == "*")
                r.cond = objstore::if_none_match_star_t{};
            else
                r.cond = objstore::if_match_t{string_of_hex(cond.substr(2))};
        }
        else {
            CHECK(tag == "imm");
            in >> r.kind >> r.id >> r.size >> r.sha256_hex;
        }
        CHECK(!in.fail());
        t.requests.push_back(std::move(r));
    }
    for (const auto &line : read_lines(dir / "delivery.log")) {
        std::istringstream in(line);
        delivery_rec_t     d;
        in >> d.seq >> d.ordinal >> d.what;
        CHECK(!in.fail());
        t.deliveries.push_back(std::move(d));
    }
    for (const auto &line : read_lines(dir / "mutation.log")) {
        std::istringstream in(line);
        mutation_rec_t     m;
        std::string        what, token;
        in >> m.seq >> m.ordinal >> what >> m.cas >> token;
        CHECK(!in.fail() && (what == "applied" || what == "unchanged"));
        m.applied = what == "applied";
        m.token   = string_of_hex(token);
        t.mutations.push_back(std::move(m));
    }
    for (const auto &line : read_lines(dir / "client.log")) {
        std::istringstream in(line);
        observation_rec_t  o;
        in >> o.seq >> o.ordinal >> o.cas >> o.err;
        CHECK(!in.fail());
        t.observations.push_back(std::move(o));
    }
    return t;
}

// Completed appends survive client _exit(). One trace writer instance per test directory.
class trace_files_t {
  public:
    explicit trace_files_t(std::filesystem::path dir) : dir_(std::move(dir))
    {
        std::filesystem::create_directories(dir_);
        for (const char *name : {"requests.log", "delivery.log", "mutation.log", "client.log"})
            for (const auto &line : read_lines(dir_ / name)) {
                std::istringstream in(line);
                std::uint64_t      seq = 0;
                in >> seq;
                seq_ = std::max(seq_, seq);
            }
    }

    // The sequence number is taken under the same lock as the append, so file order is
    // sequence order per file and the numbers are a total order across files.
    void
    append(const char *file, const std::string &rest)
    {
        std::lock_guard lock(mu_);
        const auto      line = std::to_string(++seq_) + " " + rest + "\n";
        const int       fd   = ::open((dir_ / file).c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        CHECK(fd >= 0);
        CHECK(::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()));
        CHECK(::close(fd) == 0);
    }

  private:
    std::filesystem::path dir_;
    std::mutex            mu_;
    std::uint64_t         seq_ = 0;
};

class scripted_store_t final : public objstore::object_store_t {
  public:
    scripted_store_t(objstore::object_store_t &backend, std::filesystem::path trace_dir,
                     std::vector<rule_t> script = {})
        : backend_(backend), trace_(std::move(trace_dir)), script_(std::move(script))
    {
    }

    // Fail the n-th put_immutable (1-based) before it reaches the backend.
    void
    fail_immutable(unsigned ordinal, objstore::errc_t code)
    {
        immutable_faults_[ordinal] = code;
    }

    // Block until a request is parked at the barrier. A missing request is a test failure,
    // not a hang.
    void
    wait_held(const std::string &name)
    {
        std::unique_lock lock(bmu_);
        CHECK(bcv_.wait_for(lock, std::chrono::seconds(15), [&] { return barriers_[name].parked; }));
    }

    void
    release(const std::string &name)
    {
        {
            std::lock_guard lock(bmu_);
            CHECK(barriers_.at(name).parked && !barriers_.at(name).released);
            barriers_.at(name).released = true;
        }
        bcv_.notify_all();
    }

    objstore::store_capabilities_t
    capabilities() const noexcept override
    {
        return backend_.capabilities();
    }

    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t kind, std::string_view id,
                  std::span<const std::byte> data) override
    {
        const unsigned ordinal = ++imm_calls_;
        auto           digest  = objstore::sha256(data);
        CHECK(digest.has_value());
        trace_.append("requests.log", "imm " + std::to_string(ordinal) + " " +
                                          std::string(objstore::kind_prefix(kind)) + " " + std::string(id) +
                                          " " + std::to_string(data.size()) + " " +
                                          objstore::format_hex64(*digest));
        if (auto it = immutable_faults_.find(ordinal); it != immutable_faults_.end())
            return std::unexpected(objstore::error_t{it->second, "scripted immutable fault"});
        std::lock_guard lock(backend_mu_);
        return backend_.put_immutable(kind, id, data);
    }

    objstore::put_ref_result_t
    put_ref(std::string_view branch, std::span<const std::byte> body,
            const objstore::ref_condition_t &cond) override
    {
        const unsigned ordinal   = ++ref_calls_;
        const rule_t   rule      = rule_for(ordinal);
        const auto     n         = std::to_string(ordinal);
        const auto     cond_text = std::holds_alternative<objstore::if_none_match_star_t>(cond)
                                       ? std::string("*")
                                       : "m:" + hex_of(std::get<objstore::if_match_t>(cond).expected_token);
        trace_.append("requests.log",
                      "ref " + n + " " + std::string(branch) + " " + hex_of(body) + " " + cond_text);

        if (!rule.hold.empty()) {
            trace_.append("delivery.log", n + " parked");
            std::unique_lock lock(bmu_);
            auto            &b = barriers_[rule.hold];
            b.parked           = true;
            bcv_.notify_all();
            CHECK(bcv_.wait_for(lock, std::chrono::seconds(15), [&] { return b.released; }));
        }

        objstore::put_ref_result_t real;
        bool                       reached = rule.delivery == delivery_t::deliver;
        if (!reached)
            trace_.append("delivery.log", n + " dropped");
        else {
            std::lock_guard lock(backend_mu_);
            trace_.append("delivery.log", n + " arrived");
            real = backend_.put_ref(branch, body, cond);
            // An ambiguous backend result cannot serve as ground truth.
            CHECK(real.outcome != objstore::cas_outcome_t::unknown);
            trace_.append("mutation.log",
                          n + (real.outcome == objstore::cas_outcome_t::ok ? " applied " : " unchanged ") +
                              std::string(objstore::to_string(real.outcome)) + " " +
                              hex_of(real.version_token));
        }

        objstore::put_ref_result_t seen = real;
        if (!reached || rule.reply != reply_t::real) {
            const char *why = "";
            switch (rule.reply) {
                case reply_t::real:
                case reply_t::timeout:
                    why = "timeout";
                    break;
                case reply_t::lost_reply:
                    why = "reply lost";
                    break;
                case reply_t::conflict_409:
                    why = "HTTP 409";
                    break;
                case reply_t::server_5xx:
                    why = "HTTP 5xx";
                    break;
            }
            seen = {objstore::cas_outcome_t::unknown, objstore::errc_t::uncertain, {}, why};
        }
        trace_.append("client.log", n + " " + std::string(objstore::to_string(seen.outcome)) + " " +
                                        std::string(objstore::to_string(seen.err)));
        return seen;
    }

    objstore::result_t<objstore::ref_object_t>
    get_ref(std::string_view branch) override
    {
        std::lock_guard lock(backend_mu_);
        return backend_.get_ref(branch);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_immutable(objstore::immutable_kind_t kind, std::string_view id) override
    {
        std::lock_guard lock(backend_mu_);
        return backend_.stat_immutable(kind, id);
    }
    objstore::result_t<std::vector<std::byte>>
    get_immutable(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t limit) override
    {
        std::lock_guard lock(backend_mu_);
        return backend_.get_immutable(kind, id, limit);
    }
    objstore::result_t<void>
    get_immutable_range(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        std::lock_guard lock(backend_mu_);
        return backend_.get_immutable_range(kind, id, offset, out);
    }
    objstore::result_t<objstore::object_meta_t>
    stat_external(const objstore::external_ref_t &ext) override
    {
        std::lock_guard lock(backend_mu_);
        return backend_.stat_external(ext);
    }
    objstore::result_t<void>
    get_external_range(const objstore::external_ref_t &ext, std::uint64_t offset,
                       std::span<std::byte> out) override
    {
        std::lock_guard lock(backend_mu_);
        return backend_.get_external_range(ext, offset, out);
    }

  private:
    struct barrier_t {
        bool parked = false, released = false;
    };

    rule_t
    rule_for(unsigned ordinal) const
    {
        for (const auto &r : script_)
            if (r.ordinal == ordinal)
                return r;
        return {};
    }

    objstore::object_store_t            &backend_;
    trace_files_t                        trace_;
    std::vector<rule_t>                  script_;
    std::map<unsigned, objstore::errc_t> immutable_faults_;
    std::atomic<unsigned>                ref_calls_{0}, imm_calls_{0};
    std::mutex              backend_mu_; // The local store is a single-process, not a threaded, backend.
    std::mutex              bmu_;
    std::condition_variable bcv_;
    std::map<std::string, barrier_t> barriers_;
};

} // namespace objstore_test
