#include "objstore/test_hooks.hpp"

#ifdef OBJSTORE_ENABLE_TEST_HOOKS

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>
#include <utility>

namespace objstore::test_hooks {
namespace {

struct sync_state_t {
    std::uint64_t count     = 0;
    bool          fail_next = false;
};

using callback_t = std::shared_ptr<const std::function<void()>>;

std::mutex                                                                       state_mu;
std::array<callback_t, static_cast<std::size_t>(point_t::after_cas_compare) + 1> callbacks;
std::array<sync_state_t, static_cast<std::size_t>(fsync_target_t::tokens) + 1>   syncs;
std::uint64_t                                                                    link_eexist = 0;
std::vector<lock_event_t>                                                        events;

} // namespace

void
reset()
{
    // Destroy callback captures outside the state mutex.
    decltype(callbacks) previous;
    std::lock_guard     guard(state_mu);
    previous.swap(callbacks);
    syncs       = {};
    link_eexist = 0;
    events.clear();
}

void
set_hook(point_t point, std::function<void()> callback)
{
    callback_t next;
    if (callback)
        next = std::make_shared<const std::function<void()>>(std::move(callback));
    std::lock_guard guard(state_mu);
    next.swap(callbacks.at(static_cast<std::size_t>(point)));
}

std::uint64_t
fsync_dir_count(fsync_target_t target)
{
    std::lock_guard guard(state_mu);
    return syncs.at(static_cast<std::size_t>(target)).count;
}

std::uint64_t
initial_link_eexist()
{
    std::lock_guard guard(state_mu);
    return link_eexist;
}

void
fail_next_fsync_dir(fsync_target_t target)
{
    std::lock_guard guard(state_mu);
    syncs.at(static_cast<std::size_t>(target)).fail_next = true;
}

std::vector<lock_event_t>
lock_events()
{
    std::lock_guard guard(state_mu);
    return events;
}

namespace detail {

void
invoke(point_t point)
{
    callback_t callback;
    {
        std::lock_guard guard(state_mu);
        callback = callbacks.at(static_cast<std::size_t>(point));
    }
    if (callback)
        (*callback)();
}

bool
on_fsync_dir(fsync_target_t target)
{
    std::lock_guard guard(state_mu);
    auto           &state = syncs.at(static_cast<std::size_t>(target));
    ++state.count;
    return std::exchange(state.fail_next, false);
}

void
record_initial_link_eexist()
{
    std::lock_guard guard(state_mu);
    ++link_eexist;
}

void
record_lock_event(lock_event_t event) noexcept
{
    try {
        std::lock_guard guard(state_mu);
        events.push_back(event);
    }
    catch (...) {
        // Instrumentation must not throw from the lock guard's destructor.
    }
}

} // namespace detail
} // namespace objstore::test_hooks

#endif // OBJSTORE_ENABLE_TEST_HOOKS
