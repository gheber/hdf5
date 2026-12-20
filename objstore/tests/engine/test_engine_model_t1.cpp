// Step 2: reproduces the five reference hashes of section 8 with the flat oracle and with a real
// temporary file. This test does not link the engine: it must pass before the engine exists.

#include <cstdio>
#include <string>

#include "objstore/hash.hpp"

#include "store_test_common.hpp"

#include "file_target.hpp"
#include "t1_trace.hpp"

using namespace objstore_test;

namespace {

std::string
hex_of(std::span<const std::byte> b)
{
    auto h = objstore::sha256_hex(b);
    CHECK(h.has_value());
    return *h;
}

constexpr const char *k_base_hash = "b18236e5186d9eab4c3a5955f8a5d193d4d998bdd04335e27f97f90ec9db571b";
constexpr const char *k_step5     = "ec18200236eca7fdff064f9104d4abe43d6a97353c0ecfc68e1c99bdcf1c4fbd";
constexpr const char *k_step9     = "574c235e2549cc0e140ec1fbf9be824cd23b1ca1da16ca785955f86444caf478";
constexpr const char *k_c1        = "a376499950b63ee5cdf9aac9cbb8d2e3b58102197466ba954d63ce2f4b50e5eb";
constexpr const char *k_c2        = "56aa8adb09f66f1cf0547b7b8ab6b7aee29dac214b11222499c842d497423e30";

struct hashes_t {
    std::string step5, step9;
    std::vector<std::vector<std::byte>> exports;
};

hashes_t
replay(target_t &target, const trace_t &t, const t1_marks_t &marks)
{
    hashes_t   h;
    const auto r = run_trace(t, target, [&](std::size_t i, std::uint64_t, std::span<const std::byte> b) {
        if (i == marks.step5_read)
            h.step5 = hex_of(b);
        if (i == marks.step9_read)
            h.step9 = hex_of(b);
    });
    if (!r.ok)
        std::fprintf(stderr, "%s\n", r.message.c_str());
    CHECK(r.ok);
    h.exports = r.exports;
    return h;
}

void
check_hashes(const hashes_t &h)
{
    CHECK(h.step5 == k_step5);
    CHECK(h.step9 == k_step9);
    CHECK(h.exports.size() == 2); // C1 then C2.
    CHECK(h.exports[0].size() == 16384);
    CHECK(hex_of(h.exports[0]) == k_c1);
    CHECK(h.exports[1].size() == 16384);
    CHECK(hex_of(h.exports[1]) == k_c2);
}

void
test_base_and_patterns()
{
    const auto b = t1_base();
    CHECK(hex_of(b) == k_base_hash);
    CHECK(t1_base_byte(0) == 12 && t1_base_byte(12288) == 8);
    CHECK(t1_write_byte(1, 0) == 186 && t1_write_byte(2, 0) == 239);
}

void
test_oracle_hashes()
{
    // The model alone, driven directly rather than through the runner.
    flat_model_t m(t1_base(), 1 << 20);
    CHECK(m.set_eoa(16384) == status_t::ok);
    const auto w1 = t1_write_payload(1, 32);
    CHECK(m.write(4090, w1) == status_t::ok);
    std::vector<std::byte> r(64);
    CHECK(m.read(4080, r) == status_t::ok);
    CHECK(hex_of(r) == k_step5);
    CHECK(m.set_eoa(5000) == status_t::ok);
    CHECK(m.truncate() == status_t::ok);
    CHECK(m.size() == 5000);
    CHECK(m.set_eoa(16384) == status_t::ok);
    CHECK(m.size() == 5000); // EOF unchanged by set_eoa.
    std::vector<std::byte> r2(100);
    CHECK(m.read(4990, r2) == status_t::ok);
    CHECK(hex_of(r2) == k_step9);
    CHECK(m.truncate() == status_t::ok);
    CHECK(m.write(9000, t1_write_payload(2, 17)) == status_t::ok);
    CHECK(m.publish() == status_t::ok);
    CHECK(hex_of(m.published()) == k_c1);
    // T2.
    CHECK(m.reopen() == status_t::ok);
    CHECK(m.eoa() == 0);
    CHECK(m.set_eoa(6000) == status_t::ok && m.truncate() == status_t::ok);
    CHECK(m.set_eoa(16384) == status_t::ok);
    std::vector<std::byte> z(17, std::byte{0x77});
    CHECK(m.read(9000, z) == status_t::ok);
    for (auto x : z)
        CHECK(x == std::byte{0});
    CHECK(m.truncate() == status_t::ok);
    CHECK(m.publish() == status_t::ok);
    CHECK(hex_of(m.published()) == k_c2);
    CHECK(m.snapshots().size() == 2);
    CHECK(hex_of(m.snapshots()[0]) == k_c1); // The earlier snapshot is an independent copy.
}

void
test_file_target_hashes()
{
    scratch_dir_t   dir("model_file");
    t1_marks_t marks;
    const auto t = t1_trace(true, &marks);
    file_target_t f(dir.external_root(), t.initial, t.max_bytes);
    std::vector<std::byte> base;
    CHECK(f.export_published(base) == status_t::ok && base == t.initial);
    check_hashes(replay(f, t, marks));
}

void
test_text_replay()
{
    scratch_dir_t dir("model_file_text");
    t1_marks_t marks;
    const auto t = parse_trace(serialize_trace(t1_trace(true, &marks)));
    file_target_t f(dir.external_root(), t.initial, t.max_bytes);
    check_hashes(replay(f, t, marks));
}

void
test_negative_read()
{
    scratch_dir_t dir("model_file_neg");
    const auto    t = t1_negative_trace();
    file_target_t f(dir.external_root(), t.initial, t.max_bytes);
    std::size_t   ok_reads = 0;
    const auto r = run_trace(t, f, [&](std::size_t, std::uint64_t addr, std::span<const std::byte> bytes) {
        if (addr == 4990) {
            CHECK(bytes.size() == 10);
            ++ok_reads;
        }
    });
    if (!r.ok)
        throw std::runtime_error(r.message);
    CHECK(ok_reads == 1); // Only READ 4990 10 succeeded; 4990 20 failed with the buffer intact.
    // Direct check of status and sentinel on the oracle.
    flat_model_t m(t.initial, t.max_bytes);
    CHECK(m.set_eoa(5000) == status_t::ok);
    std::vector<std::byte> sent(20, std::byte{0xA5});
    CHECK(m.read(4990, sent) == status_t::beyond_eoa);
    for (auto x : sent)
        CHECK(x == std::byte{0xA5});
}

} // namespace

int
main()
{
    return run_test_main([] {
        test_base_and_patterns();
        test_oracle_hashes();
        test_file_target_hashes();
        test_text_replay();
        test_negative_read();
    });
}
