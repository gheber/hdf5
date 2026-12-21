#pragma once

#include <map>
#include <set>

#include "native_hooks.hpp"

namespace replay {
using namespace objstore;
namespace nt  = objstore::native_test;
using slots_t = std::map<uint64_t, node_slot_t>;

struct result_t {
    nt::bytes_t           image;
    slots_t               slots;
    std::set<uint64_t>    touched; // Charter T, not enlarged for engine fixups.
    std::vector<uint64_t> fixups;  // Page indices in callback order, including repeats.
};

nt::bytes_t exported(object_store_t &store, const sha256_t &id);
// Run after publication with the complete process trace and an independent parent image.
// The child may also be an attempted commit that lost its conditional ref update.
result_t check(const nt::trace_t &log, uint64_t serial, object_store_t &store, const sha256_t &parent_id,
               const nt::bytes_t &parent, const sha256_t &child_id);
} // namespace replay
