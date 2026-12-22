#pragma once
// Benchmark-only wrapper around any object_store_t. Not part of the library and not
// linked into production targets. It records every call (type, object, range, bytes,
// order, wall and thread CPU time), flags exact repeats of a range or object since the
// last reset(), and can sleep before each read-class call to emulate a remote store.
// It never alters arguments or results, so engine behaviour is unchanged.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "objstore/object_store.hpp"

namespace objstore_bench {

enum class op_t : std::uint8_t {
    put_immutable,
    stat_immutable,
    get_immutable,
    get_immutable_range,
    stat_external,
    get_external_range,
    get_ref,
    put_ref
};

inline const char *
op_name(op_t op)
{
    static const char *names[] = {
        "put_immutable", "stat_immutable",     "get_immutable", "get_immutable_range",
        "stat_external", "get_external_range", "get_ref",       "put_ref"};
    return names[static_cast<unsigned>(op)];
}

inline bool
is_read(op_t op)
{
    return op != op_t::put_immutable && op != op_t::put_ref;
}

inline std::int64_t
thread_cpu_ns()
{
    timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
        throw std::runtime_error("thread CPU clock unavailable");
    return std::int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

struct record_t {
    std::uint64_t seq  = 0;
    op_t          op   = op_t::get_ref;
    int           kind = -1; // objstore::immutable_kind_t, or -1 for refs and external keys.
    std::string   key;
    std::uint64_t offset = 0, length = 0, bytes = 0; // bytes: moved on success, zero for stat.
    bool          ok = false, repeated = false;
    std::int64_t  wall_ns = 0, cpu_ns = 0;
};

class trace_store_t final : public objstore::object_store_t {
  public:
    explicit trace_store_t(objstore::object_store_t &inner) : inner_(inner)
    {
    }

    void
    reset()
    {
        records_.clear();
        seen_.clear();
        std::fill(std::begin(calls), std::end(calls), 0);
        std::fill(std::begin(moved), std::end(moved), 0);
        delayed_calls = 0;
    }
    void
    set_delay(std::chrono::nanoseconds d)
    {
        delay_ = d;
    }
    const std::vector<record_t> &
    records() const
    {
        return records_;
    }
    // Independent running totals, kept apart from the record list so that the two can be
    // cross-checked by the caller.
    std::uint64_t calls[8]{}, moved[8]{};
    std::uint64_t delayed_calls = 0;

    objstore::store_capabilities_t
    capabilities() const noexcept override
    {
        return inner_.capabilities();
    }

    objstore::result_t<objstore::put_receipt_t>
    put_immutable(objstore::immutable_kind_t kind, std::string_view id,
                  std::span<const std::byte> data) override
    {
        auto t = begin(op_t::put_immutable, int(kind), id, 0, data.size());
        auto r = inner_.put_immutable(kind, id, data);
        end(t, r ? data.size() : 0, bool(r));
        return r;
    }
    objstore::result_t<objstore::object_meta_t>
    stat_immutable(objstore::immutable_kind_t kind, std::string_view id) override
    {
        auto t = begin(op_t::stat_immutable, int(kind), id, 0, 0);
        auto r = inner_.stat_immutable(kind, id);
        end(t, 0, bool(r));
        return r;
    }
    objstore::result_t<std::vector<std::byte>>
    get_immutable(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t max_size) override
    {
        auto t = begin(op_t::get_immutable, int(kind), id, 0, 0);
        auto r = inner_.get_immutable(kind, id, max_size);
        end(t, r ? r->size() : 0, bool(r));
        records_[t.index].length = r ? r->size() : 0;
        return r;
    }
    objstore::result_t<void>
    get_immutable_range(objstore::immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                        std::span<std::byte> out) override
    {
        auto t = begin(op_t::get_immutable_range, int(kind), id, offset, out.size());
        auto r = inner_.get_immutable_range(kind, id, offset, out);
        end(t, r ? out.size() : 0, bool(r));
        return r;
    }
    objstore::result_t<objstore::object_meta_t>
    stat_external(const objstore::external_ref_t &ext) override
    {
        auto t = begin(op_t::stat_external, -1, ext.key, 0, 0);
        auto r = inner_.stat_external(ext);
        end(t, 0, bool(r));
        return r;
    }
    objstore::result_t<void>
    get_external_range(const objstore::external_ref_t &ext, std::uint64_t offset,
                       std::span<std::byte> out) override
    {
        auto t = begin(op_t::get_external_range, -1, ext.key, offset, out.size());
        auto r = inner_.get_external_range(ext, offset, out);
        end(t, r ? out.size() : 0, bool(r));
        return r;
    }
    objstore::result_t<objstore::ref_object_t>
    get_ref(std::string_view branch) override
    {
        auto t = begin(op_t::get_ref, -1, branch, 0, 0);
        auto r = inner_.get_ref(branch);
        end(t, r ? r->body.size() : 0, bool(r));
        return r;
    }
    objstore::put_ref_result_t
    put_ref(std::string_view branch, std::span<const std::byte> body,
            const objstore::ref_condition_t &cond) override
    {
        auto t = begin(op_t::put_ref, -1, branch, 0, body.size());
        auto r = inner_.put_ref(branch, body, cond);
        end(t, r.outcome == objstore::cas_outcome_t::ok ? body.size() : 0,
            r.outcome == objstore::cas_outcome_t::ok);
        return r;
    }

  private:
    struct stamp_t {
        std::chrono::steady_clock::time_point wall;
        std::int64_t                          cpu;
        std::size_t                           index;
    };

    stamp_t
    begin(op_t op, int kind, std::string_view key, std::uint64_t offset, std::uint64_t length)
    {
        record_t r;
        r.seq    = records_.size();
        r.op     = op;
        r.kind   = kind;
        r.key    = std::string(key);
        r.offset = offset;
        r.length = length;
        auto sig = std::to_string(int(op)) + '|' + std::to_string(kind) + '|' + r.key + '|' +
                   std::to_string(offset) + '|' + std::to_string(length);
        r.repeated = !seen_.insert(std::move(sig)).second;
        records_.push_back(std::move(r));
        ++calls[int(op)];
        stamp_t t{std::chrono::steady_clock::now(), thread_cpu_ns(), records_.size() - 1};
        if (is_read(op) && delay_.count() > 0) {
            ++delayed_calls;
            std::this_thread::sleep_for(delay_);
        }
        return t;
    }

    void
    end(const stamp_t &t, std::uint64_t bytes, bool ok)
    {
        auto &r = records_[t.index];
        r.wall_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t.wall)
                .count();
        r.cpu_ns = thread_cpu_ns() - t.cpu;
        r.bytes  = bytes;
        r.ok     = ok;
        moved[int(r.op)] += bytes;
    }

    objstore::object_store_t       &inner_;
    std::chrono::nanoseconds        delay_{0};
    std::vector<record_t>           records_;
    std::unordered_set<std::string> seen_;
};

} // namespace objstore_bench
