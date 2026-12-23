#pragma once

#include <chrono>
#include <span>

#include "s3_ref_emulator.hpp"

namespace objstore_bench {
// For serialized operations on a dedicated emulator. The log is committed before the reply.
struct s3_sample_t {
    using server_t = objstore_test::s3_ref_emulator_t;
    std::vector<server_t::observed_t> requests;
    std::size_t                       gets = 0, heads = 0, puts = 0, request_bytes = 0, response_bytes = 0;
    std::chrono::nanoseconds          elapsed{};
};

template <class Fn>
s3_sample_t
measure_s3(s3_sample_t::server_t &server, Fn operation)
{
    using clock = std::chrono::steady_clock;
    std::size_t first;
    {
        std::lock_guard lock(server.mu);
        first = server.log.size();
    }
    s3_sample_t sample;
    const auto  start = clock::now();
    operation();
    sample.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - start);
    {
        std::lock_guard lock(server.mu);
        sample.requests.assign(server.log.begin() + first, server.log.end());
    }
    for (const auto &r : sample.requests) {
        sample.gets += r.method == "GET";
        sample.heads += r.method == "HEAD";
        sample.puts += r.method == "PUT";
        sample.request_bytes += r.body_bytes;
        sample.response_bytes += r.response_body_bytes;
    }
    return sample;
}
} // namespace objstore_bench
