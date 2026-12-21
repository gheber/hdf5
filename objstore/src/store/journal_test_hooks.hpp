#pragma once

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
#include <cstddef>

namespace objstore::journal_test {
enum class step {
    write,
    file_sync,
    close,
    install,
    install_after_rename,
    directory_sync,
    rollback_unlink,
    rollback_sync,
    durable,
    scan_sync,
    load_file_sync,
    load_dir_sync,
    retire_unlink,
    retire_sync
};
// Return an errno to fail the selected step, or stop the child in the callback.
// install_after_rename runs only after a successful rename and can simulate an ambiguous EIO.
inline thread_local int (*fault)(step) noexcept = nullptr;
inline thread_local std::size_t write_limit     = 0;
} // namespace objstore::journal_test
#endif
