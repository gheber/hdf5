#pragma once

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include "objstore/test_hooks.hpp"
#include "store_test_common.hpp"

namespace objstore_test {

using steady_clock = std::chrono::steady_clock;
using deadline_t   = steady_clock::time_point;

struct fd_t {
    int fd = -1;

    explicit fd_t(int value) : fd(value)
    {
        CHECK(fd >= 0);
    }
    fd_t() = default;
    fd_t(fd_t &&other) noexcept : fd(std::exchange(other.fd, -1))
    {
    }
    ~fd_t()
    {
        close();
    }

    void
    close()
    {
        if (fd >= 0)
            ::close(std::exchange(fd, -1));
    }

    // Pipe messages are small and bounded, never enough to fill a pipe.
    void
    write_bytes(const void *data, std::size_t size) const
    {
        ssize_t n;
        do {
            n = ::write(fd, data, size);
        } while (n < 0 && errno == EINTR);
        CHECK(n == static_cast<ssize_t>(size));
    }

    // Only a release barrier expects EOF. A short result is always a failure.
    void
    read_bytes(void *data, std::size_t size, deadline_t deadline, bool expect_eof = false) const
    {
        auto *out = static_cast<char *>(data);
        while (size) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - steady_clock::now());
            CHECK(left.count() > 0);
            pollfd    pfd{fd, POLLIN, 0};
            const int rc = ::poll(&pfd, 1, static_cast<int>(left.count()));
            if (rc < 0 && errno == EINTR)
                continue;
            CHECK(rc > 0 && (pfd.revents & (POLLIN | POLLHUP)));
            const auto n = ::read(fd, out, size);
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (expect_eof) {
                CHECK(n == 0);
                return;
            }
            CHECK(n > 0);
            out += n;
            size -= n;
        }
    }

    void
    wait_release(deadline_t deadline) const
    {
        char byte;
        read_bytes(&byte, 1, deadline, true);
    }

    template <class T>
    void
    send(const T &value) const
    {
        static_assert(std::is_trivially_copyable_v<T>);
        write_bytes(&value, sizeof(value));
    }

    template <class T>
    T
    receive(deadline_t deadline) const
    {
        static_assert(std::is_trivially_copyable_v<T>);
        T value{};
        read_bytes(&value, sizeof(value), deadline);
        return value;
    }

    void
    send_token(const std::string &token) const
    {
        CHECK(token.size() <= 255);
        send(static_cast<std::uint8_t>(token.size()));
        if (!token.empty())
            write_bytes(token.data(), token.size());
    }

    std::string
    receive_token(deadline_t deadline) const
    {
        std::string token(receive<std::uint8_t>(deadline), '\0');
        read_bytes(token.data(), token.size(), deadline);
        return token;
    }
};

struct pipe_t {
    fd_t reader, writer;

    pipe_t()
    {
        int ends[2];
        CHECK(::pipe2(ends, O_CLOEXEC | O_NONBLOCK) == 0);
        reader.fd = ends[0];
        writer.fd = ends[1];
    }

    fd_t
    take_reader()
    {
        writer.close();
        return std::move(reader);
    }

    fd_t
    take_writer()
    {
        reader.close();
        return std::move(writer);
    }
};

// One group per subtest. Record each PID before any fallible parent work.
class children_t {
  public:
    const deadline_t deadline = steady_clock::now() + std::chrono::seconds(15);

    children_t()
    {
        CHECK(std::signal(SIGPIPE, SIG_IGN) != SIG_ERR);
    }
    children_t(const children_t &)            = delete;
    children_t &operator=(const children_t &) = delete;

    ~children_t()
    {
        for (auto pid : pids_)
            if (pid > 0)
                ::kill(pid, SIGKILL);
        for (auto pid : pids_)
            if (pid > 0)
                while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
                }
    }

    void
    start(auto fn)
    {
        CHECK(count_ < pids_.size());
        const auto pid = ::fork();
        CHECK(pid >= 0);
        if (pid == 0)
            ::_exit(run_test_main(fn)); // Unwind child locals, not the parent's guards.
        pids_[count_++] = pid;
    }

    void
    wait_last()
    {
        auto &pid = pids_[count_ - 1];
        for (;;) {
            CHECK(steady_clock::now() < deadline);
            int        status = 0;
            const auto rc     = ::waitpid(pid, &status, WNOHANG);
            if (rc == 0 || (rc < 0 && errno == EINTR)) {
                ::poll(nullptr, 0, 1);
                continue;
            }
            if (rc == pid || (rc < 0 && errno == ECHILD))
                pid = 0;
            CHECK(rc > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
            --count_;
            return;
        }
    }

    void
    wait_all()
    {
        while (count_)
            wait_last();
    }

  private:
    std::array<pid_t, 8> pids_{};
    std::size_t          count_ = 0;
};

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
// The callback must not throw into the store. Check its result after the operation.
struct paused_hook_t {
    fd_t notify, gate;
    int  status = -1;

    paused_hook_t(objstore::test_hooks::point_t point, pipe_t &paused, pipe_t &resume, deadline_t deadline)
        : notify(paused.take_writer()), gate(resume.take_reader())
    {
        objstore::test_hooks::reset();
        objstore::test_hooks::set_hook(point, [this, deadline]() noexcept {
            status = run_test_main([&] {
                CHECK(status == -1);
                notify.send('P');
                gate.wait_release(deadline);
            });
        });
    }
    ~paused_hook_t()
    {
        objstore::test_hooks::reset();
    }
};
#endif

} // namespace objstore_test
