// M6.4 store-traffic benchmark. Benchmark-only: wraps the local store in trace_store_t and
// measures what the engine asks of the store. Usage: bench_store_trace <output-dir>
// Environment: OBJSTORE_TRIALS (default 3), OBJSTORE_QUICK=1 (delays 0 and 1 ms only).
// Writes summary.csv (one row per measured workload) and ops.csv (every store call of the
// first trial at zero delay, in call order).
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <unistd.h>

#include "objstore/engine.hpp"
#include "objstore/hash.hpp"
#include "objstore/local_store.hpp"
#include "objstore/onion.hpp"
#include "objstore/store_io.hpp"
#include "onion_fixtures.hpp"
#include "trace_store.hpp"

namespace {
namespace fs = std::filesystem;
using namespace objstore;
using namespace objstore_bench;
using bytes_t                = std::vector<std::byte>;
using wall_clk               = std::chrono::steady_clock;
constexpr std::uint64_t page = 4096, span_pages = 256, spans = 4, dense_pages = span_pages * spans;
constexpr std::uint64_t pack_target = k_pack_header_bytes + span_pages * (page + 4);
constexpr std::uint64_t target      = 42;

#define BCHECK(x)                                                                                            \
    do {                                                                                                     \
        if (!(x))                                                                                            \
            throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #x);      \
    } while (0)

struct out_t {
    std::ofstream summary, ops;
    int           trial    = 0;
    bool          want_ops = false;
} out;

std::int64_t
wall_now()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(wall_clk::now().time_since_epoch()).count();
}

char
letter(const record_t &r)
{
    switch (r.op) {
        case op_t::put_immutable:
            return r.kind == 0 ? 'p' : r.kind == 1 ? 'n' : 'c';
        case op_t::put_ref:
            return 'r';
        case op_t::stat_immutable:
            return r.kind == 0 ? 'S' : 'M';
        case op_t::get_immutable:
            return r.kind == 2 ? 'C' : 'N';
        case op_t::get_immutable_range:
            return r.offset == 0 && r.length == k_pack_header_bytes ? 'H' : r.length == 4 ? 'I' : 'P';
        case op_t::stat_external:
            return 'X';
        case op_t::get_external_range:
            return 'E';
        case op_t::get_ref:
            return 'R';
    }
    return '?';
}

// Letters: C commit get, N node get, H pack header range, S pack stat, P page range, I CRC range,
// M other stat, X external stat, E external range, R ref get; lowercase writes: p pack, n node,
// c commit, r conditional ref write.
const std::string letters = "CNHSPIMXERpncr";

void
header()
{
    out.summary
        << "trial,policy,layout,workload,delay_ms,pages,requested_bytes,store_calls,read_calls,write_calls";
    for (char l : letters)
        out.summary << ",n_" << l;
    out.summary << ",bytes_read,bytes_written,distinct_reads,repeated_reads,repeated_read_bytes,"
                   "store_wall_ns,store_cpu_ns,wall_ns,cpu_ns,verified,order\n";
    out.ops << "scenario,seq,letter,op,kind,key,offset,length,bytes,ok,repeated,wall_ns,cpu_ns\n";
}

