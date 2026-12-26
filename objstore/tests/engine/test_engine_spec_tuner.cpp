#include <cstdint>

#include "session_impl.hpp"
#include "store_test_common.hpp"

using namespace objstore;

namespace {

constexpr std::uint64_t P = 4096, H = 4096;

sha256_t
pk(std::uint8_t n)
{
    sha256_t p{};
    p[0] = n;
    return p;
}

// One round: demand the page at index i, the tuner is told n pages follow, then every one is consumed.
void
round_all_used(spec_tuner_t &t, const sha256_t &p, std::uint64_t &i)
{
    const auto n = t.window(p);
    t.access(p, H + i * P, P, P);
    t.issued(p, H + (i + 1) * P, n, P);
    for (std::size_t k = 0; k < n; ++k)
        t.consumed(p, H + (i + 1 + k) * P);
    i += n + 1;
}

void
test_start_grow_cap()
{
    spec_tuner_t t;
    const auto   a = pk(1);
    CHECK(t.window(a) == 4);
    std::uint64_t i = 0;
    std::size_t   seen[6];
    for (auto &w : seen) {
        round_all_used(t, a, i);
        w = t.window(a);
    }
    CHECK(seen[0] == 8 && seen[1] == 16 && seen[2] == 16 && seen[3] == 16 && seen[5] == 16);
}

void
test_backoff()
{
    spec_tuner_t  t;
    const auto    a = pk(1);
    std::uint64_t i = 0;
    round_all_used(t, a, i); // window 8
    CHECK(t.window(a) == 8);
    // Next round: nothing consumed; the eviction of an unused page judges it wasted once.
    t.access(a, H + i * P, P, P);
    t.issued(a, H + (i + 1) * P, 8, P);
    t.wasted(a, H + (i + 1) * P);
    CHECK(t.window(a) == 4);
    t.wasted(a, H + (i + 2) * P); // Same round: no second penalty.
    CHECK(t.window(a) == 4);
    // Waste judged at the next issue when no eviction happened.
    i += 9;
    t.access(a, H + i * P, P, P);
    t.issued(a, H + (i + 1) * P, 4, P);
    i += 5;
    t.access(a, H + i * P, P, P);
    t.issued(a, H + (i + 1) * P, 2, P);
    CHECK(t.window(a) == 2);
    for (int k = 0; k < 4; ++k) { // Floor.
        i += 3;
        t.access(a, H + i * P, P, P);
        t.issued(a, H + (i + 1) * P, 1, P);
    }
    CHECK(t.window(a) == 1);
    // Half consumed is not waste.
    spec_tuner_t u;
    const auto   b = pk(2);
    u.access(b, H, P, P);
    u.issued(b, H + P, 4, P);
    u.consumed(b, H + P);
    u.consumed(b, H + 2 * P);
    CHECK(u.window(b) == 8);
    u.access(b, H + 5 * P, P, P);
    u.issued(b, H + 6 * P, 8, P);
    CHECK(u.window(b) == 8);
}

void
test_jump_reset()
{
    spec_tuner_t  t;
    const auto    a = pk(1);
    std::uint64_t i = 0;
    round_all_used(t, a, i);
    round_all_used(t, a, i);
    CHECK(t.window(a) == 16);
    t.access(a, H + (i + 2) * P, P, P); // Within two pages of the frontier: continuing.
    CHECK(t.window(a) == 16);
    t.access(a, H + (i + 500) * P, P, P); // Forward jump.
    CHECK(t.window(a) == 4);
    round_all_used(t, a, i = 600);
    CHECK(t.window(a) == 8);
    t.access(a, H + 10 * P, P, P); // Backward jump.
    CHECK(t.window(a) == 4);
    // A consumption outside the speculative range does not grow the window.
    t.issued(a, H + 11 * P, 4, P);
    t.consumed(a, H + 300 * P);
    CHECK(t.window(a) == 4);
}

void
test_isolation()
{
    spec_tuner_t  t;
    const auto    a = pk(1), b = pk(2);
    std::uint64_t i = 0, j = 0;
    round_all_used(t, a, i);
    round_all_used(t, a, i);
    CHECK(t.window(a) == 16 && t.window(b) == 4);
    t.access(b, H, P, P);
    t.issued(b, H + P, 4, P);
    t.wasted(b, H + P);
    CHECK(t.window(b) == 2 && t.window(a) == 16);
    t.access(b, H + 900 * P, P, P); // Jump in b leaves a alone.
    CHECK(t.window(a) == 16);
    t.consumed(b, H + P);
    round_all_used(t, b, j = 901);
    CHECK(t.window(a) == 16);
}

void
test_bounded_state()
{
    spec_tuner_t t;
    for (int n = 0; n < 1000; ++n) {
        sha256_t p{};
        p[0] = std::uint8_t(n);
        p[1] = std::uint8_t(n >> 8);
        t.access(p, H, P, P);
        CHECK(t.packs.size() <= spec_tuner_t::k_max_packs);
    }
    // Least recently used goes first: a recently touched pack survives.
    spec_tuner_t  u;
    const auto    keep = pk(250);
    std::uint64_t i    = 0;
    round_all_used(u, keep, i);
    for (int n = 0; n < 63; ++n)
        u.access(pk(std::uint8_t(n)), H, P, P);
    u.access(keep, H + i * P, P, P);
    for (int n = 100; n < 110; ++n)
        u.access(pk(std::uint8_t(n)), H, P, P);
    CHECK(u.window(keep) == 8);
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_start_grow_cap();
        test_backoff();
        test_jump_reset();
        test_isolation();
        test_bounded_state();
    });
}
