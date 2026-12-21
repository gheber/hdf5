#pragma once

// Target interface and replay runner. The runner executes one trace against the flat oracle and a
// target in lockstep. It is written for reuse: the file target below cross-checks the oracle now,
// and the engine session adapter of step 9 implements the same target_t.

#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include "flat_model.hpp"
#include "trace.hpp"

namespace objstore_test {

class target_t {
  public:
    virtual ~target_t() = default;

    virtual status_t set_eoa(std::uint64_t v)                              = 0;
    virtual status_t read(std::uint64_t a, std::span<std::byte> out)       = 0;
    virtual status_t write(std::uint64_t a, std::span<const std::byte> in) = 0;
    virtual status_t truncate()                                            = 0;
    virtual status_t flush()                                               = 0;
    virtual status_t publish()                                             = 0;
    virtual status_t abort()                                               = 0;
    // Drops any session, then opens the last published snapshot with EOA zero.
    virtual status_t reopen() = 0;
    // The whole last published snapshot, read independently of the open session (an export).
    virtual status_t      export_published(std::vector<std::byte> &out) = 0;
    virtual std::uint64_t eoa() const                                   = 0;
    virtual std::uint64_t eof() const                                   = 0;
};

struct run_result_t {
    bool                                ok        = true;
    std::size_t                         failed_op = 0; // Index into trace.ops when !ok.
    std::string                         message;
    std::size_t                         ops_run = 0;
    std::vector<std::vector<std::byte>> exports;   // Actual export at each reopen, in order.
    std::vector<std::vector<std::byte>> snapshots; // Independent model bytes per successful publish.
};

// Called for every successful read with the operation index.
using read_observer_t = std::function<void(std::size_t, std::uint64_t, std::span<const std::byte>)>;

namespace detail {

inline std::string
diff_report(const trace_t &t, std::size_t idx, const std::string &what, std::uint64_t model_len,
            std::uint64_t target_len, std::span<const std::byte> m, std::span<const std::byte> g)
{
    std::string s = "divergence at op " + std::to_string(idx) + " (" + format_op(t.ops[idx]) + "): " + what +
                    "\n  model length " + std::to_string(model_len) + ", target length " +
                    std::to_string(target_len);
    const std::size_t n = std::min(m.size(), g.size());
    std::size_t       i = 0;
    while (i < n && m[i] == g[i])
        ++i;
    if (i < n)
        s += "\n  first differing byte at index " + std::to_string(i) + ": model " +
             std::to_string(std::to_integer<unsigned>(m[i])) + ", target " +
             std::to_string(std::to_integer<unsigned>(g[i]));
    else if (m.size() != g.size())
        s += "\n  contents agree up to the shorter length " + std::to_string(n);
    s += "\n  replay prefix:\n" + serialize_trace(t, idx + 1);
    return s;
}

} // namespace detail

// Runs every operation. Stops at the first divergence. `sentinel` fills read buffers so that a
// failed read must leave them intact.
inline run_result_t
run_trace(const trace_t &t, target_t &target, const read_observer_t &observe = {})
{
    run_result_t    r;
    flat_model_t    m(t.initial, t.max_bytes);
    const std::byte sentinel{0xA5};

    auto fail = [&](std::size_t i, std::string msg) {
        r.ok        = false;
        r.failed_op = i;
        r.message   = std::move(msg);
    };

    if (target.eoa() != 0 || target.eof() != m.size()) {
        fail(0, "initial EOA/EOF differ: expected 0/" + std::to_string(m.size()) + " got " +
                    std::to_string(target.eoa()) + "/" + std::to_string(target.eof()) + "\n" +
                    serialize_trace(t, 0));
        return r;
    }
    for (std::size_t i = 0; i < t.ops.size(); ++i) {
        const op_t            &op = t.ops[i];
        status_t               sm = status_t::failed, sg = status_t::failed;
        std::vector<std::byte> bm, bg;
        if ((op.kind == op_kind_t::read && op.len > trace_limit) || op.data.size() > trace_limit)
            throw std::length_error("request exceeds trace limit");
        switch (op.kind) {
            case op_kind_t::set_eoa:
                sm = m.set_eoa(op.addr);
                sg = target.set_eoa(op.addr);
                break;
            case op_kind_t::read:
                bm.assign(op.len, sentinel);
                bg.assign(op.len, sentinel);
                sm = m.read(op.addr, bm);
                sg = target.read(op.addr, bg);
                break;
            case op_kind_t::write:
                sm = m.write(op.addr, op.data);
                if (sm != status_t::limit)
                    sg = target.write(op.addr, op.data);
                break;
            case op_kind_t::truncate:
                sm = m.truncate();
                if (sm != status_t::limit)
                    sg = target.truncate();
                break;
            case op_kind_t::flush:
                sm = m.flush();
                sg = target.flush();
                break;
            case op_kind_t::publish:
                sm = m.publish();
                sg = target.publish();
                break;
            case op_kind_t::abort:
                sm = m.abort();
                sg = target.abort();
                break;
            case op_kind_t::reopen:
                sm = m.reopen();
                sg = target.reopen();
                break;
        }
        r.ops_run = i + 1;
        if (sm != sg) {
            fail(i, detail::diff_report(t, i,
                                        std::string("status model=") + to_cstr(sm) + " target=" + to_cstr(sg),
                                        m.size(), target.eof(), {}, {}));
            return r;
        }
        if (op.kind == op_kind_t::read) {
            if (bm != bg) {
                fail(i, detail::diff_report(t, i, "read bytes", bm.size(), bg.size(), bm, bg));
                return r;
            }
            if (sm == status_t::ok && observe)
                observe(i, op.addr, bg);
        }
        if (op.kind == op_kind_t::reopen && sm == status_t::ok) {
            std::vector<std::byte> ex;
            if (target.export_published(ex) != status_t::ok) {
                fail(i, detail::diff_report(t, i, "export of the published snapshot failed", m.size(), 0, {},
                                            {}));
                return r;
            }
            if (ex != m.published()) {
                fail(i, detail::diff_report(t, i, "published snapshot differs from the last published vector",
                                            m.published().size(), ex.size(), m.published(), ex));
                return r;
            }
            r.exports.push_back(std::move(ex));
        }
        if (target.eoa() != m.eoa() || target.eof() != m.size()) {
            fail(i, detail::diff_report(t, i,
                                        "size mismatch: model EOA " + std::to_string(m.eoa()) +
                                            ", target EOA " + std::to_string(target.eoa()),
                                        m.size(), target.eof(), {}, {}));
            return r;
        }
    }
    r.snapshots = m.snapshots();
    return r;
}

} // namespace objstore_test