// Verifies the trace against the wrapper's independent counters and the injected delay.
void
emit(const std::string &policy, const std::string &layout, const std::string &workload, int delay_ms,
     std::uint64_t pages, std::uint64_t requested, const trace_store_t &ts, std::int64_t wall,
     std::int64_t cpu)
{
    const auto                   &rec = ts.records();
    std::array<std::uint64_t, 14> cnt{};
    std::uint64_t reads = 0, writes = 0, bread = 0, bput = 0, repc = 0, repb = 0, distinct = 0;
    std::int64_t  swall = 0, scpu = 0;
    std::string   order;
    for (const auto &r : rec) {
        BCHECK(r.ok);
        const char l = letter(r);
        ++cnt.at(letters.find(l));
        order += l;
        if (is_read(r.op)) {
            ++reads;
            bread += r.bytes;
            (r.repeated ? repc : distinct)++;
            if (r.repeated)
                repb += r.bytes;
            BCHECK(delay_ms == 0 || r.wall_ns >= std::int64_t(delay_ms) * 1000000);
        }
        else {
            ++writes;
            bput += r.bytes;
        }
        swall += r.wall_ns;
        scpu += r.cpu_ns;
    }
    std::uint64_t calls = 0, moved = 0;
    for (int i = 0; i < 8; ++i) {
        calls += ts.calls[i];
        moved += ts.moved[i];
    }
    BCHECK(!rec.empty() && calls == rec.size() && moved == bread + bput);
    BCHECK(ts.delayed_calls == (delay_ms ? reads : 0));
    out.summary << out.trial << ',' << policy << ',' << layout << ',' << workload << ',' << delay_ms << ','
                << pages << ',' << requested << ',' << rec.size() << ',' << reads << ',' << writes;
    for (auto c : cnt)
        out.summary << ',' << c;
    out.summary << ',' << bread << ',' << bput << ',' << distinct << ',' << repc << ',' << repb << ','
                << swall << ',' << scpu << ',' << wall << ',' << cpu << ",1,"
                << (order.size() > 240 ? order.substr(0, 240) + "..." : order) << '\n';
    if (out.want_ops && delay_ms == 0) {
        const auto name = policy + '/' + layout + '/' + workload;
        for (const auto &r : rec)
            out.ops << name << ',' << r.seq << ',' << letter(r) << ',' << op_name(r.op) << ',' << r.kind
                    << ',' << r.key << ',' << r.offset << ',' << r.length << ',' << r.bytes << ',' << r.ok
                    << ',' << r.repeated << ',' << r.wall_ns << ',' << r.cpu_ns << '\n';
    }
}

bytes_t
contents(std::uint64_t number)
{
    bytes_t b(page, std::byte{0x35});
    for (unsigned i = 0; i < 8; ++i)
        b[i] = static_cast<std::byte>((number >> (8 * i)) & 255);
    return b;
}

bytes_t
export_image(object_store_t &store, const sha256_t &id)
{
    bytes_t image;
    auto    r = export_commit(store, id, {}, [&](std::span<const std::byte> part) -> result_t<void> {
        image.insert(image.end(), part.begin(), part.end());
        return {};
    });
    BCHECK(r);
    return image;
}

using expect_t = std::function<bytes_t(std::uint64_t)>;

// Cold session per call: open the pinned commit, read each page once or as listed, compare bytes.
void
read_workload(trace_store_t &ts, const std::string &policy, const std::string &layout,
              const std::string &workload, const sha256_t &commit, std::uint64_t eof,
              const std::vector<std::uint64_t> &pages, const expect_t &expect, int delay_ms)
{
    std::vector<bytes_t> got;
    std::uint64_t        requested = 0;
    for (auto p : pages) {
        got.emplace_back(expect(p).size(), std::byte{0xa5});
        requested += got.back().size();
    }
    ts.reset();
    ts.set_delay(std::chrono::milliseconds(delay_ms));
    const auto w0     = wall_now();
    const auto c0     = thread_cpu_ns();
    auto       opened = session_t::open_commit(ts, commit, {});
    BCHECK(opened);
    auto &s = **opened;
    BCHECK(s.set_eoa(eof));
    for (std::size_t i = 0; i < pages.size(); ++i)
        BCHECK(s.read(pages[i] * page, got[i]));
    const auto c1 = thread_cpu_ns();
    const auto w1 = wall_now();
    ts.set_delay({});
    for (std::size_t i = 0; i < pages.size(); ++i)
        BCHECK(got[i] == expect(pages[i]));
    emit(policy, layout, workload, delay_ms, pages.size(), requested, ts, w1 - w0, c1 - c0);
}

struct patterns_t {
    std::vector<std::uint64_t> cold, repeat, seq, rnd;
};

patterns_t
make_patterns(std::uint64_t first, const std::vector<std::uint64_t> &universe, std::vector<std::uint64_t> seq)
{
    patterns_t p;
    p.cold   = {first};
    p.repeat = std::vector<std::uint64_t>(16, first);
    p.seq    = std::move(seq);
    std::mt19937 rng(6402);
    for (int i = 0; i < 32; ++i)
        p.rnd.push_back(universe[rng() % universe.size()]);
    return p;
}

