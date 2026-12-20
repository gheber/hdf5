#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

#include <unistd.h>

namespace objstore_test {

struct failure_t : std::runtime_error {
    using std::runtime_error::runtime_error;
};

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                     \
            throw ::objstore_test::failure_t(#cond);                                                         \
        }                                                                                                    \
    } while (false)

template <class Fn>
int
run_test_main(Fn fn)
{
    try {
        fn();
        return 0;
    }
    catch (const failure_t &) {
        return 1; // CHECK already reported the source location.
    }
    catch (const std::exception &e) {
        std::fprintf(stderr, "Unexpected exception: %s\n", e.what());
        return 1;
    }
}

class scratch_dir_t {
  public:
    explicit scratch_dir_t(std::string_view test, bool create_external = true) : root_(make_root(test))
    {
        try {
            if (create_external)
                std::filesystem::create_directory(external_root());
        }
        catch (...) {
            cleanup();
            throw;
        }
    }

    scratch_dir_t(const scratch_dir_t &)            = delete;
    scratch_dir_t &operator=(const scratch_dir_t &) = delete;

    ~scratch_dir_t()
    {
        cleanup();
    }

    std::filesystem::path
    lineage_root() const
    {
        return root_ / "lineage";
    }

    std::filesystem::path
    external_root() const
    {
        return root_ / "external";
    }

  private:
    static std::filesystem::path
    make_root(std::string_view test)
    {
        if (test.contains('/') || test.contains('\0'))
            throw std::invalid_argument("scratch test name must be a single path component");
        const auto      name = "objstore_m1_" + std::string(test) + "_XXXXXX";
        const char     *tmp  = std::getenv("TMPDIR");
        std::error_code ec;
        for (const char *base : {tmp && *tmp ? tmp : "/tmp", OBJSTORE_TEST_DIR}) {
            // Resolve relative paths and symlinks before checking either candidate.
            const auto dir = std::filesystem::canonical(base, ec);
            if (ec)
                continue;
            if (std::ranges::any_of(dir, [](const auto &part) {
                    return part == "repos" || part == "worktrees";
                })) {
                ec = std::make_error_code(std::errc::permission_denied);
                continue;
            }
            auto path = (dir / name).string();
            if (::mkdtemp(path.data()))
                return path;
            ec = std::error_code(errno, std::generic_category());
        }
        throw std::system_error(ec, "cannot create scratch directory");
    }

    void
    cleanup() noexcept
    {
        if (::getpid() == owner_pid_) {
            std::error_code ec;
            std::filesystem::remove_all(root_, ec);
        }
    }

    const pid_t                 owner_pid_ = ::getpid();
    const std::filesystem::path root_;
};

} // namespace objstore_test
