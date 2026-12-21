#pragma once

// Cross-check target for the oracle: a real temporary file driven with positional reads and
// writes, explicit truncation and zero padding at EOF. EOA is a separate number. It shares no code
// with flat_model_t, and none with the engine.

#include <cerrno>
#include <system_error>
#include <filesystem>
#include <limits>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "runner.hpp"

namespace objstore_test {

class file_target_t final : public target_t {
  public:
    // `dir` must exist. `initial` becomes the published snapshot.
    file_target_t(const std::filesystem::path &dir, const std::vector<std::byte> &initial,
                  std::uint64_t max_bytes)
        : work_(dir / "work.bin"), pub_(dir / "published.bin"), max_(max_bytes)
    {
        if (initial.size() > max_ || max_ > std::numeric_limits<off_t>::max())
            throw std::length_error("invalid file bound");
        put_file(pub_, initial);
        std::filesystem::copy_file(pub_, work_);
        open_work();
    }
    file_target_t(const file_target_t &)            = delete;
    file_target_t &operator=(const file_target_t &) = delete;
    ~file_target_t() override
    {
        close_work();
    }

    status_t
    set_eoa(std::uint64_t v) override
    {
        if (state_ == st_closed)
            return status_t::bad_state;
        eoa_ = v;
        return status_t::ok;
    }

    status_t
    read(std::uint64_t a, std::span<std::byte> out) override
    {
        if (state_ == st_closed)
            return status_t::bad_state;
        if (const auto s = gate(a, out.size()); s != status_t::ok)
            return s;
        std::vector<std::byte> scratch(out.size()); // Zero padding at and past EOF.
        const std::uint64_t    sz = file_size();
        for (std::size_t done = 0; done < out.size();) {
            const std::uint64_t x = a + done;
            if (x >= sz)
                break;
            const ssize_t n =
                ::pread(fd_, scratch.data() + done, std::min<std::uint64_t>(out.size() - done, sz - x),
                        static_cast<off_t>(x));
            if (n <= 0)
                return status_t::failed;
            done += static_cast<std::size_t>(n);
        }
        std::copy(scratch.begin(), scratch.end(), out.begin());
        return status_t::ok;
    }

    status_t
    write(std::uint64_t a, std::span<const std::byte> in) override
    {
        if (state_ != st_open)
            return status_t::bad_state;
        if (const auto s = gate(a, in.size()); s != status_t::ok)
            return s;
        if (in.empty())
            return status_t::ok;
        if (a + in.size() > max_)
            return status_t::limit;
        for (std::size_t done = 0; done < in.size();) {
            const ssize_t n = ::pwrite(fd_, in.data() + done, in.size() - done, static_cast<off_t>(a + done));
            if (n <= 0)
                return status_t::failed;
            done += static_cast<std::size_t>(n);
        }
        return status_t::ok;
    }

    status_t
    truncate() override
    {
        if (state_ != st_open)
            return status_t::bad_state;
        if (eoa_ > max_)
            return status_t::limit;
        return ::ftruncate(fd_, static_cast<off_t>(eoa_)) == 0 ? status_t::ok : status_t::failed;
    }

    status_t
    flush() override
    {
        return state_ == st_open ? status_t::ok : status_t::bad_state;
    }

    status_t
    publish() override
    {
        if (state_ != st_open)
            return status_t::bad_state;
        if (eoa_ != file_size()) {
            state_ = st_refused;
            return status_t::refused_eoa_ne_eof;
        }
        std::filesystem::copy_file(work_, pub_, std::filesystem::copy_options::overwrite_existing);
        state_ = st_closed;
        return status_t::ok;
    }

    status_t
    abort() override
    {
        if (state_ == st_closed)
            return status_t::bad_state;
        // The discarded work file no longer supplies terminal EOF.
        close_work();
        fd_ = ::open(pub_.c_str(), O_RDONLY);
        if (fd_ < 0)
            throw std::system_error(errno, std::generic_category(), "open published file");
        state_ = st_closed;
        return status_t::ok;
    }

    status_t
    reopen() override
    {
        if (state_ != st_closed)
            return status_t::bad_state;
        close_work();
        std::filesystem::copy_file(pub_, work_, std::filesystem::copy_options::overwrite_existing);
        open_work();
        eoa_   = 0;
        state_ = st_open;
        return status_t::ok;
    }

    status_t
    export_published(std::vector<std::byte> &out) override
    {
        out.clear();
        const int fd = ::open(pub_.c_str(), O_RDONLY);
        if (fd < 0)
            return status_t::failed;
        struct stat sb {};
        if (::fstat(fd, &sb) != 0 || sb.st_size < 0 || static_cast<std::uint64_t>(sb.st_size) > max_) {
            ::close(fd);
            return status_t::failed;
        }
        out.resize(static_cast<std::size_t>(sb.st_size));
        std::size_t done = 0;
        while (done < out.size()) {
            const ssize_t n = ::pread(fd, out.data() + done, out.size() - done, static_cast<off_t>(done));
            if (n <= 0) {
                ::close(fd);
                return status_t::failed;
            }
            done += static_cast<std::size_t>(n);
        }
        ::close(fd);
        return status_t::ok;
    }

    std::uint64_t
    eoa() const override
    {
        return eoa_;
    }
    std::uint64_t
    eof() const override
    {
        return file_size();
    }

  private:
    enum : int { st_open, st_refused, st_closed };

    status_t
    gate(std::uint64_t a, std::uint64_t n) const
    {
        if (n > std::numeric_limits<std::uint64_t>::max() - a)
            return status_t::overflow;
        return a + n > eoa_ ? status_t::beyond_eoa : status_t::ok;
    }

    std::uint64_t
    file_size() const
    {
        struct stat sb {};
        if (::fstat(fd_, &sb) != 0)
            throw std::system_error(errno, std::generic_category(), "fstat work file");
        return static_cast<std::uint64_t>(sb.st_size);
    }

    void
    open_work()
    {
        fd_ = ::open(work_.c_str(), O_RDWR);
        if (fd_ < 0)
            throw std::system_error(errno, std::generic_category(), "open work file");
    }
    void
    close_work()
    {
        if (fd_ >= 0)
            ::close(fd_);
        fd_ = -1;
    }

    static void
    put_file(const std::filesystem::path &p, const std::vector<std::byte> &b)
    {
        const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0)
            throw std::runtime_error("cannot create " + p.string());
        std::size_t done = 0;
        while (done < b.size()) {
            const ssize_t n = ::write(fd, b.data() + done, b.size() - done);
            if (n <= 0) {
                ::close(fd);
                throw std::runtime_error("short write to " + p.string());
            }
            done += static_cast<std::size_t>(n);
        }
        ::close(fd);
    }

    std::filesystem::path work_, pub_;
    std::uint64_t         max_;
    std::uint64_t         eoa_   = 0;
    int                   fd_    = -1;
    int                   state_ = st_open;
};

} // namespace objstore_test