void
run_patterns(trace_store_t &ts, const std::string &policy, const std::string &layout, const sha256_t &commit,
             std::uint64_t eof, const patterns_t &p, const expect_t &expect, const std::vector<int> &delays)
{
    for (int d : delays) {
        read_workload(ts, policy, layout, "cold_4k", commit, eof, p.cold, expect, d);
        read_workload(ts, policy, layout, "repeat_4k_x16", commit, eof, p.repeat, expect, d);
        read_workload(ts, policy, layout, "sequential_4k_x32", commit, eof, p.seq, expect, d);
        read_workload(ts, policy, layout, "random_4k_x32", commit, eof, p.rnd, expect, d);
    }
}

struct fixture_t {
    fs::path                         root;
    std::unique_ptr<local_store_t>   store;
    std::unique_ptr<local_journal_t> journal;
    trace_store_t                    ts;
    map_policy_t                     policy;
    std::string                      name;

    fixture_t(const fs::path &r, map_policy_t pol)
        : root(r), store((fs::create_directories(r / "external"),
                          local_store_t::open({r / "lineage", r / "external"}).value())),
          journal((fs::create_directories(r / "journal"),
                   local_journal_t::open(r / "journal", {"bench", {1}}).value())),
          ts(*store), policy(pol), name(pol == map_policy_t::fixed ? "fixed" : "hybrid")
    {
    }
    engine_config_t
    config() const
    {
        return {.pack_target_bytes = pack_target, .map_policy = policy};
    }
};

