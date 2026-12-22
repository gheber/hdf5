#pragma once

#include <cerrno>
#include <chrono>
#include <ctime>
#include <ostream>
#include <stdexcept>

#if __has_include(<valgrind/callgrind.h>)
#include <valgrind/callgrind.h>
#endif

namespace native_profile {
using clock = std::chrono::steady_clock;
using ns    = std::chrono::nanoseconds;

inline ns
cpu()
{
    timespec t{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t) != 0)
        throw std::runtime_error("process CPU clock failed");
    return std::chrono::seconds(t.tv_sec) + ns(t.tv_nsec);
}

struct sync_t {
    unsigned calls{};
    ns       wall{};
};

// Single-threaded fixture. Snapshot deltas exclude setup, validation and teardown.
inline thread_local sync_t syncs;

inline void
header(std::ostream &out)
{
    out << ",cpu_ns,publish_ns,publish_cpu_ns,rest_ns,rest_cpu_ns,fsync_count,fsync_ns,"
           "publish_fsync_count,publish_fsync_ns";
}

struct timer_t {
    ns                initial{}, boundary{}, total{}, publication_cpu{}, publication_wall{}, wall{};
    sync_t            all{}, before{};
    clock::time_point split{};

    void
    start()
    {
#ifdef CALLGRIND_START_INSTRUMENTATION
        CALLGRIND_START_INSTRUMENTATION;
#endif
        syncs   = {};
        initial = cpu();
    }

    void
    publication()
    {
        before   = syncs;
        boundary = cpu();
        split    = clock::now();
    }

    void
    stop(clock::time_point begin, clock::time_point end)
    {
        total = cpu() - initial;
        wall  = end - begin;
        all   = syncs;
        if (split >= begin) {
            publication_wall = end - split;
            publication_cpu  = total - (boundary - initial);
        }
#ifdef CALLGRIND_STOP_INSTRUMENTATION
        CALLGRIND_DUMP_STATS;
        CALLGRIND_STOP_INSTRUMENTATION;
#endif
    }

    void
    report(std::ostream &out, bool store) const
    {
        out << ',' << total.count() << ',' << publication_wall.count() << ',' << publication_cpu.count()
            << ',' << (wall - publication_wall).count() << ',' << (total - publication_cpu).count();
        if (store)
            out << ',' << all.calls << ',' << all.wall.count() << ',' << all.calls - before.calls << ','
                << (all.wall - before.wall).count();
        else
            out << ",,,,"; // Calls inside shared HDF5 are not wrapped.
    }
};
} // namespace native_profile

extern "C" int __real_fsync(int);
extern "C" int
__wrap_fsync(int fd)
{
    using namespace native_profile;
    const auto begin = native_profile::clock::now();
    const int  rc    = __real_fsync(fd);
    const int  saved = errno;
    syncs.wall += native_profile::clock::now() - begin;
    ++syncs.calls;
    errno = saved;
    return rc;
}
