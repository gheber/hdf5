#pragma once

// Reference trace T1 and the T2 continuation (docs/storage-engine.md section 8) as concrete
// operations with their payloads. The same trace is replayed against the engine in step 9.

#include <cstdint>
#include <vector>

#include "trace.hpp"

namespace objstore_test {

inline constexpr const char *k_base_hash = "b18236e5186d9eab4c3a5955f8a5d193d4d998bdd04335e27f97f90ec9db571b";
inline constexpr const char *k_step5     = "ec18200236eca7fdff064f9104d4abe43d6a97353c0ecfc68e1c99bdcf1c4fbd";
inline constexpr const char *k_step9     = "574c235e2549cc0e140ec1fbf9be824cd23b1ca1da16ca785955f86444caf478";
inline constexpr const char *k_c1        = "a376499950b63ee5cdf9aac9cbb8d2e3b58102197466ba954d63ce2f4b50e5eb";
inline constexpr const char *k_c2        = "56aa8adb09f66f1cf0547b7b8ab6b7aee29dac214b11222499c842d497423e30";

inline constexpr std::uint64_t t1_base_size = 16384;

inline std::uint8_t
t1_base_byte(std::uint64_t x) noexcept
{
    return static_cast<std::uint8_t>(1 + ((37 * x + 11) % 127));
}

inline std::uint8_t
t1_write_byte(std::uint64_t k, std::uint64_t i) noexcept
{
    return static_cast<std::uint8_t>(128 + ((53 * k + 29 * i + 5) % 128));
}

inline std::vector<std::byte>
t1_base()
{
    std::vector<std::byte> b(t1_base_size);
    for (std::uint64_t x = 0; x < b.size(); ++x)
        b[x] = static_cast<std::byte>(t1_base_byte(x));
    return b;
}

inline std::vector<std::byte>
t1_write_payload(std::uint64_t k, std::uint64_t n)
{
    std::vector<std::byte> d(n);
    for (std::uint64_t i = 0; i < n; ++i)
        d[i] = static_cast<std::byte>(t1_write_byte(k, i));
    return d;
}

// Indices of the T1 operations that the reference hashes cover.
struct t1_marks_t {
    std::size_t step5_read = 0; // READ 4080 64
    std::size_t step9_read = 0; // READ 4990 100
    std::size_t reopen_c1  = 0; // Step 14
    std::size_t reopen_c2  = 0; // After the T2 publication; 0 when T2 is not appended.
};

inline op_t
mk(op_kind_t k, std::uint64_t a = 0, std::uint64_t n = 0, std::vector<std::byte> d = {})
{
    op_t o;
    o.kind = k;
    o.addr = a;
    o.len  = k == op_kind_t::write ? d.size() : n;
    o.data = std::move(d);
    return o;
}

// Steps 1 to 16 (the export is the verification done at each reopen). With `with_t2` the writer
// at C1 then performs T2 and reopens C2. The positive trace never contains the READ 4990 20
// failure; t1_negative_trace() adds it as a separate prefix trace (steps 1 to 6 plus the reads).
inline trace_t
t1_trace(bool with_t2, t1_marks_t *marks = nullptr)
{
    using k = op_kind_t;
    trace_t t;
    t.page_log2 = 12;
    t.initial   = t1_base();
    t.max_bytes = 1ULL << 20;
    t1_marks_t m;
    auto       add = [&](op_t o) {
        t.ops.push_back(std::move(o));
        return t.ops.size() - 1;
    };

    add(mk(k::set_eoa, 16384));                          // 2
    add(mk(k::write, 4090, 0, t1_write_payload(1, 32))); // 3
    add(mk(k::flush));                                   // 4
    m.step5_read = add(mk(k::read, 4080, 64));           // 5
    add(mk(k::set_eoa, 5000));                           // 6
    add(mk(k::truncate));                                // 7
    add(mk(k::set_eoa, 16384));                          // 8
    m.step9_read = add(mk(k::read, 4990, 100));          // 9
    add(mk(k::truncate));                                // 10
    add(mk(k::write, 9000, 0, t1_write_payload(2, 17))); // 11
    add(mk(k::flush));                                   // 12
    add(mk(k::publish));                                 // 13
    m.reopen_c1 = add(mk(k::reopen));                    // 14, export checked here (step 16)
    add(mk(k::set_eoa, 16384));                          // 15
    add(mk(k::read, 0, 16384));                          // whole-file read of the reopened C1
    if (with_t2) {
        add(mk(k::set_eoa, 6000));
        add(mk(k::truncate));
        add(mk(k::set_eoa, 16384));
        add(mk(k::read, 9000, 17)); // Zeros: EOF is 6000.
        add(mk(k::truncate));
        add(mk(k::read, 9000, 17)); // Zeros again, now only the mask hides the bytes.
        add(mk(k::publish));
        m.reopen_c2 = add(mk(k::reopen));
    }
    if (marks)
        *marks = m;
    return t;
}

// Separate negative prefix: after SET_EOA 5000, READ 4990 20 must fail beyond EOA and leave the
// buffer alone, while READ 4990 10 succeeds.
inline trace_t
t1_negative_trace()
{
    using k   = op_kind_t;
    trace_t t = t1_trace(false);
    t.ops.resize(5);
    t.ops.push_back(mk(k::read, 4990, 20));
    t.ops.push_back(mk(k::read, 4990, 10));
    return t;
}

} // namespace objstore_test