// Build, fork, edit and history on the dense layout.
void
dense(const fs::path &dir, map_policy_t pol, const std::vector<int> &delays)
{
    fixture_t           f(dir / "dense", pol);
    const std::uint64_t eof = dense_pages * page;
    f.ts.reset();
    auto genesis = create_genesis(f.ts, *f.journal, {"main", 12, {}, {}});
    BCHECK(genesis.status == publish_status_t::published);

    bytes_t model;
    for (std::uint64_t p = 0; p < dense_pages; ++p) {
        auto c = contents(p);
        model.insert(model.end(), c.begin(), c.end());
    }
    f.ts.reset();
    auto t0 = wall_now(), c0 = thread_cpu_ns();
    auto w = session_t::open_branch_write(f.ts, *f.journal, "main", f.config()).value();
    BCHECK(w->set_eoa(eof));
    for (std::uint64_t p = 0; p < dense_pages; ++p)
        BCHECK(w->write(p * page, std::span<const std::byte>(model).subspan(p * page, page)));
    auto pub = w->publish();
    BCHECK(pub.status == publish_status_t::published);
    emit(f.name, "dense", "build_4MiB", 0, dense_pages, eof, f.ts, wall_now() - t0, thread_cpu_ns() - c0);
    w.reset();
    const auto base = pub.commit_id;
    BCHECK(export_image(*f.store, base) == model);

    auto expect = [&](std::uint64_t p) {
        return bytes_t(model.begin() + p * page, model.begin() + (p + 1) * page);
    };
    std::vector<std::uint64_t> all(dense_pages), seq;
    for (std::uint64_t p = 0; p < dense_pages; ++p)
        all[p] = p;
    for (std::uint64_t p = 240; p < 272; ++p) // Crosses the first pack boundary.
        seq.push_back(p);
    run_patterns(f.ts, f.name, "dense", base, eof, make_patterns(target, all, seq), expect, delays);

    // Fork: publish a second branch ref at the same commit.
    f.ts.reset();
    t0 = wall_now(), c0 = thread_cpu_ns();
    auto fk = fork_branch(f.ts, *f.journal, base, "fk");
    BCHECK(fk.status == publish_status_t::published && fk.commit_id == base);
    emit(f.name, "dense", "fork", 0, 0, 0, f.ts, wall_now() - t0, thread_cpu_ns() - c0);
    {
        auto r = session_t::open_branch_read(*f.store, "fk", {}).value();
        BCHECK(r->pinned_commit() == base && r->set_eoa(eof));
        bytes_t got(page);
        BCHECK(r->read(target * page, got) && got == expect(target));
    }

    // Edits of 1, 64 and 4096 bytes from the same parent, each on its own forked branch.
    for (std::uint64_t n : {1ULL, 64ULL, 4096ULL}) {
        const auto branch = "edit" + std::to_string(n);
        auto       f2     = fork_branch(*f.store, *f.journal, base, branch);
        BCHECK(f2.status == publish_status_t::published);
        const auto off = target * page + (n == page ? 0 : 100);
        bytes_t    patch(n, std::byte{0xa7});
        auto       expected = model;
        std::copy(patch.begin(), patch.end(), expected.begin() + off);
        f.ts.reset();
        t0 = wall_now(), c0 = thread_cpu_ns();
        auto we = session_t::open_branch_write(f.ts, *f.journal, branch, f.config()).value();
        BCHECK(we->set_eoa(eof) && we->write(off, patch));
        auto r = we->publish();
        BCHECK(r.status == publish_status_t::published);
        emit(f.name, "dense", "edit_" + std::to_string(n) + "B", 0, 1, n, f.ts, wall_now() - t0,
             thread_cpu_ns() - c0);
        we.reset();
        BCHECK(export_image(*f.store, r.commit_id) == expected);
        // The parent is unchanged.
        BCHECK(export_image(*f.store, base) == model);
        auto e = [&](std::uint64_t p) {
            return bytes_t(expected.begin() + p * page, expected.begin() + (p + 1) * page);
        };
        read_workload(f.ts, f.name, "dense", "cold_after_edit_" + std::to_string(n) + "B", r.commit_id, eof,
                      {target}, e, 0);
    }

    // History depth: D successive one byte edits, then a cold read at the tip.
    for (unsigned depth : {1u, 16u, 64u}) {
        const auto branch = "hist" + std::to_string(depth);
        BCHECK(fork_branch(*f.store, *f.journal, base, branch).status == publish_status_t::published);
        auto          expected  = model;
        sha256_t      tip       = base;
        std::uint64_t last_page = 0;
        for (unsigned i = 0; i < depth; ++i) {
            last_page      = (i * 37ULL) % dense_pages;
            const auto off = last_page * page + 5;
            expected[off]  = static_cast<std::byte>(i + 1);
            f.ts.reset();
            t0 = wall_now(), c0 = thread_cpu_ns();
            auto wh = session_t::open_branch_write(f.ts, *f.journal, branch, f.config()).value();
            BCHECK(wh->set_eoa(eof) && wh->write(off, std::span<const std::byte>(&expected[off], 1)));
            auto r = wh->publish();
            BCHECK(r.status == publish_status_t::published);
            tip = r.commit_id;
            if (i + 1 == depth)
                emit(f.name, "dense", "history_edit_depth" + std::to_string(depth), 0, 1, 1, f.ts,
                     wall_now() - t0, thread_cpu_ns() - c0);
        }
        BCHECK(export_image(*f.store, tip) == expected);
        auto e = [&](std::uint64_t p) {
            return bytes_t(expected.begin() + p * page, expected.begin() + (p + 1) * page);
        };
        read_workload(f.ts, f.name, "dense", "history_tip_cold_depth" + std::to_string(depth), tip, eof,
                      {last_page}, e, 0);
        auto o = [&](std::uint64_t p) {
            return bytes_t(model.begin() + p * page, model.begin() + (p + 1) * page);
        };
        read_workload(f.ts, f.name, "dense", "history_root_cold_depth" + std::to_string(depth), base, eof,
                      {last_page}, o, 0);
    }
}

