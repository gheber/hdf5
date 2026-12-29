#pragma once

#include <charconv>
#include "objperf_jsonl.hpp"
#include "../src/vfd_metrics.hpp"

namespace objperf {

struct prices_t {
    std::optional<double> read, put;

    bool
    parse(std::string_view arg)
    {
        auto take = [&](std::string_view prefix, std::optional<double> &rate) {
            if (!arg.starts_with(prefix) || rate)
                return false;
            double     value{};
            const auto end     = arg.data() + arg.size();
            auto [stop, error] = std::from_chars(arg.data() + prefix.size(), end, value);
            if (error != std::errc{} || stop != end || !std::isfinite(value) || value < 0 || value > 1e12)
                return false;
            rate = value;
            return true;
        };
        return take("--read-usd-per-1000=", read) || take("--put-usd-per-1000=", put);
    }
};

inline void
put_http_totals(json_t &j, const objstore::http_totals_t &t, const prices_t &prices,
                bool cache_available = true)
{
    j.u64("requests", t.requests())
        .u64("head", t.head)
        .u64("get", t.get)
        .u64("put", t.put)
        .u64("ranged_get", t.ranged)
        .u64("retries", t.retries)
        .begin_object("objects");
    constexpr std::array names{"pack", "node", "commit", "ref", "slot", "external", "other"};
    for (size_t i = 0; i < names.size(); ++i)
        j.u64(names[i], t.objects[i]);
    j.end_object()
        .u64("request_body_bytes", t.request_bytes)
        .u64("response_body_bytes", t.response_bytes)
        .u64("acquire_total_ns", t.acquire_ns)
        .u64("stream_total_ns", t.stream_ns)
        .u64("ttfb_samples", t.ttfb_samples);
    if (t.ttfb_samples)
        j.u64("ttfb_total_ns", t.ttfb_ns);
    else
        j.null("ttfb_total_ns");
    j.u64("peak_in_flight", t.peak).u64("busy_ns", t.busy_ns).u64("overlap_ns", t.overlap_ns);
    if (cache_available)
        j.u64("cache_hits", t.hits).u64("cache_misses", t.misses);
    else
        j.null("cache_hits").null("cache_misses");
    if ((prices.read || prices.put) && (prices.read || !(t.head + t.get)) && (prices.put || !t.put)) {
        const double usd =
            ((t.head + t.get) * prices.read.value_or(0) + t.put * prices.put.value_or(0)) / 1000;
        char digits[48];
        const auto [end, ec] = std::to_chars(digits, digits + sizeof digits, usd, std::chars_format::general);
        if (ec != std::errc{} || !std::isfinite(usd)) {
            j.null("estimated_request_usd");
            return;
        }
        // json_t::num fixes nine decimal places. Keep its key and separator handling,
        // but replace the single placeholder digit in this non-const writer.
        j.u64("estimated_request_usd", 0);
        auto &text = const_cast<std::string &>(j.text());
        text.replace(text.size() - 1, 1, digits, end - digits);
    }
    else
        j.null("estimated_request_usd");
}

inline void
put_metrics(json_t &j, counters_t c, const objstore::vfd_metrics_t &m, const prices_t &prices)
{
    if (m.cache_observed) {
        c.cache_hits   = m.total.hits;
        c.cache_misses = m.total.misses;
    }
    if (m.http_observed) {
        c.requests      = m.total.requests();
        c.bytes_read    = m.total.response_bytes;
        c.bytes_written = m.total.request_bytes;
        c.retries       = m.total.retries;
        j.begin_object("http");
        put_http_totals(j, m.total, prices);
        j.begin_object("phases");
        auto phase = [&](const char *name, const objstore::http_totals_t &t) {
            j.begin_object(name);
            put_http_totals(j, t, prices);
            j.end_object();
        };
        phase("open", m.open);
        phase("read", m.read);
        phase("close", m.close);
        j.end_object().end_object();
    }
    else
        j.null("http");
    put_counters(j, c);
}

} // namespace objperf
