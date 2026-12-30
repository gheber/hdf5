#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>

#include "objstore/engine.hpp"
#include "objstore/store_io.hpp"

namespace objstore {

class staged_ledger_t;
struct node_bundle_t;

struct radix_root_t {
    sha256_t     root_node_id = {};
    std::uint8_t height       = 0;

    bool dense_root = false;

    bool operator==(const radix_root_t &) const noexcept = default;
};

// Keep the selected dictionary entry alive through lookahead and worker dispatch, even without a FIFO.
struct radix_slot_t : node_slot_t {
    std::shared_ptr<const leaf_pack_t> pack;
};

struct radix_edit_t {
    std::uint64_t      page;
    node_slot_t        slot;
    const leaf_pack_t *pack = nullptr; // Borrowed for the synchronous rebuild.
};

// Private cache entries belong to one immutable binding and geometry.
struct radix_binding_t {
    sha256_t      id;
    std::uint64_t size;
};

// Claims survive leaf eviction and are shared by reads and the final cold rebuild of one pin.
struct scoped_pack_claim_t {
    std::uint32_t                          pages;
    std::map<std::uint32_t, std::uint32_t> checksums;
};
using scoped_claims_t = std::map<sha256_t, scoped_pack_claim_t>;

struct scoped_rebuild_t {
    std::uint64_t                     pinned_pages, final_pages;
    scoped_claims_t                  &claims;
    std::span<const scoped_mapping_t> prefix{}; // Only when expanding a dense root into a v3 tree.
};

// One per session. The store outlives the index; roots are values, not mutable index state.
class radix_t {
  public:
    radix_t(object_store_t &store, page_geometry_t geometry, std::size_t node_cache_max,
            std::optional<radix_binding_t> binding = {}, bool collect = false)
        : store_(store), geometry_(geometry), capacity_(node_cache_max), binding_(binding),
          observations_(collect ? std::make_unique<observations_t>() : nullptr)
    {
    }

    // Return the terminal slot as stored (extent offsets name the first page).
    // Only a successful nullopt denotes a hole. No pack I/O.
    eresult_t<std::optional<radix_slot_t>> lookup(radix_root_t root, std::uint64_t page,
                                                  node_cache_t *shared = nullptr);

    // Scoped (version 3) trees: descend the conventional interior levels to the leaf
    // object for `page`. Interior nodes must hold only children below the pinned EOF. nullopt is a hole.
    eresult_t<std::optional<sha256_t>> scoped_leaf(radix_root_t root, std::uint64_t page,
                                                   std::uint64_t pinned_pages, unsigned &depth);
    eresult_t<scoped_leaf_t>    fetch_scoped(const sha256_t &id, std::uint64_t base, std::uint64_t pages,
                                             scoped_claims_t &claims, std::size_t &size, bool rebuilding);
    eresult_t<scoped_mapping_t> lookup_dense(const sha256_t &id, std::uint64_t page, std::uint64_t pages,
                                             scoped_claims_t &claims);
    void finish_scoped(std::uint64_t page, unsigned depth, const scoped_leaf_t &leaf) noexcept;

    // Retain inherited pages below mask_from, then install strictly increasing staged page slots.
    // Pass geometry.page_limit() for no trim. Neither the input root nor any ref is changed.
    eresult_t<radix_root_t> rebuild(radix_root_t root, std::uint64_t mask_from,
                                    std::span<const radix_edit_t> edits, staged_ledger_t *ledger = nullptr,
                                    map_policy_t            policy = map_policy_t::fixed,
                                    const scoped_rebuild_t *scoped = nullptr);

    const index_stats_t *index_stats(std::size_t   scoped_nodes = 0,
                                     std::uint64_t scoped_bytes = 0) const noexcept;

  private:
    struct observations_t {
        index_stats_t           stats;
        std::set<std::uint64_t> regions;
        void                    finish(std::uint64_t page, unsigned depth, const node_t *terminal,
                                       const scoped_leaf_t *scoped = nullptr, std::size_t dense_pages = 0) noexcept;
    };
    eresult_t<dense_root_t> fetch_dense(const sha256_t &id, std::uint64_t pages, scoped_claims_t &claims,
                                        std::size_t &size, bool rebuilding);
    eresult_t<radix_root_t> rebuild_dense(radix_root_t root, std::uint64_t mask_from,
                                          std::span<const radix_edit_t> edits, staged_ledger_t &ledger,
                                          const scoped_rebuild_t &bounds);
    dense_root_t            dense_;
    std::size_t             dense_bytes_ = 0;
    sha256_t                dense_id_    = {};
    bool                    valid_page(const node_slot_t &slot) const;
    eresult_t<void>         merge_packs(node_t &node, std::span<const radix_edit_t> leaf_edits);
    eresult_t<std::shared_ptr<const node_bundle_t>> load_bundle(radix_root_t root, bool rebuilding);
    eresult_t<radix_root_t>                         rebuild_bundle(radix_root_t root, std::uint64_t mask_from,
                                                                   std::span<const radix_edit_t> edits, staged_ledger_t &ledger);
    using node_ptr_t = std::shared_ptr<const node_object_t>;
    eresult_t<void>         validate(const node_t &node, std::uint8_t level) const;
    result_t<node_object_t> fetch(const sha256_t &id, std::uint8_t level, unsigned *depth);
    eresult_t<node_ptr_t>   load(const sha256_t &id, std::uint8_t level, node_cache_t *shared,
                                 unsigned *depth = nullptr);
    eresult_t<radix_root_t> copy_path(radix_root_t old, std::uint8_t height, std::uint64_t base,
                                      std::uint64_t mask_from, std::span<const radix_edit_t> edits,
                                      staged_ledger_t *ledger, map_policy_t policy, bool at_root,
                                      const scoped_rebuild_t *scoped, bool replacing = false,
                                      const node_slot_t                    *extent          = nullptr,
                                      std::optional<write_object_result_t> *pending_sibling = nullptr);

    object_store_t                      &store_;
    page_geometry_t                      geometry_;
    std::size_t                          capacity_;
    const std::optional<radix_binding_t> binding_;
    std::map<sha256_t, node_ptr_t>       cache_;
    std::deque<sha256_t>                 fifo_;
    std::unique_ptr<observations_t>      observations_;
    std::shared_ptr<const node_bundle_t> bundle_;
    sha256_t                             bundle_id_ = {};
};

} // namespace objstore