void
sparse(const fs::path &dir, map_policy_t pol, const std::vector<int> &delays)
{
    fixture_t                        f(dir / "sparse", pol);
    const std::vector<std::uint64_t> keys{target, (1ULL << 16) + target, (1ULL << 24) + target,
                                          (1ULL << 28) - 1};
    const std::vector<std::uint64_t> holes{target + 1, (1ULL << 16) + target + 1, (1ULL << 24) + target + 1,
                                           (1ULL << 28) - 2};
    const std::uint64_t              eof = (keys.back() + 1) * page;
    BCHECK(create_genesis(f.ts, *f.journal, {"main", 12, {}, {}}).status == publish_status_t::published);
    f.ts.reset();
    auto t0 = wall_now(), c0 = thread_cpu_ns();
    auto w = session_t::open_branch_write(f.ts, *f.journal, "main", f.config()).value();
    BCHECK(w->set_eoa(eof));
    for (auto p : keys)
        BCHECK(w->write(p * page, contents(p)));
    auto pub = w->publish();
    BCHECK(pub.status == publish_status_t::published);
    emit(f.name, "sparse", "build_4_pages", 0, keys.size(), keys.size() * page, f.ts, wall_now() - t0,
         thread_cpu_ns() - c0);
    w.reset();
    std::set<std::uint64_t> present(keys.begin(), keys.end());
    auto expect = [&](std::uint64_t p) { return present.contains(p) ? contents(p) : bytes_t(page); };
    std::vector<std::uint64_t> universe = keys, seq;
    universe.insert(universe.end(), holes.begin(), holes.end());
    for (auto p = keys[1]; p < keys[1] + 32; ++p)
        seq.push_back(p);
    run_patterns(f.ts, f.name, "sparse", pub.commit_id, eof, make_patterns(keys[1], universe, seq), expect,
                 delays);
}

void
onion_generated(const fs::path &dir, onion_fixtures::layout_t layout, const char *label, map_policy_t pol,
                const std::vector<int> &delays)
{
    fixture_t  f(dir / label, pol);
    const auto fix = onion_fixtures::make_hdf5(layout);
    {
        std::ofstream o(f.root / "external" / "source.h5.onion", std::ios::binary);
        o.write(reinterpret_cast<const char *>(fix.sidecar.data()), fix.sidecar.size());
        BCHECK(o.good());
    }
    onion_import_spec_t spec{
        {"source.h5.onion", {}, fix.sidecar.size(), {}}, {}, 1, "bench", base_verify_t::off, pol};
    f.ts.reset();
    auto t0 = wall_now(), c0 = thread_cpu_ns();
    auto id = import_onion(f.ts, spec);
    BCHECK(id);
    emit(f.name, label, "onion_import", 0, 0, fix.sidecar.size(), f.ts, wall_now() - t0,
         thread_cpu_ns() - c0);
    BCHECK(export_image(*f.store, *id) == fix.expected);
    auto expect = [&](std::uint64_t p) {
        return bytes_t(fix.expected.begin() + p * page,
                       fix.expected.begin() + std::min<std::uint64_t>((p + 1) * page, fix.expected.size()));
    };
    const std::uint64_t        n = (fix.expected.size() + page - 1) / page;
    std::vector<std::uint64_t> all(n), seq;
    for (std::uint64_t p = 0; p < n; ++p)
        all[p] = p;
    for (std::uint64_t p = 0; p < std::min<std::uint64_t>(32, n); ++p)
        seq.push_back(p);
    run_patterns(f.ts, f.name, label, *id, fix.expected.size(),
                 make_patterns(std::min<std::uint64_t>(target, n - 1), all, seq), expect, delays);
}

