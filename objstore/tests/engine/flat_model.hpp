#pragma once

// Independent bounded flat byte oracle for the M2 engine (docs/storage-engine.md section 9).
// It deliberately includes nothing from objstore/engine.hpp: no page, mask or radix logic and no
// shared address helpers. Logical contents are one std::vector; EOA is a separate number.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <stdexcept>
#include <vector>

namespace objstore_test {

enum class status_t : std::uint8_t {
    ok,
    overflow,
    beyond_eoa,
    refused_eoa_ne_eof, // publish with EOA != EOF
    bad_state,
    limit, // oracle bound exceeded: a trace error, never an engine behavior
    failed // unexpected target failure
};

inline const char *
to_cstr(status_t s) noexcept
{
    switch (s) {
        case status_t::ok:                 return "ok";
        case status_t::overflow:           return "overflow";
        case status_t::beyond_eoa:         return "beyond_eoa";
        case status_t::refused_eoa_ne_eof: return "refused_eoa_ne_eof";
        case status_t::bad_state:          return "bad_state";
        case status_t::limit:              return "limit";
        case status_t::failed:             return "failed";
    }
    return "?";
}

// open: writer usable. refused: publication refused, inspection and abort only.
// closed: published or aborted, only reopen is allowed.
enum class model_state_t : std::uint8_t { open, refused, closed };

class flat_model_t {
  public:
    flat_model_t(std::vector<std::byte> initial, std::uint64_t max_bytes)
        : bytes_(std::move(initial)), published_(bytes_), max_(max_bytes)
    {
        if (max_ > bytes_.max_size() || bytes_.size() > max_)
            throw std::length_error("initial contents exceed the oracle bound");
    }

    status_t
    set_eoa(std::uint64_t v)
    {
        if (state_ == model_state_t::closed)
            return status_t::bad_state;
        eoa_ = v; // A bare number: the byte bound applies only when contents would grow.
        return status_t::ok;
    }

    // On any failure `out` is untouched.
    status_t
    read(std::uint64_t a, std::span<std::byte> out) const
    {
        if (state_ == model_state_t::closed)
            return status_t::bad_state;
        if (const auto s = check(a, out.size()); s != status_t::ok)
            return s;
        for (std::size_t i = 0; i < out.size(); ++i) {
            const std::uint64_t x = a + i;
            out[i]                = x < bytes_.size() ? bytes_[x] : std::byte{0};
        }
        return status_t::ok;
    }

    status_t
    write(std::uint64_t a, std::span<const std::byte> in)
    {
        if (state_ != model_state_t::open)
            return status_t::bad_state;
        if (const auto s = check(a, in.size()); s != status_t::ok)
            return s;
        if (in.empty())
            return status_t::ok; // Never extends.
        if (a + in.size() > max_)
            return status_t::limit;
        if (a + in.size() > bytes_.size())
            bytes_.resize(a + in.size()); // Gap bytes become zero.
        std::copy(in.begin(), in.end(), bytes_.begin() + static_cast<std::ptrdiff_t>(a));
        return status_t::ok;
    }

    status_t
    truncate()
    {
        if (state_ != model_state_t::open)
            return status_t::bad_state;
        if (eoa_ > max_)
            return status_t::limit;
        bytes_.resize(eoa_);
        return status_t::ok;
    }

    status_t
    flush() const
    {
        return state_ == model_state_t::open ? status_t::ok : status_t::bad_state;
    }

    status_t
    publish()
    {
        if (state_ != model_state_t::open)
            return status_t::bad_state;
        if (eoa_ != bytes_.size()) {
            state_ = model_state_t::refused;
            return status_t::refused_eoa_ne_eof;
        }
        published_ = bytes_;
        snapshots_.push_back(bytes_);
        state_ = model_state_t::closed;
        return status_t::ok;
    }

    // Discards private changes; the last published vector is what a reopen sees.
    status_t
    abort()
    {
        if (state_ == model_state_t::closed)
            return status_t::bad_state;
        bytes_ = published_; // Discard the private EOF too. EOA resets on the next open.
        state_ = model_state_t::closed;
        return status_t::ok;
    }

    status_t
    reopen()
    {
        if (state_ != model_state_t::closed)
            return status_t::bad_state;
        bytes_ = published_;
        eoa_   = 0;
        state_ = model_state_t::open;
        return status_t::ok;
    }

    std::uint64_t                                  size() const noexcept { return bytes_.size(); }
    std::uint64_t                                  eoa() const noexcept { return eoa_; }
    model_state_t                                  state() const noexcept { return state_; }
    std::uint64_t                                  max_bytes() const noexcept { return max_; }
    const std::vector<std::byte>                  &contents() const noexcept { return bytes_; }
    const std::vector<std::byte>                  &published() const noexcept { return published_; }
    const std::vector<std::vector<std::byte>>     &snapshots() const noexcept { return snapshots_; }

  private:
    // Overflow before the sum is formed, then the EOA gate. Written with a wide sum on purpose,
    // so it does not share its shape with the engine's helper.
    status_t
    check(std::uint64_t a, std::uint64_t n) const noexcept
    {
        const unsigned __int128 end = static_cast<unsigned __int128>(a) + n;
        if (end > UINT64_MAX)
            return status_t::overflow;
        if (end > eoa_)
            return status_t::beyond_eoa;
        return status_t::ok;
    }

    std::vector<std::byte>              bytes_;
    std::vector<std::byte>              published_;
    std::vector<std::vector<std::byte>> snapshots_;
    std::uint64_t                       max_;
    std::uint64_t                       eoa_   = 0;
    model_state_t                       state_ = model_state_t::open;
};

} // namespace objstore_test
