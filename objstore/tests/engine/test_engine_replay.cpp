#include <charconv>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "file_target.hpp"
#include "session_target.hpp"
#include "store_test_common.hpp"

using namespace objstore_test;

namespace {

void
replay(const trace_t &t)
{
    scratch_dir_t dir("replay");
    file_target_t file(dir.external_root(), t.initial, t.max_bytes);
    const auto    r = run_trace(t, file);
    if (!r.ok)
        throw std::runtime_error(r.message);
    CHECK(r.ops_run == t.ops.size());

    scratch_dir_t engine_dir("session_replay");
    auto          store =
        objstore::local_store_t::open({engine_dir.lineage_root(), engine_dir.external_root()}).value();
    const auto       genesis = init_trace(*store, engine_dir.external_root(), t);
    session_target_t target(*store, genesis, test_policy());
    const auto       actual = run_trace(t, target);
    if (!actual.ok)
        throw std::runtime_error(actual.message);
    CHECK(actual.ops_run == r.ops_run && actual.exports == r.exports);
    std::printf("seed %llu: %zu operations, %zu exports\n", static_cast<unsigned long long>(t.seed),
                r.ops_run, r.exports.size());
}

void
seeded(std::uint64_t seed)
{
    const auto text = serialize_trace(generate_trace(seed));
    const auto t    = parse_trace(text);
    CHECK(serialize_trace(t) == text);
    CHECK(t.ops.size() == 1024);
    for (std::size_t i = 256; i <= t.ops.size(); i += 256) {
        CHECK(t.ops[i - 3].kind == op_kind_t::truncate);
        CHECK(t.ops[i - 2].kind == op_kind_t::publish);
        CHECK(t.ops[i - 1].kind == op_kind_t::reopen);
    }
    replay(t);
}

void
boundaries()
{
    const auto header = serialize_trace(trace_t{});
    replay(parse_trace(header + "E 4\nW 3 ff\nW 3 0000\nR 0 4\nP\nO\nE 8\nW 8 -\nW 9 -\n"
                                "R 8 0\nR 9 0\nW 6 77\nP\nA\nO\nE 4\nR 0 4\n"));
    for (const auto *bad : {"R 0 -1", "R 0 1048577", "W 0 abc", "T extra"}) {
        try {
            parse_trace(header + bad);
            CHECK(false);
        }
        catch (const std::invalid_argument &) {
        }
    }
    // Mismatched initial bytes must give a replayable prefix, not a hash-only failure.
    const auto t     = parse_trace(header + "E 1\nR 0 1\nF\n");
    auto       wrong = t;
    wrong.initial    = {std::byte{1}};
    scratch_dir_t dir("divergence");
    file_target_t file(dir.external_root(), {std::byte{2}}, t.max_bytes);
    const auto    r = run_trace(wrong, file);
    CHECK(!r.ok && r.failed_op == 1);
    CHECK(r.message.contains("first differing byte at index 0"));
    CHECK(r.message.ends_with(serialize_trace(wrong, 2)));
}

} // namespace

// Pass a concrete trace file as the sole argument, or use OBJSTORE_SEED for a generated trace.
int
main(int argc, char **argv)
{
    return run_test_main([&] {
        if (argc == 2) {
            std::ifstream      in(argv[1]);
            std::ostringstream text;
            CHECK(in && (text << in.rdbuf()));
            replay(parse_trace(text.str()));
            return;
        }
        CHECK(argc == 1);
        boundaries();
        replay(regrow_trace());
        if (const char *env = std::getenv("OBJSTORE_SEED")) {
            const std::string_view s(env);
            std::uint64_t          seed;
            const auto [end, ec] = std::from_chars(s.begin(), s.end(), seed);
            CHECK(ec == std::errc{} && end == s.end());
            seeded(seed);
            return;
        }
        for (unsigned seed = 1; seed <= 32; ++seed)
            seeded(seed);
    });
}