// The pinned stock fixture carries revisions 1..6: import each, then read its first pages.
void
onion_history(const fs::path &dir, map_policy_t pol)
{
    fixture_t      f(dir / "onion_pinned", pol);
    const fs::path src = fs::path(ONION_FIXTURE_DIR) / "tst_onion_objs.h5";
    fs::copy_file(src, f.root / "external" / "tst_onion_objs.h5");
    fs::copy_file(src.string() + ".onion", f.root / "external" / "tst_onion_objs.h5.onion");
    // Independent revision oracles from test_onion_import.
    constexpr std::array hashes{"fbdf0486bd68aceeddd29356a5efde8dd5ad6c3c6316521ee04404afeb770c4d",
                                "a455fc85f4ac6065bcca9f92169de59258b06e2d17bdc0a065160ef85ce813bb",
                                "1c668bba044212d39e7b2aaeb05cb27db68611492e5b1f657422529122519800",
                                "feebe144ad9d0adc9c605059ac97e65800aa885763bb2b43fc1663b1713d146b",
                                "e448b17a920eaaaae1cfcf4b679628cec1395ad91ccc2f77229a8abf3817813e",
                                "45db46267d34d574626629570ac9a17dbaa1133647a97992e879917c3cf9609d",
                                "f73b8dbe1be450faa9d823f9ef729a6bb03fb91abe91987921e14c3e376c200e"};
    const auto           base_hash = parse_hex64(hashes[0]).value();
    const auto           side_hash =
        parse_hex64("c9ca24b7fe57639d32667f4f465e976028b79246b4759ea60ef2e10877a0a957").value();
    std::ifstream in(src, std::ios::binary);
    bytes_t       base(6064);
    in.read(reinterpret_cast<char *>(base.data()), base.size());
    BCHECK(in.good());
    for (std::uint64_t rev = 0; rev <= 6; ++rev) {
        onion_import_spec_t spec{{"tst_onion_objs.h5.onion", {}, 24995, side_hash},
                                 commit_base_binding_t{"tst_onion_objs.h5", {}, 6064, base_hash},
                                 rev,
                                 "bench",
                                 base_verify_t::off,
                                 pol};
        f.ts.reset();
        auto t0 = wall_now(), c0 = thread_cpu_ns();
        auto id = import_onion(f.ts, spec);
        BCHECK(id);
        emit(f.name, "onion_pinned", "import_rev" + std::to_string(rev), 0, 0, 24995, f.ts, wall_now() - t0,
             thread_cpu_ns() - c0);
        const auto image = export_image(*f.store, *id);
        if (rev == 0)
            BCHECK(image == base); // Revision zero is the canonical file.
        BCHECK(image.size() >= 6064 && sha256_hex(image).value() == hashes[rev]);
        auto expect = [&](std::uint64_t p) {
            return bytes_t(image.begin() + p * page,
                           image.begin() + std::min<std::uint64_t>((p + 1) * page, image.size()));
        };
        read_workload(f.ts, f.name, "onion_pinned", "cold_4k_rev" + std::to_string(rev), *id, image.size(),
                      {0}, expect, 0);
        read_workload(f.ts, f.name, "onion_pinned", "sequential_4k_rev" + std::to_string(rev), *id,
                      image.size(), {0, 1}, expect, 0);
    }
}

} // namespace

int
main(int argc, char **argv)
try {
    BCHECK(argc == 2);
    int trials = 3;
    if (auto t = std::getenv("OBJSTORE_TRIALS")) {
        auto r = std::from_chars(t, t + std::string_view(t).size(), trials);
        BCHECK(r.ec == std::errc{} && *r.ptr == '\0' && trials > 0);
    }
    const char *mode  = std::getenv("OBJSTORE_QUICK");
    const bool  quick = mode && std::string_view(mode) == "1";
    fs::create_directories(argv[1]);
    out.summary.open(fs::path(argv[1]) / "summary.csv");
    out.ops.open(fs::path(argv[1]) / "ops.csv");
    header();
    const char *tmp     = std::getenv("TMPDIR");
    std::string pattern = std::string(tmp && *tmp ? tmp : "/tmp") + "/objstore_m64_XXXXXX";
    BCHECK(mkdtemp(pattern.data()));
    struct cleanup_t {
        fs::path path;
        ~cleanup_t()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } cleanup{pattern};
    const auto &scratch = cleanup.path;
    for (int trial = 1; trial <= trials; ++trial) {
        out.trial    = trial;
        out.want_ops = trial == 1;
        // Injected delays only in the first trial; later trials repeat the undelayed workloads.
        const std::vector<int> delays = trial > 1 ? std::vector<int>{0}
                                        : quick   ? std::vector<int>{0, 1}
                                                  : std::vector<int>{0, 1, 5, 10};
        for (auto pol : {map_policy_t::fixed, map_policy_t::hybrid}) {
            const auto dir = scratch / std::to_string(trial) / (pol == map_policy_t::fixed ? "f" : "h");
            dense(dir, pol, delays);
            sparse(dir, pol, delays);
            onion_generated(dir, onion_fixtures::layout_t::adjacent, "onion_adjacent", pol, delays);
            onion_generated(dir, onion_fixtures::layout_t::scattered, "onion_scattered", pol, delays);
            onion_history(dir, pol);
        }
        fs::remove_all(scratch / std::to_string(trial));
    }
    out.ops.close();
    out.summary.close();
    BCHECK(out.summary.good() && out.ops.good());
    return 0;
}
catch (const std::exception &e) {
    std::cerr << "bench_store_trace failed: " << e.what() << '\n';
    return 1;
}
