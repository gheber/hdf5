#pragma once

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
#include <cstdint>

namespace objstore {
// Separate interface: no change to object_store_t. A pack request consumes
// the sequence of logical slots observed immediately before write_pack.
struct stage_observer_t {
    virtual ~stage_observer_t()                                                               = default;
    virtual void begin_pack() noexcept                                                        = 0;
    virtual void slice(std::uint64_t page, std::uint64_t offset, std::uint64_t size) noexcept = 0;
};
} // namespace objstore
#endif
