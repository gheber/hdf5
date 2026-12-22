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

    // Test-only conditional ref exchange for the offline writable-backend qualification. The default
    // refuses (empty response, ok == false). Only a loopback transport built with test hooks overrides it.
    // Any HTTP status is reported as received; status 0 means no complete response (lost reply).
    virtual response_t ref_request(const std::string &method, const std::string &key,
                                   const std::string &if_none_match, const std::string &if_match,
                                   const std::string &body, size_t limit)
    {
        (void)method, (void)key, (void)if_none_match, (void)if_match, (void)body, (void)limit;
        return {};
    }
};

std::unique_ptr<transport_t> connect(const std::string &bucket, const std::string &region,
                                     unsigned loopback_port);
} // namespace m7_s3
