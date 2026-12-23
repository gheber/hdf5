#pragma once

// M7.9d: client-side CRT HTTP exchange collector spanning both the benchmark executable
// and libobjstore_vfd.so (via objstore::native_test::set_s3_http_sink).
#if defined(OBJSTORE_ENABLE_TEST_HOOKS) && defined(OBJSTORE_WITH_S3)
#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <ostream>
#include <vector>

#include "native_hooks.hpp"
#include "s3_transport.hpp"

namespace objstore_bench {

inline constexpr const char *k_http_csv_header =
    "s3_http_total_calls,s3_put_total_calls,s3_put_200_calls,s3_put_412_calls,s3_put_other_calls,"
    "s3_read_total_calls,s3_head_200_calls,s3_get_200_calls,s3_get_206_calls,s3_get_404_calls,"
    "s3_read_other_calls,request_body_bytes,response_2xx_bytes,response_4xx_bytes,acquire_total_ns,"
    "ttfb_median_ns,ttfb_p95_ns,http_stream_total_ns,elapsed_ns";

struct http_rollup_t {
    std::vector<m7_s3::http_exchange_t> exchanges;
    std::uint64_t                       s3_http_total_calls  = 0;
    std::uint64_t                       s3_put_total_calls   = 0;
    std::uint64_t                       s3_put_200_calls     = 0;
    std::uint64_t                       s3_put_412_calls     = 0;
    std::uint64_t                       s3_put_other_calls   = 0;
    std::uint64_t                       s3_read_total_calls  = 0;
    std::uint64_t                       s3_head_200_calls    = 0;
    std::uint64_t                       s3_get_200_calls     = 0;
    std::uint64_t                       s3_get_206_calls     = 0;
    std::uint64_t                       s3_get_404_calls     = 0;
    std::uint64_t                       s3_read_other_calls  = 0;
    std::uint64_t                       request_body_bytes   = 0;
    std::uint64_t                       response_2xx_bytes   = 0;
    std::uint64_t                       response_4xx_bytes   = 0;
    std::uint64_t                       acquire_total_ns     = 0;
    std::uint64_t                       ttfb_median_ns       = 0;
    std::uint64_t                       ttfb_p95_ns          = 0;
    std::uint64_t                       http_stream_total_ns = 0;
    std::uint64_t                       elapsed_ns           = 0;

    void
    write_csv(std::ostream &os) const
    {
        os << s3_http_total_calls << ',' << s3_put_total_calls << ',' << s3_put_200_calls << ','
           << s3_put_412_calls << ',' << s3_put_other_calls << ',' << s3_read_total_calls << ','
           << s3_head_200_calls << ',' << s3_get_200_calls << ',' << s3_get_206_calls << ','
           << s3_get_404_calls << ',' << s3_read_other_calls << ',' << request_body_bytes << ','
           << response_2xx_bytes << ',' << response_4xx_bytes << ',' << acquire_total_ns << ','
           << ttfb_median_ns << ',' << ttfb_p95_ns << ',' << http_stream_total_ns << ',' << elapsed_ns;
    }
};

inline std::uint64_t
nearest_rank_percentile(std::vector<std::uint64_t> values, double pct)
{
    if (values.empty())
        return 0;
    std::sort(values.begin(), values.end());
    if (pct <= 0.0)
        return values.front();
    const auto rank = static_cast<std::size_t>(std::ceil((pct / 100.0) * static_cast<double>(values.size())));
    const auto idx  = std::min(values.size() - 1, rank ? rank - 1 : 0);
    return values[idx];
}

inline http_rollup_t
summarize_http(std::vector<m7_s3::http_exchange_t> evs, std::uint64_t elapsed_ns)
{
    http_rollup_t              out;
    std::vector<std::uint64_t> ttfbs;
    ttfbs.reserve(evs.size());
    for (const auto &e : evs) {
        ++out.s3_http_total_calls;
        out.request_body_bytes += e.request_body_bytes;
        if (e.ok && e.status >= 200 && e.status < 300)
            out.response_2xx_bytes += e.response_body_bytes;
        else if (e.status >= 400 && e.status < 500)
            out.response_4xx_bytes += e.response_body_bytes;
        out.acquire_total_ns += e.acquire_ns;
        out.http_stream_total_ns += e.stream_ns;
        if (e.ttfb_ns > 0)
            ttfbs.push_back(e.ttfb_ns);

        if (e.method == m7_s3::http_method_t::put) {
            ++out.s3_put_total_calls;
            if (e.ok && e.status == 200)
                ++out.s3_put_200_calls;
            else if (e.ok && e.status == 412)
                ++out.s3_put_412_calls;
            else
                ++out.s3_put_other_calls;
        }
        else {
            ++out.s3_read_total_calls;
            if (e.method == m7_s3::http_method_t::head && e.ok && e.status == 200)
                ++out.s3_head_200_calls;
            else if (e.method == m7_s3::http_method_t::get && e.ok && !e.ranged && e.status == 200)
                ++out.s3_get_200_calls;
            else if (e.method == m7_s3::http_method_t::get && e.ok && e.ranged && e.status == 206)
                ++out.s3_get_206_calls;
            else if (e.method == m7_s3::http_method_t::get && e.ok && !e.ranged && e.status == 404)
                ++out.s3_get_404_calls;
            else
                ++out.s3_read_other_calls;
        }
    }
    if (!ttfbs.empty()) {
        std::sort(ttfbs.begin(), ttfbs.end());
        const auto n = ttfbs.size();
        out.ttfb_median_ns =
            (n % 2 == 1) ? ttfbs[n / 2] : (ttfbs[n / 2 - 1] + (ttfbs[n / 2] - ttfbs[n / 2 - 1]) / 2);
        out.ttfb_p95_ns = nearest_rank_percentile(ttfbs, 95.0);
    }
    out.elapsed_ns = elapsed_ns;
    out.exchanges  = std::move(evs);
    return out;
}

class http_collector_t {
  public:
    // max_calls is the hard pre-dispatch admission cap for the whole process lifetime.
    explicit http_collector_t(bool allow_put = false, std::size_t max_calls = 512)
        : allow_put_(allow_put), max_calls_(max_calls)
    {
        all_.reserve(max_calls_);
    }

