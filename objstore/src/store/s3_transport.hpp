#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace m7_s3 {
struct response_t {
    int                        status = 0;
    bool                       ok     = false;
    std::string                length, range, version, etag;
    std::vector<unsigned char> body;
};

class transport_t {
  public:
    virtual ~transport_t()                                             = default;
    virtual response_t request(bool head, const std::string &key, const std::string &version,
                               const std::string &range, size_t limit) = 0;

    // Test-only conditional exchange. Ordinary AWS connections always refuse it.
    // Check ok before interpreting status: headers can precede a truncated reply.
    virtual response_t
    ref_request(const std::string &method, const std::string &key, const std::string &if_none_match,
                const std::string &if_match, const std::string &body, size_t limit)
    {
        (void)method, (void)key, (void)if_none_match, (void)if_match, (void)body, (void)limit;
        return {};
    }
};

// All keys on this test connection are relative to the fresh run directory.
struct live_write_config_t {
    // Caller supplies experiments/publish/<unique Unix nanoseconds>, at most five minutes old.
    std::string bucket, region, prefix;
    bool        allow_write   = false;
    unsigned    loopback_port = 0; // Anonymous IPv4 loopback only for the offline control.
};
bool valid_run(const live_write_config_t &config);
// Returns a scoped client only after an exclusive marker PUT. Never retry an ambiguous reservation.
std::unique_ptr<transport_t> connect_live_write(const live_write_config_t &config);
// Separate test scope: create-only slots, never the ETag probe. With allow_write=false
// only read access to an existing slot run is possible (fresh-process recovery).
std::unique_ptr<transport_t> connect_slots(const live_write_config_t &config);

std::unique_ptr<transport_t> connect(const std::string &bucket, const std::string &region,
                                     unsigned loopback_port);
} // namespace m7_s3
