#pragma once

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <vector>
#include "objstore/s3_store.hpp"

struct import_job_t {
    objstore::immutable_kind_t kind;
    std::string                id;
};
// Returns the staged bytes of one object after its SHA-256 check. It may run on several threads at once.
using load_t = std::function<std::vector<std::byte>(const import_job_t &)>;

// Sends every job in bulk concurrently, then tip alone, only after all of bulk succeeded.
void upload(const objstore::s3_store_config_t &config, const std::vector<import_job_t> &bulk,
            const import_job_t &tip, const load_t &load);
