#pragma once

#include <array>
#include <mutex>
#include <stdexcept>
#include <string_view>

#include "objperf_http.hpp"

namespace objperf {

// Start and destroy on the writer thread, with all workers joined at destruction.
class writer_http_t {
#ifdef OBJSTORE_WITH_S3
    static constexpr std::array names{"setup", "prepare", "publish", "verify"};
    using phases_t = std::array<objstore::http_totals_t, names.size()>;

    std::mutex              mutex_;
    phases_t                phases_{};
    objstore::vfd_metrics_t metrics_;
    std::uint64_t           active_{};
    m7_s3::http_sink_t      previous_{};
    bool                    started_{};

    static bool
    admit(m7_s3::http_method_t, void *user) noexcept
    {
        auto           &self = *static_cast<writer_http_t *>(user);
        std::lock_guard lock(self.mutex_);
        self.metrics_.transition(self.active_, self.active_ + 1);
        ++self.active_;
        return true;
    }

    static void
    record(const m7_s3::http_exchange_t &e, void *user) noexcept
    {
        auto           &self = *static_cast<writer_http_t *>(user);
        std::lock_guard lock(self.mutex_);
        self.metrics_.transition(self.active_, self.active_ - 1);
        --self.active_;
        self.metrics_.total.record(e);
        self.metrics_.phase->record(e);
    }
#endif

  public:
    writer_http_t()                                 = default;
    writer_http_t(const writer_http_t &)            = delete;
    writer_http_t &operator=(const writer_http_t &) = delete;

    void
    start() noexcept
    {
#ifdef OBJSTORE_WITH_S3
        if (started_)
            return;
        metrics_.phase = &phases_.front();
        m7_s3::http_sink_t sink{admit, record, this};
        sink.parallel_ranges  = true;
        sink.concurrent_heads = true;
        previous_             = m7_s3::set_http_sink(sink);
        started_              = true;
#endif
    }

    ~writer_http_t()
    {
#ifdef OBJSTORE_WITH_S3
        if (started_)
            m7_s3::set_http_sink(previous_);
#endif
    }

    void
    phase([[maybe_unused]] std::string_view name)
    {
#ifdef OBJSTORE_WITH_S3
        for (size_t i = 0; i < names.size(); ++i) {
            if (name == names[i]) {
                std::lock_guard lock(mutex_);
                // Split busy time at the boundary; exchanges count on completion.
                metrics_.transition(active_, active_);
                metrics_.phase       = &phases_[i];
                metrics_.phase->peak = std::max(metrics_.phase->peak, active_);
                return;
            }
        }
        throw std::invalid_argument("unknown writer HTTP phase");
#endif
    }

#ifdef OBJSTORE_LIVE_S3_SLOTS
    objstore::http_totals_t
    snapshot()
    {
        std::lock_guard lock(mutex_);
        if (!started_ || active_)
            throw std::runtime_error("incomplete HTTP accounting");
        return metrics_.total;
    }

    // The verifier starts after all writer exchanges complete. Durations add; peaks do not.
    void
    add_verification(const objstore::http_totals_t &v)
    {
        std::lock_guard lock(mutex_);
        if (active_ || metrics_.phase != &phases_.back() || phases_.back().requests() || !v.get || v.put ||
            v.retries || v.request_bytes)
            throw std::runtime_error("invalid verifier HTTP accounting");
        phases_.back() = v;
        auto &t        = metrics_.total;
        t.head += v.head;
        t.get += v.get;
        t.ranged += v.ranged;
        for (size_t i = 0; i < t.objects.size(); ++i)
            t.objects[i] += v.objects[i];
        t.response_bytes += v.response_bytes;
        t.acquire_ns += v.acquire_ns;
        t.stream_ns += v.stream_ns;
        t.ttfb_ns += v.ttfb_ns;
        t.ttfb_samples += v.ttfb_samples;
        t.peak = std::max(t.peak, v.peak);
        t.overlap_ns += v.overlap_ns;
        t.busy_ns += v.busy_ns;
    }
#endif

    void
    emit(json_t &j, counters_t c, [[maybe_unused]] const prices_t &prices)
    {
        c.cache_hits.reset();
        c.cache_misses.reset();
#ifdef OBJSTORE_WITH_S3
        if (started_) {
            objstore::http_totals_t total;
            phases_t                phases;
            {
                std::lock_guard lock(mutex_);
                metrics_.transition(active_, active_);
                total               = metrics_.total;
                phases              = phases_;
                metrics_.total      = {};
                phases_             = {};
                metrics_.phase      = &phases_.front();
                metrics_.total.peak = metrics_.phase->peak = active_;
            }
            c.requests      = total.requests();
            c.bytes_read    = total.response_bytes;
            c.bytes_written = total.request_bytes;
            c.retries       = total.retries;
            put_counters(j, c);
            j.begin_object("http");
            put_http_totals(j, total, prices, false);
            j.begin_object("phases");
            for (size_t i = 0; i < names.size(); ++i) {
                j.begin_object(names[i]);
                put_http_totals(j, phases[i], prices, false);
                j.end_object();
            }
            j.end_object().end_object();
            return;
        }
#endif
        put_counters(j, c);
        j.null("http");
    }
};

} // namespace objperf
