#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>

#include "objstore/engine.hpp"

namespace objstore {

class staged_ledger_t;

struct radix_root_t {
    sha256_t     root_node_id = {};
    std::uint8_t height       = 0;

    bool operator==(const radix_root_t &) const noexcept = default;
};

struct radix_edit_t {
    std::uint64_t page;
    node_slot_t   slot;
};

// Private cache entries belong to one immutable binding and geometry.
struct radix_binding_t {
    sha256_t      id;
    std::uint64_t size;
};

// One per session. The store outlives the index; roots are values, not mutable index state.
class radix_t {
  public:
    radix_t(object_store_t &store, page_geometry_t geometry, std::size_t node_cache_max,
            std::optional<radix_binding_t> binding = {})
        : store_(store), geometry_(geometry), capacity_(node_cache_max), binding_(binding)
    {
    }

    // Return the terminal slot as stored (extent offsets name the first page).
    // Only a successful nullopt denotes a hole. No pack I/O.
    eresult_t<std::optional<node_slot_t>> lookup(radix_root_t root, std::uint64_t page,
                                                 node_cache_t *shared = nullptr);

    // Retain inherited pages below mask_from, then install strictly increasing staged page slots.
    // Pass geometry.page_limit() for no trim. Neither the input root nor any ref is changed.
    eresult_t<radix_root_t> rebuild(radix_root_t root, std::uint64_t mask_from,
                                    std::span<const radix_edit_t> edits, staged_ledger_t *ledger = nullptr,
                                    map_policy_t policy = map_policy_t::fixed);

  private:
    bool valid_page(const node_slot_t &slot) const;
    using node_ptr_t = std::shared_ptr<const node_object_t>;
    eresult_t<void>         validate(const node_t &node, std::uint8_t level) const;
    eresult_t<node_ptr_t>   load(const sha256_t &id, std::uint8_t level, node_cache_t *shared);
    eresult_t<radix_root_t> copy_path(radix_root_t old, std::uint8_t height, std::uint64_t base,
                                      std::uint64_t mask_from, std::span<const radix_edit_t> edits,
                                      staged_ledger_t *ledger, map_policy_t policy, bool at_root,
                                      bool replacing = false, const node_slot_t *extent = nullptr);

    object_store_t                      &store_;
    page_geometry_t                      geometry_;
    std::size_t                          capacity_;
    const std::optional<radix_binding_t> binding_;
    std::map<sha256_t, node_ptr_t>       cache_;
    std::deque<sha256_t>                 fifo_;
};

} // namespace objstore
