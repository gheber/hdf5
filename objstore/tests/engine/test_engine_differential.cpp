#include <charconv>
#include <cstdlib>
#include <sstream>

#include "session_target.hpp"
#include "t1_trace.hpp"

using namespace objstore;
using namespace objstore_test;

namespace {

void
replay(const trace_t &t, bool generated = false)
{
    scratch_dir_t    dir("engine_differential");
    auto             store   = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    const auto       genesis = init_trace(*store, dir.external_root(), t);
    session_target_t target(*store, genesis, test_policy());
    const auto       r = run_trace(t, target);
    if (!r.ok)
        throw std::runtime_error(r.message);
    CHECK(r.ops_run == t.ops.size());
    CHECK(target.commits().size() == r.snapshots.size());
    if (generated) {
        CHECK(r.ops_run == 1024 && r.snapshots.size() == 4);
        if (t.page_log2 == 5) {
            CHECK(std::ranges::any_of(target.commits(), [&](const auto &id) {
                const auto commit = read_commit(*store, format_hex64(id)).value();
                if (commit.height != 2 || commit.page_log2 != 5)
                    return false;
                const auto root = read_node(*store, format_hex64(commit.root_node_id)).value();
                return std::ranges::count(root.slots, slot_kind_t::child, &node_slot_t::kind) >= 2;
            }));
        }
        const auto aborts = std::ranges::count(t.ops, op_kind_t::abort, &op_t::kind);
        CHECK(r.exports.size() == 4 + static_cast<std::size_t>(aborts));
    }

    // Re-export every earlier commit after later writers have replaced the branch tip.
    std::vector<std::byte> actual;
    for (std::size_t i = 0; i < r.snapshots.size(); ++i) {
        const auto &expected = r.snapshots[i];
        if (!export_bytes(*store, target.commits()[i], actual) || actual != expected)
            throw std::runtime_error(detail::diff_report(t, t.ops.size() - 1,
                                                         "immutable snapshot " + std::to_string(i),
                                                         expected.size(), actual.size(), expected, actual));
    }
    std::printf("seed %llu, L=%u: %zu operations, %zu publishes, %zu reopens\n",
                static_cast<unsigned long long>(t.seed), unsigned(t.page_log2), r.ops_run, r.snapshots.size(),
                r.exports.size());
}

} // namespace

// A concrete trace (including a failing prefix) takes precedence over the seed selector.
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
        if (const char *env = std::getenv("OBJSTORE_SEED")) {
            const std::string_view s(env);
            std::uint64_t          seed;
            const auto [end, ec] = std::from_chars(s.begin(), s.end(), seed);
            CHECK(ec == std::errc{} && end == s.end());
            replay(generate_trace(seed), true);
            return;
        }
        replay(parse_trace(serialize_trace(t1_trace(true))));
        replay(t1_negative_trace());
        replay(regrow_trace());
        replay(parse_trace(serialize_trace(trace_t{}) +
                           "E 4\nW 0 deadbeef\nP\nO\nE 9\nW 2 0001020304\nF\nP\nA\nO\nE 4\nR 0 4\n"));
        replay(generate_trace(1, {.page_log2 = 5}), true);
        for (unsigned seed = 1; seed <= 32; ++seed)
            replay(generate_trace(seed), true);
    });
}
