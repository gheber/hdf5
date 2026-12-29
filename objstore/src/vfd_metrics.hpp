#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

#include "store/s3_transport.hpp"

namespace objstore {

// Private, versioned plugin/host interface. No keys, URLs or request buffers cross it.
struct http_totals_t {
    std::uint64_t                head{}, get{}, put{}, ranged{}, retries{};
    std::array<std::uint64_t, 7> objects{};
    std::uint64_t request_bytes{}, response_bytes{}, acquire_ns{}, stream_ns{}, ttfb_ns{}, ttfb_samples{};
    std::uint64_t peak{}, overlap_ns{}, busy_ns{};
    std::uint64_t hits{}, misses{};

    std::uint64_t
    requests() const noexcept
    {
        return head + get + put;
    }

#ifdef OBJSTORE_WITH_S3
    void
    record(const m7_s3::http_exchange_t &e) noexcept
    {
        head += e.method == m7_s3::http_method_t::head;
        get += e.method == m7_s3::http_method_t::get;
        put += e.method == m7_s3::http_method_t::put;
        ranged += e.ranged;
        retries += e.retry;
        ++objects[static_cast<unsigned>(e.object)];
        request_bytes += e.request_body_bytes;
        response_bytes += e.response_body_bytes;
        acquire_ns += e.acquire_ns;
        stream_ns += e.stream_ns;
        ttfb_ns += e.ttfb_ns;
        ttfb_samples += e.ttfb_ns != 0;
    }
#endif
};

// The VFD serializes transitions under its stats mutex, never across I/O. The host
// switches phases only between synchronous HDF5 calls, after all workers join.
struct vfd_metrics_t {
    using clock = std::chrono::steady_clock;
    http_totals_t     total, open, read, close;
    http_totals_t    *phase = &open;
    bool              cache_observed{}, http_observed{};
    clock::time_point last{};

    vfd_metrics_t()                      = default;
    vfd_metrics_t(const vfd_metrics_t &) = delete;

    void
    transition(std::uint64_t before, std::uint64_t after) noexcept
    {
        const auto now = clock::now();
        for (auto *p : {&total, phase}) {
            p->peak = std::max(p->peak, after);
            if (before) {
                const auto dt = std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count();
                p->busy_ns += dt;
                if (before > 1)
                    p->overlap_ns += dt;
            }
        }
        last = now;
    }
};

} // namespace objstore
