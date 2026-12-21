#pragma once

// Deterministic, replayable trace generator for the M2 differential tests. It uses only the flat
// oracle: no page, mask or radix logic. Every operation carries its concrete payload, so a trace
// can be saved and replayed without the seed (docs/storage-engine.md section 9).

#include <cstdint>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "flat_model.hpp"

namespace objstore_test {

inline constexpr std::uint64_t trace_limit = 1ULL << 20;

enum class op_kind_t : std::uint8_t { set_eoa, read, write, truncate, flush, publish, abort, reopen };

struct op_t {
    op_kind_t              kind = op_kind_t::flush;
    std::uint64_t          addr = 0; // set_eoa: the new EOA.
    std::uint64_t          len  = 0; // read: byte count. write: data.size().
    std::vector<std::byte> data;     // write payload.
};

struct trace_t {
    std::uint64_t          seed      = 0; // 0 for a hand-written trace.
    std::uint8_t           page_log2 = 12;
    std::uint64_t          max_bytes = 1ULL << 20; // Oracle bound on logical contents.
    std::vector<std::byte> initial;                // Published contents before the first operation.
    std::vector<op_t>      ops;
};

struct rng_t {
    std::uint64_t state;
    explicit rng_t(std::uint64_t seed) : state(seed)
    {
    }
    std::uint64_t
    next()
    {
        std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
        z               = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z               = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    std::uint64_t
    below(std::uint64_t n)
    {
        return next() % n;
    } // n > 0
};

// ---- text form -------------------------------------------------------------------------------

inline std::string
to_hex(std::span<const std::byte> b)
{
    static const char digits[] = "0123456789abcdef";
    std::string       s;
    s.reserve(b.size() * 2);
    for (const std::byte x : b) {
        s.push_back(digits[std::to_integer<unsigned>(x) >> 4]);
        s.push_back(digits[std::to_integer<unsigned>(x) & 15]);
    }
    return s;
}

inline std::vector<std::byte>
from_hex(std::string_view s)
{
    auto nib = [](char c) -> unsigned {
        if (c >= '0' && c <= '9')
            return static_cast<unsigned>(c - '0');
        if (c >= 'a' && c <= 'f')
            return static_cast<unsigned>(c - 'a' + 10);
        throw std::invalid_argument("bad hex digit");
    };
    if (s.size() % 2 != 0)
        throw std::invalid_argument("odd hex length");
    std::vector<std::byte> out(s.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<std::byte>((nib(s[2 * i]) << 4) | nib(s[2 * i + 1]));
    return out;
}

inline const char *
op_letter(op_kind_t k) noexcept
{
    switch (k) {
        case op_kind_t::set_eoa:
            return "E";
        case op_kind_t::read:
            return "R";
        case op_kind_t::write:
            return "W";
        case op_kind_t::truncate:
            return "T";
        case op_kind_t::flush:
            return "F";
        case op_kind_t::publish:
            return "P";
        case op_kind_t::abort:
            return "A";
        case op_kind_t::reopen:
            return "O";
    }
    return "?";
}

inline std::string
format_op(const op_t &op)
{
    std::string s = op_letter(op.kind);
    switch (op.kind) {
        case op_kind_t::set_eoa:
            s += " " + std::to_string(op.addr);
            break;
        case op_kind_t::read:
            s += " " + std::to_string(op.addr) + " " + std::to_string(op.len);
            break;
        case op_kind_t::write:
            s += " " + std::to_string(op.addr) + " " + (op.data.empty() ? "-" : to_hex(op.data));
            break;
        default:
            break;
    }
    return s;
}

// The first `count` operations (all by default) with the header that replays them.
inline std::string
serialize_trace(const trace_t &t, std::size_t count = static_cast<std::size_t>(-1))
{
    std::string s = "OBJSTORE-TRACE 1\nSEED " + std::to_string(t.seed) + "\nPAGE_LOG2 " +
                    std::to_string(t.page_log2) + "\nMAX " + std::to_string(t.max_bytes) + "\nINIT " +
                    (t.initial.empty() ? "-" : to_hex(t.initial)) + "\n";
    for (std::size_t i = 0; i < t.ops.size() && i < count; ++i)
        s += format_op(t.ops[i]) + "\n";
    return s;
}

inline trace_t
parse_trace(const std::string &text)
{
    trace_t                    t;
    std::istringstream         in(text);
    std::string                line;
    std::size_t                n        = 1;
    constexpr std::string_view fields[] = {"SEED", "PAGE_LOG2", "MAX", "INIT"};
    std::size_t                field    = 0;
    auto                       bad      = [&](const char *why) {
        throw std::invalid_argument("trace line " + std::to_string(n) + ": " + why);
    };
    if (!std::getline(in, line) || line != "OBJSTORE-TRACE 1")
        bad("missing header");
    while (std::getline(in, line)) {
        ++n;
        if (line.empty() || line[0] == '#')
            continue;
        std::istringstream ls(line);
        std::string        tag;
        ls >> tag;
        if (field < 4) {
            if (tag != fields[field++])
                bad("missing header field");
        }
        else if (tag.size() != 1)
            bad("expected operation");
        auto num = [&] {
            std::uint64_t v = 0;
            ls >> std::ws;
            if (ls.peek() == '-' || !(ls >> v))
                bad("expected a number");
            return v;
        };
        auto hex = [&] {
            std::string h;
            if (!(ls >> h) || h.size() > 2 * trace_limit)
                bad("expected hex");
            return h == "-" ? std::vector<std::byte>{} : from_hex(h);
        };
        op_t op;
        if (tag == "SEED")
            t.seed = num();
        else if (tag == "PAGE_LOG2") {
            const auto l = num();
            if (l < 5 || l > 16)
                bad("invalid page geometry");
            t.page_log2 = static_cast<std::uint8_t>(l);
        }
        else if (tag == "MAX") {
            t.max_bytes = num();
            if (t.max_bytes > trace_limit)
                bad("excessive byte bound");
        }
        else if (tag == "INIT") {
            t.initial = hex();
            if (t.initial.size() > t.max_bytes)
                bad("initial bytes exceed bound");
        }
        else if (tag == "E") {
            op.kind = op_kind_t::set_eoa;
            op.addr = num();
            t.ops.push_back(op);
        }
        else if (tag == "R") {
            op.kind = op_kind_t::read;
            op.addr = num();
            op.len  = num();
            if (op.len > trace_limit)
                bad("excessive read length");
            t.ops.push_back(op);
        }
        else if (tag == "W") {
            op.kind = op_kind_t::write;
            op.addr = num();
            op.data = hex();
            op.len  = op.data.size();
            t.ops.push_back(std::move(op));
        }
        else if (tag == "T" || tag == "F" || tag == "P" || tag == "A" || tag == "O") {
            op.kind = tag == "T"   ? op_kind_t::truncate
                      : tag == "F" ? op_kind_t::flush
                      : tag == "P" ? op_kind_t::publish
                      : tag == "A" ? op_kind_t::abort
                                   : op_kind_t::reopen;
            t.ops.push_back(op);
        }
        else
            bad("unknown tag");
        if (ls >> tag)
            bad("trailing argument");
    }
    if (field != 4)
        bad("incomplete header");
    return t;
}

// ---- generator -------------------------------------------------------------------------------

struct gen_config_t {
    static constexpr std::size_t min_ops          = 1024;
    static constexpr std::size_t checkpoint_every = 256;
    std::uint64_t                extent    = 40000; // Typical highest address; EOA may exceed it slightly.
    std::uint64_t                max_write = 6000;
    std::uint8_t                 page_log2 = 12; // Only biases addresses toward page edges.
};

inline void
apply_to_model(flat_model_t &m, const op_t &op)
{
    switch (op.kind) {
        case op_kind_t::set_eoa:
            m.set_eoa(op.addr);
            break;
        case op_kind_t::read: {
            std::vector<std::byte> b(op.len);
            m.read(op.addr, b);
            break;
        }
        case op_kind_t::write:
            m.write(op.addr, op.data);
            break;
        case op_kind_t::truncate:
            m.truncate();
            break;
        case op_kind_t::flush:
            m.flush();
            break;
        case op_kind_t::publish:
            m.publish();
            break;
        case op_kind_t::abort:
            m.abort();
            break;
        case op_kind_t::reopen:
            m.reopen();
            break;
    }
}

inline trace_t
generate_trace(std::uint64_t seed, const gen_config_t &c = {})
{
    trace_t t;
    if (c.page_log2 < 5 || c.page_log2 > 16 || c.extent < 64 || c.extent > trace_limit / 2 || !c.max_write ||
        c.max_write > c.extent)
        throw std::invalid_argument("invalid generator configuration");
    t.seed      = seed;
    t.page_log2 = c.page_log2;
    rng_t               rng(seed);
    flat_model_t        g(t.initial, t.max_bytes);
    const std::uint64_t S = 1ULL << c.page_log2;

    auto emit = [&](op_kind_t k, std::uint64_t a = 0, std::uint64_t n = 0, std::vector<std::byte> d = {}) {
        op_t op;
        op.kind = k;
        op.addr = a;
        op.len  = k == op_kind_t::write ? d.size() : n;
        op.data = std::move(d);
        apply_to_model(g, op);
        t.ops.push_back(std::move(op));
    };
    auto payload = [&](std::uint64_t n) {
        std::vector<std::byte> d(n);
        for (auto &b : d)
            b = static_cast<std::byte>(rng.next() & 0xFF);
        return d;
    };
    // An address in [0, limit], biased toward zero, page edges and the limit itself.
    auto pick = [&](std::uint64_t limit) -> std::uint64_t {
        switch (rng.below(4)) {
            case 1: {
                const auto edge = rng.below(c.extent / S + 2) * S;
                const auto k    = static_cast<std::int64_t>(edge + rng.below(7)) - 3;
                return static_cast<std::uint64_t>(
                    std::clamp<std::int64_t>(k, 0, static_cast<std::int64_t>(limit)));
            }
            case 2:
                return limit - rng.below(std::min<std::uint64_t>(limit, 64) + 1);
            default:
                return rng.below(limit + 1);
        }
    };
    auto reopen_and_set = [&] {
        emit(op_kind_t::reopen);
        emit(op_kind_t::set_eoa, g.size()); // EOA is set before any I/O on every open.
    };
    auto checkpoint = [&] {
        emit(op_kind_t::truncate);
        emit(op_kind_t::publish);
        emit(op_kind_t::reopen);
    };
    auto mismatch = [&] {
        const std::uint64_t sz = g.size();
        std::uint64_t       v  = (sz > 0 && rng.below(2) == 0) ? rng.below(sz) : sz + 1 + rng.below(2000);
        emit(op_kind_t::set_eoa, v);
        emit(op_kind_t::publish); // Refused.
        if (rng.below(2) == 0) {  // Inspection stays allowed.
            emit(op_kind_t::set_eoa, rng.below(c.extent));
            emit(op_kind_t::read, 0, std::min<std::uint64_t>(g.eoa(), 64));
        }
        emit(op_kind_t::write, 0, 0, payload(1)); // Mutation, retry: all refused.
        emit(op_kind_t::truncate);
        emit(op_kind_t::flush);
        emit(op_kind_t::publish);
        emit(op_kind_t::abort);
        reopen_and_set();
    };

    while (t.ops.size() < c.min_ops) {
        // Reserve the final three slots of each block for a complete checkpoint.
        const auto left = c.checkpoint_every - t.ops.size() % c.checkpoint_every;
        if (left == 3) {
            checkpoint();
            continue;
        }
        if (left == c.checkpoint_every) {
            emit(op_kind_t::set_eoa, g.size());
            continue;
        }
        if (left == 4) {
            emit(op_kind_t::flush);
            continue;
        }
        const std::uint64_t r = rng.below(100);
        if (r < 30) { // write
            const std::uint64_t len = rng.below(3) == 0 ? 1 + rng.below(64) : 1 + rng.below(c.max_write);
            const std::uint64_t a   = pick(c.extent - len);
            if (a + len > g.eoa())
                emit(op_kind_t::set_eoa, a + len + (rng.below(3) == 0 ? rng.below(300) : 0));
            emit(op_kind_t::write, a, 0, payload(len));
        }
        else if (r < 33) // zero-length write: may legitimately fail above EOA, never extends
            emit(op_kind_t::write, pick(c.extent), 0, {});
        else if (r < 55) { // read
            const std::uint64_t e = g.eoa(), a = pick(e);
            std::uint64_t       len = std::min(e - a, rng.below(3) == 0 ? rng.below(100) : rng.below(7000));
            if (rng.below(10) == 0)
                len = e - a + 1 + rng.below(5); // One or more bytes beyond EOA.
            emit(op_kind_t::read, a, len);
        }
        else if (r < 70) { // set_eoa
            std::uint64_t v = 0;
            switch (rng.below(4)) {
                case 0:
                    v = g.size();
                    break;
                case 1:
                    v = g.size() + rng.below(100);
                    break;
                case 2: {
                    const auto page = rng.below(c.extent / S + 1);
                    v               = page * S + rng.below(S);
                    break;
                }
                default:
                    v = rng.below(c.extent + 1);
                    break;
            }
            emit(op_kind_t::set_eoa, v);
        }
        else if (r < 78)
            emit(op_kind_t::truncate);
        else if (r < 86)
            emit(op_kind_t::flush);
        else if (r < 90) { // Arithmetic overflow: both fail before any effect.
            const std::uint64_t a = std::numeric_limits<std::uint64_t>::max() - rng.below(4);
            if (rng.below(2) == 0)
                emit(op_kind_t::read, a, 8 + rng.below(4));
            else
                emit(op_kind_t::write, a, 0, payload(8 + rng.below(4)));
        }
        else if (r < 94 && left >= 14) // At most 11 operations before the checkpoint.
            mismatch();
        else
            emit(op_kind_t::read, 0, std::min<std::uint64_t>(g.eoa(), 64));
    }
    return t;
}

} // namespace objstore_test
