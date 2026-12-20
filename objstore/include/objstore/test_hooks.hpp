#pragma once

#ifdef OBJSTORE_ENABLE_TEST_HOOKS

#include <cstdint>
#include <functional>
#include <vector>

namespace objstore::test_hooks {

enum class point_t { after_lineage_mkdir, after_data_probe, before_initial_link, after_cas_compare };
enum class fsync_target_t { meta, lineage_root, lineage_parent, packs, nodes, commits, refs, tokens };
enum class lock_event_t : std::uint8_t { acquire_ex, compare_ok, rename_done, release };

// Process-local state. Callbacks run synchronously on the calling thread and
// must not throw. after_cas_compare runs while both ref locks are held.
void                      reset();
void                      set_hook(point_t point, std::function<void()> callback); // Empty clears this point.
std::uint64_t             fsync_dir_count(fsync_target_t target);
std::uint64_t             initial_link_eexist();
void                      fail_next_fsync_dir(fsync_target_t target);
std::vector<lock_event_t> lock_events();

namespace detail {
void invoke(point_t point);
bool on_fsync_dir(fsync_target_t target); // Counts the call and consumes any injected failure.
void record_initial_link_eexist();
void record_lock_event(lock_event_t event) noexcept;
} // namespace detail

} // namespace objstore::test_hooks

#endif // OBJSTORE_ENABLE_TEST_HOOKS
