#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace m7_s3 {
struct response_t {
    int                        status = 0;
    bool                       ok     = false;
    std::string                length, range, version;
    std::vector<unsigned char> body;
};

class transport_t {
  public:
    virtual ~transport_t()                                             = default;
    virtual response_t request(bool head, const std::string &key, const std::string &version,
                               const std::string &range, size_t limit) = 0;
};

std::unique_ptr<transport_t> connect(const std::string &bucket, const std::string &region,
                                     unsigned loopback_port);
} // namespace m7_s3