    static bool
    admit(m7_s3::http_method_t method, void *user) noexcept
    {
        auto &self = *static_cast<http_collector_t *>(user);
        try {
            std::lock_guard lock(self.mu_);
            if (!self.failed_ && self.admitted_ < self.max_calls_ &&
                (method != m7_s3::http_method_t::put || self.allow_put_)) {
                ++self.admitted_;
                return true;
            }
            self.failed_ = true;
        }
        catch (...) {
            self.failed_ = true;
        }
        return false;
    }

    static void
    on_exchange(const m7_s3::http_exchange_t &ev, void *user) noexcept
    {
        auto *self = static_cast<http_collector_t *>(user);
        try {
            std::lock_guard<std::mutex> lock(self->mu_);
            if (self->all_.size() >= self->admitted_)
                self->failed_ = true;
            else
                self->all_.push_back(ev);
        }
        catch (...) {
            self->failed_ = true;
        }
    }

    void
    clear_phase()
    {
        std::lock_guard<std::mutex> lock(mu_);
        check();
        phase_start_ = all_.size();
    }

    std::vector<m7_s3::http_exchange_t>
    take_phase()
    {
        std::lock_guard lock(mu_);
        check();
        std::vector<m7_s3::http_exchange_t> out(all_.begin() + phase_start_, all_.end());
        phase_start_ = all_.size();
        return out;
    }

    std::vector<m7_s3::http_exchange_t>
    all_exchanges() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        check();
        return all_;
    }

    template <class Fn>
    http_rollup_t
    measure_phase(Fn &&fn)
    {
        clear_phase();
        const auto t0 = std::chrono::steady_clock::now();
        fn();
        const auto dt = std::chrono::steady_clock::now() - t0;
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(dt).count());
        return summarize_http(take_phase(), ns ? ns : 1);
    }

  private:
    void
    check() const
    {
        if (failed_ || all_.size() != admitted_)
            throw std::runtime_error("S3 HTTP request denied or telemetry incomplete");
    }

    mutable std::mutex                  mu_;
    const bool                          allow_put_;
    const std::size_t                   max_calls_;
    std::atomic<bool>                   failed_{false};
    std::size_t                         admitted_{}, phase_start_{};
    std::vector<m7_s3::http_exchange_t> all_;
};

struct http_telemetry_scope_t {
    explicit http_telemetry_scope_t(http_collector_t &collector) noexcept
    {
        const m7_s3::http_sink_t sink{http_collector_t::admit, http_collector_t::on_exchange, &collector};
        local_  = m7_s3::set_http_sink(sink);
        native_ = objstore::native_test::set_s3_http_sink(sink);
    }
    ~http_telemetry_scope_t() noexcept
    {
        objstore::native_test::set_s3_http_sink(native_);
        m7_s3::set_http_sink(local_);
    }
    http_telemetry_scope_t(const http_telemetry_scope_t &)            = delete;
    http_telemetry_scope_t &operator=(const http_telemetry_scope_t &) = delete;

  private:
    m7_s3::http_sink_t local_, native_;
};

} // namespace objstore_bench
#endif
