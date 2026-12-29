// Engine-level WRITER control for sibling node HEAD publication, offline loopback only.
//
// This is NOT an HDF5 data benchmark. No HDF5 file, dataset or VFD call is made; the engine session
// API writes deterministic pages directly. The HDF5 library is linked only because the shared
// objperf_jsonl.hpp serializer reports its version in the metadata block.
//
// Setup is the one of tests/store/test_store_s3_sibling_heads.cpp: s3_ref_emulator_t on 127.0.0.1,
// s3_slot_store_t::loopback, create_genesis, fork_branch, then open_branch_write. Each run writes
// the same disjoint pages into `leaves` sibling leaf nodes (leaf l covers pages 256*l..256*l+255),
// flushes and publishes once. The two arms differ ONLY in live_write_config_t::concurrent_sibling_heads:
//   A = serial     (false)
//   B = concurrent (true)
// and are run by the same binary in ABBA order. The client HTTP sink is installed identically in
// both arms and is worker-safe (atomics only), so it never forces the serial fallback.
//
// Evidence per run: client-side exchanges from the CRT sink and, independently, the emulator log
// for the same window. Both are verified to agree. After publication the pinned commit is opened
// and every written page is compared with its deterministic content.
#ifndef OBJSTORE_LIVE_S3_SLOTS
#error                                                                                                       \
    "objperf_slots needs OBJSTORE_LIVE_S3_SLOTS (s3_slot_store_t) and the OBJSTORE_LIVE_S3_WRITE test transport"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "../tools/objperf_jsonl.hpp"
#include "objstore/engine.hpp"
#include "objstore/publication_journal.hpp"
#include "s3_ref_emulator.hpp"
#include "s3_slot_store.hpp"
#include "store_test_common.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using m7_s3::live_write_config_t;
using m7_s3::slot_access_t;
using steady = std::chrono::steady_clock;

constexpr std::uint64_t    k_leaf_pages = 256; // Pages per radix leaf at the default geometry.
constexpr std::string_view k_schema     = "objperf.engine_slots";

enum class arm_t { serial, concurrent };

const char *
arm_name(arm_t a)
{
    return a == arm_t::serial ? "serial" : "concurrent";
}

double
since(steady::time_point t)
{
    return std::chrono::duration<double>(steady::now() - t).count();
}

// ---- deterministic page content ------------------------------------------------------------------

std::uint64_t
mix(std::uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

std::vector<std::byte>
page_bytes(std::uint64_t page, std::size_t size)
{
    std::vector<std::byte> out(size);
    for (std::size_t i = 0; i < size; i += 8) {
        const auto v = mix(page * 0x100000001b3ull + i / 8 + 1);
        for (std::size_t k = 0; k < 8 && i + k < size; ++k)
            out[i + k] = std::byte(v >> (8 * k));
    }
    return out;
}

// Written pages: pages_per_leaf consecutive pages at the start of every leaf. Disjoint across leaves.
std::vector<std::uint64_t>
written_pages(unsigned leaves, unsigned pages_per_leaf)
{
    std::vector<std::uint64_t> pages;
    for (unsigned l = 0; l < leaves; ++l)
        for (unsigned j = 0; j < pages_per_leaf; ++j)
            pages.push_back(l * k_leaf_pages + j);
    return pages;
}

// ---- worker-safe client HTTP sink ----------------------------------------------------------------

struct client_sink_t {
    static constexpr std::size_t              n = 3; // head, get, put
    std::array<std::atomic<std::uint64_t>, n> calls{}, ok{}, req_bytes{}, resp_bytes{};
    std::atomic<std::uint64_t>                s2xx{}, s4xx{}, s5xx{}, s_other{}, ranged{};
    std::atomic<std::uint64_t>                acquire_ns{}, ttfb_ns{}, stream_ns{};
    std::atomic<unsigned> inflight{}, max_inflight{}, inflight_head{}, max_inflight_head{};

    static void
    raise(std::atomic<unsigned> &max, unsigned v) noexcept
    {
        unsigned cur = max.load();
        while (cur < v && !max.compare_exchange_weak(cur, v)) {
        }
    }
    static std::size_t
    idx(m7_s3::http_method_t m) noexcept
    {
        return m == m7_s3::http_method_t::head ? 0 : m == m7_s3::http_method_t::get ? 1 : 2;
    }
    static bool
    admit(m7_s3::http_method_t m, void *user) noexcept
    {
        auto &s = *static_cast<client_sink_t *>(user);
        raise(s.max_inflight, ++s.inflight);
        if (m == m7_s3::http_method_t::head)
            raise(s.max_inflight_head, ++s.inflight_head);
        return true;
    }
    static void
    record(const m7_s3::http_exchange_t &e, void *user) noexcept
    {
        auto      &s = *static_cast<client_sink_t *>(user);
        const auto i = idx(e.method);
        ++s.calls[i];
        s.ok[i] += e.ok ? 1 : 0;
        s.req_bytes[i] += e.request_body_bytes;
        s.resp_bytes[i] += e.response_body_bytes;
        (e.status >= 200 && e.status < 300   ? s.s2xx
         : e.status >= 400 && e.status < 500 ? s.s4xx
         : e.status >= 500 && e.status < 600 ? s.s5xx
                                             : s.s_other)++;
        s.ranged += e.ranged ? 1 : 0;
        s.acquire_ns += e.acquire_ns;
        s.ttfb_ns += e.ttfb_ns;
        s.stream_ns += e.stream_ns;
        if (e.method == m7_s3::http_method_t::head)
            --s.inflight_head;
        --s.inflight;
    }
    m7_s3::http_sink_t
    binding()
    {
        m7_s3::http_sink_t b{};
        b.admit            = &client_sink_t::admit;
        b.record           = &client_sink_t::record;
        b.user             = this;
        b.concurrent_heads = true; // admit/record are atomic; one helper thread may issue the 2nd HEAD.
        return b;
    }
    std::uint64_t
    total_calls() const
    {
        return calls[0] + calls[1] + calls[2];
    }
};

struct scoped_sink_t {
    m7_s3::http_sink_t previous;
    explicit scoped_sink_t(client_sink_t &s) : previous(m7_s3::set_http_sink(s.binding()))
    {
    }
    ~scoped_sink_t()
    {
        m7_s3::set_http_sink(previous);
    }
};

// ---- emulator log summary -----------------------------------------------------------------------

struct server_summary_t {
    std::map<std::string, std::uint64_t> by_class; // "<METHOD> <class>" -> count
    std::uint64_t                        head = 0, get = 0, put = 0, req_bytes = 0, resp_bytes = 0;
    std::uint64_t                        put_req_bytes = 0, non2xx = 0, slot_probe_404 = 0;
    std::set<std::string>                node_keys; // Relative keys of node PUTs.
    std::uint64_t                        node_puts = 0, pack_puts = 0, commit_puts = 0, slot_puts = 0;
    std::uint64_t                        pack_put_bytes = 0, node_put_bytes = 0, commit_put_bytes = 0;
};

std::string
key_class(std::string_view rel)
{
    for (const char *c : {"lineage/nodes/", "lineage/packs/", "lineage/commits/", "lineage/slots/"})
        if (rel.starts_with(c))
            return std::string(c).substr(8, std::strlen(c) - 9); // nodes, packs, commits, slots
    return rel == "_reserved" ? "marker" : rel == "_contract" ? "contract" : "other";
}

server_summary_t
summarize_server(const std::vector<s3_ref_emulator_t::observed_t> &log, std::size_t from, std::size_t to,
                 const std::string &run_prefix)
{
    server_summary_t s;
    for (std::size_t i = from; i < to; ++i) {
        const auto      &o = log[i];
        std::string_view rel(o.key);
        if (rel.starts_with(run_prefix))
            rel.remove_prefix(run_prefix.size());
        else
            rel = {};
        const auto cls = key_class(rel);
        ++s.by_class[o.method + " " + cls];
        (o.method == "HEAD" ? s.head : o.method == "GET" ? s.get : s.put)++;
        s.req_bytes += o.body_bytes;
        s.resp_bytes += o.response_body_bytes;
        if (o.status < 200 || o.status >= 300) {
            ++s.non2xx;
            if (!(o.method == "GET" && cls == "slots" && o.status == 404))
                std::fprintf(stderr, "objperf_slots: unexpected %s %s -> %d\n", o.method.c_str(),
                             o.key.c_str(), o.status);
            else
                ++s.slot_probe_404;
        }
        if (o.method != "PUT")
            continue;
        s.put_req_bytes += o.body_bytes;
        if (cls == "nodes") {
            ++s.node_puts;
            s.node_put_bytes += o.body_bytes;
            s.node_keys.insert(std::string(rel));
        }
        else if (cls == "packs") {
            ++s.pack_puts;
            s.pack_put_bytes += o.body_bytes;
        }
        else if (cls == "commits") {
            ++s.commit_puts;
            s.commit_put_bytes += o.body_bytes;
        }
        else if (cls == "slots")
            ++s.slot_puts;
    }
    return s;
}

// ---- one run -------------------------------------------------------------------------------------

struct config_t {
    unsigned leaves = 2, pages_per_leaf = 8, rounds = 2, warmup = 1;
};

struct run_result_t {
    arm_t                        arm{};
    bool                         warmup = false;
    unsigned                     round = 0, position = 0;
    objperf::timers_t            timers;
    double                       total_s       = 0;
    std::uint64_t                logical_bytes = 0, eoa = 0, eof = 0, page_size = 0;
    std::uint64_t                client_total = 0;
    server_summary_t             server;
    std::array<std::uint64_t, 3> c_calls{}, c_req{}, c_resp{};
    std::uint64_t c_acquire_ns = 0, c_ttfb_ns = 0, c_stream_ns = 0, c_5xx = 0, c_4xx = 0, c_ranged = 0;
    unsigned      max_inflight = 0, max_inflight_head = 0;
    std::string   commit_hex;
    bool          client_matches_server = false, contents_ok = false, hole_ok = false;
    bool          ref_moved = false, published = false, tip_ok = false;
    std::uint64_t verify_pages = 0, verify_requests = 0;
};

run_result_t
run_once(const config_t &cfg, arm_t arm)
{
    run_result_t r;
    r.arm = arm;

    s3_ref_emulator_t   server;
    live_write_config_t run{"bucket", "us-east-1",
                            "experiments/publish/" +
                                std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::system_clock::now().time_since_epoch())
                                                   .count()),
                            true, server.port};
    run.concurrent_sibling_heads = arm == arm_t::concurrent;
    server.run_prefix            = run.prefix + "/";
    server.slots = server.mixed = true;
    server.tokens               = s3_ref_emulator_t::tokens_t::content;
    server.slot_contract = "M8.3/create-only/retained/no-lifecycle/loopback:" + std::to_string(server.port) +
                           "/us-east-1/bucket/" + run.prefix;
    server.start();

    scratch_dir_t dir{"objperf-slots", false};
    const auto    identity = format_hex32(mint_id128().value());
    const auto    lineage  = parse_hex32(identity).value();
    auto          store    = s3_slot_store_t::loopback(run, slot_access_t::provision, identity);
    CHECK(store);
    const journal_binding_t binding{m7_s3::slot_namespace(run), lineage};
    auto journal = local_journal_t::open(dir.lineage_root().parent_path(), binding).value();

    // Untimed setup: genesis and a forked branch whose head is then moved by the measured publish.
    genesis_spec_t spec;
    spec.branch  = "main";
    const auto g = create_genesis(*store, *journal, spec);
    CHECK(g.status == publish_status_t::published);
    const std::string branch = "side";
    CHECK(fork_branch(*store, *journal, g.commit_id, branch).status == publish_status_t::published);
    const auto head_before = store->get_ref(branch).value().version_token;

    std::size_t log_start = 0;
    {
        std::lock_guard g2(server.mu);
        log_start = server.log.size();
    }

    const auto       pages = written_pages(cfg.leaves, cfg.pages_per_leaf);
    client_sink_t    sink;
    publish_result_t pub;
    {
        scoped_sink_t bound(sink);
        const auto    t_all  = steady::now();
        auto          t      = steady::now();
        auto          opened = session_t::open_branch_write(*store, *journal, branch, {});
        CHECK(opened);
        r.timers.open = since(t);
        auto &s       = **opened;
        r.page_size   = s.page_size();
        CHECK(s.set_eoa((pages.back() + 1) * r.page_size));

        // Page contents are generated outside the timed section.
        std::vector<std::vector<std::byte>> content;
        content.reserve(pages.size());
        for (auto p : pages)
            content.push_back(page_bytes(p, r.page_size));

        t = steady::now();
        for (std::size_t i = 0; i < pages.size(); ++i)
            CHECK(s.write(pages[i] * r.page_size, content[i]));
        r.timers.write = since(t);

        t = steady::now();
        CHECK(s.flush());
        r.timers.close = since(t); // Flush is this control's close phase.

        t                = steady::now();
        pub              = s.publish();
        r.timers.publish = since(t);
        r.eoa            = s.eoa();
        r.eof            = s.eof();

        t = steady::now();
        opened->reset();
        r.timers.free = since(t);
        r.total_s     = since(t_all);
    }
    r.published     = pub.status == publish_status_t::published;
    r.logical_bytes = pages.size() * r.page_size;
    r.commit_hex    = format_hex64(pub.commit_id);

    std::size_t                                log_end = 0;
    std::vector<s3_ref_emulator_t::observed_t> window;
    {
        std::lock_guard g2(server.mu);
        log_end = server.log.size();
        window.assign(server.log.begin() + static_cast<std::ptrdiff_t>(log_start), server.log.end());
    }
    r.server = summarize_server(window, 0, window.size(), server.run_prefix);

    for (std::size_t i = 0; i < 3; ++i) {
        r.c_calls[i] = sink.calls[i];
        r.c_req[i]   = sink.req_bytes[i];
        r.c_resp[i]  = sink.resp_bytes[i];
    }
    r.client_total          = sink.total_calls();
    r.c_acquire_ns          = sink.acquire_ns;
    r.c_ttfb_ns             = sink.ttfb_ns;
    r.c_stream_ns           = sink.stream_ns;
    r.c_4xx                 = sink.s4xx;
    r.c_5xx                 = sink.s5xx;
    r.c_ranged              = sink.ranged;
    r.max_inflight          = sink.max_inflight;
    r.max_inflight_head     = sink.max_inflight_head;
    r.client_matches_server = sink.inflight == 0 && r.c_calls[0] == r.server.head &&
                              r.c_calls[1] == r.server.get && r.c_calls[2] == r.server.put &&
                              r.c_req[2] == r.server.put_req_bytes;

    // ---- verification, outside the measured window and its counters ------------------------------
    r.tip_ok                = pub.head.tip_commit_id == pub.commit_id;
    r.ref_moved             = store->get_ref(branch).value().version_token != head_before;
    std::size_t verify_from = 0;
    {
        std::lock_guard g2(server.mu);
        verify_from = server.log.size();
    }
    r.contents_ok = r.published;
    r.hole_ok     = r.published;
    if (r.published) {
        auto reader = session_t::open_commit(*store, pub.commit_id, {});
        CHECK(reader);
        auto &rs = **reader;
        // Exact identity: the reader is pinned to the published commit, reports the writer's eof, and is
        // given the writer's eoa (a reader's range checks use the eoa it is told; it starts at zero).
        CHECK(rs.pinned_commit() == pub.commit_id);
        CHECK(rs.page_size() == r.page_size);
        CHECK(rs.eof() == r.eof);
        CHECK(rs.set_eoa(r.eoa));
        CHECK(rs.eoa() == r.eoa);
        std::vector<std::byte> got(rs.page_size());
        for (auto p : pages) {
            const auto want = page_bytes(p, rs.page_size());
            const auto rd   = rs.read(p * rs.page_size(), got);
            if (!rd || got != want) {
                if (r.contents_ok)
                    std::fprintf(stderr, "objperf_slots: page %llu %s\n", (unsigned long long)p,
                                 rd ? "differs" : rd.error().message.c_str());
                r.contents_ok = false;
            }
            ++r.verify_pages;
        }
        // The first page after the written run of every leaf was never written and must read as zeros.
        if (cfg.pages_per_leaf < k_leaf_pages) {
            std::vector<std::byte> zero(rs.page_size());
            for (unsigned l = 0; l < cfg.leaves; ++l) {
                const auto hole = l * k_leaf_pages + cfg.pages_per_leaf;
                if ((hole + 1) * rs.page_size() > r.eoa) // Past the last written page: outside eoa.
                    continue;
                const auto rd = rs.read(hole * rs.page_size(), got);
                if (!rd || got != zero) {
                    std::fprintf(stderr, "objperf_slots: hole page %llu %s\n", (unsigned long long)hole,
                                 rd ? "not zero" : rd.error().message.c_str());
                    r.hole_ok = false;
                }
            }
        }
    }
    {
        std::lock_guard g2(server.mu);
        r.verify_requests = server.log.size() - verify_from;
    }
    (void)log_end;
    server.stop();
    CHECK(!server.violations && !server.signed_requests);
    return r;
}

// ---- output --------------------------------------------------------------------------------------

void
emit(objperf::json_t &j)
{
    j.end_object();
    std::fwrite(j.text().data(), 1, j.text().size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

objperf::json_t
record(const char *kind, const std::string &run_id)
{
    objperf::json_t j;
    j.begin_object()
        .str("schema", k_schema)
        .u64("schema_version", 1)
        .str("record", kind)
        .str("run_id", run_id);
    return j;
}

void
put_server(objperf::json_t &j, const server_summary_t &s)
{
    j.begin_object("server")
        .u64("head", s.head)
        .u64("get", s.get)
        .u64("put", s.put)
        .u64("requests", s.head + s.get + s.put)
        .u64("request_body_bytes", s.req_bytes)
        .u64("response_body_bytes", s.resp_bytes)
        .u64("non_2xx", s.non2xx)
        .u64("node_puts", s.node_puts)
        .u64("pack_puts", s.pack_puts)
        .u64("commit_puts", s.commit_puts)
        .u64("slot_puts", s.slot_puts)
        .u64("node_put_bytes", s.node_put_bytes)
        .u64("pack_put_bytes", s.pack_put_bytes)
        .u64("commit_put_bytes", s.commit_put_bytes)
        .begin_object("by_class");
    for (const auto &[k, v] : s.by_class)
        j.u64(k.c_str(), v);
    j.end_object().end_object();
}

void
put_client(objperf::json_t &j, const run_result_t &r)
{
    j.begin_object("client")
        .u64("head", r.c_calls[0])
        .u64("get", r.c_calls[1])
        .u64("put", r.c_calls[2])
        .u64("requests", r.client_total)
        .u64("put_request_body_bytes", r.c_req[2])
        .u64("response_body_bytes", r.c_resp[0] + r.c_resp[1] + r.c_resp[2])
        .u64("status_4xx", r.c_4xx)
        .u64("status_5xx", r.c_5xx)
        .u64("ranged", r.c_ranged)
        .u64("acquire_ns", r.c_acquire_ns)
        .u64("ttfb_ns", r.c_ttfb_ns)
        .u64("stream_ns", r.c_stream_ns)
        .u64("max_inflight", r.max_inflight)
        .u64("max_inflight_head", r.max_inflight_head)
        .end_object();
}

void
emit_sample(const std::string &run_id, const run_result_t &r)
{
    auto j = record("sample", run_id);
    j.str("arm", arm_name(r.arm))
        .boolean("warmup", r.warmup)
        .u64("round", r.round)
        .u64("position", r.position)
        .boolean("concurrent_sibling_heads", r.arm == arm_t::concurrent);
    objperf::put_timers(j, r.timers);
    j.num("total_s", r.total_s);
    objperf::counters_t c;
    c.logical_bytes = static_cast<std::int64_t>(r.logical_bytes);
    c.eoa_bytes     = static_cast<std::int64_t>(r.eoa);
    c.eof_bytes     = static_cast<std::int64_t>(r.eof);
    // Observed by the worker-safe client sink in this tool, unlike objperf proper.
    c.requests      = static_cast<std::int64_t>(r.client_total);
    c.bytes_read    = static_cast<std::int64_t>(r.c_resp[0] + r.c_resp[1] + r.c_resp[2]);
    c.bytes_written = static_cast<std::int64_t>(r.c_req[2]);
    objperf::put_counters(j, c);
    put_client(j, r);
    put_server(j, r.server);
    j.str("commit", r.commit_hex)
        .boolean("published", r.published)
        .boolean("ref_moved", r.ref_moved)
        .boolean("tip_is_commit", r.tip_ok)
        .boolean("client_matches_server", r.client_matches_server)
        .boolean("contents_ok", r.contents_ok)
        .boolean("hole_ok", r.hole_ok)
        .u64("verify_pages", r.verify_pages)
        .u64("verify_requests_untimed", r.verify_requests);
    emit(j);
}

double
median(std::vector<double> v)
{
    if (v.empty())
        return std::nan("");
    std::sort(v.begin(), v.end());
    const auto n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

unsigned
parse_uint(std::string_view arg, std::string_view name, unsigned lo, unsigned hi)
{
    char      *end = nullptr;
    const auto s   = std::string(arg.substr(name.size()));
    const auto v   = std::strtoul(s.c_str(), &end, 10);
    if (s.empty() || *end || v < lo || v > hi) {
        std::fprintf(stderr, "objperf_slots: %.*s needs an integer in [%u,%u]\n", int(name.size() - 1),
                     name.data(), lo, hi);
        std::exit(2);
    }
    return static_cast<unsigned>(v);
}
} // namespace

int
main(int argc, char **argv)
{
    config_t cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a.starts_with("--leaves="))
            cfg.leaves = parse_uint(a, "--leaves=", 2, 64);
        else if (a.starts_with("--pages="))
            cfg.pages_per_leaf = parse_uint(a, "--pages=", 1, k_leaf_pages);
        else if (a.starts_with("--rounds="))
            cfg.rounds = parse_uint(a, "--rounds=", 1, 1000);
        else if (a.starts_with("--warmup="))
            cfg.warmup = parse_uint(a, "--warmup=", 0, 100);
        else {
            std::fprintf(
                stderr,
                "usage: objperf_slots [--leaves=N>=2] [--pages=1..256 per leaf] [--rounds=R ABBA rounds] "
                "[--warmup=W unmeasured A,B pairs]\n"
                "Engine-level loopback WRITER control. Offline only, no HDF5 data. JSON Lines on stdout.\n");
            return a == "--help" ? 0 : 2;
        }
    }

    return objstore_test::run_test_main([&] {
        const auto run_id = objperf::make_run_id();
        {
            auto j = record("run", run_id);
            j.str("level", "engine")
                .boolean("hdf5_data", false)
                .str("label", "engine-level loopback WRITER control, not an HDF5 benchmark")
                .str("arms",
                     "A=serial (concurrent_sibling_heads=false), B=concurrent (true); same binary, same sink")
                .str("order", "ABBA per round")
                .u64("leaves", cfg.leaves)
                .u64("pages_per_leaf", cfg.pages_per_leaf)
                .u64("leaf_pages", k_leaf_pages)
                .u64("rounds", cfg.rounds)
                .u64("warmup_pairs", cfg.warmup)
                .str("counters_note", "counters.requests/bytes_* come from the client sink in this tool; "
                                      "objperf proper reports them as null")
                .str("timers_note", "close is flush(); decide is not used; verification reads are untimed");
            objperf::put_metadata(j, argc, argv);
            emit(j);
        }

        struct pin_t {
            std::set<std::string> node_keys;
            std::uint64_t         node = 0, pack = 0, commit = 0, slot = 0, put_bytes = 0, requests = 0;
            std::uint64_t         head = 0, get = 0, put = 0, pack_bytes = 0;
            std::map<std::string, std::uint64_t> classes;
        };
        std::optional<pin_t>      pin;
        std::vector<run_result_t> runs;
        bool                      ok = true;

        auto check_run = [&](run_result_t &r) {
            const auto &s    = r.server;
            bool        good = r.published && r.ref_moved && r.tip_ok && r.contents_ok && r.hole_ok &&
                        r.client_matches_server && s.non2xx == s.slot_probe_404 &&
                        r.c_4xx == s.slot_probe_404 && r.c_5xx == 0 && s.node_puts == cfg.leaves + 1u &&
                        s.commit_puts >= 1 && s.slot_puts >= 1 &&
                        r.logical_bytes == std::uint64_t(cfg.leaves) * cfg.pages_per_leaf * r.page_size;
            // Only 404s on slot GETs (create-only probes of absent slots) are accepted as non-2xx.
            // Every run must do the identical work: same node keys, same per-class request counts and bytes.
            // The first run (a warm-up when present) pins the expectation.
            if (!pin) {
                pin = pin_t{s.node_keys,
                            s.node_puts,
                            s.pack_puts,
                            s.commit_puts,
                            s.slot_puts,
                            s.put_req_bytes,
                            s.head + s.get + s.put,
                            s.head,
                            s.get,
                            s.put,
                            s.pack_put_bytes,
                            s.by_class};
            }
            else {
                good = good && s.node_keys == pin->node_keys && s.node_puts == pin->node &&
                       s.pack_puts == pin->pack && s.commit_puts == pin->commit && s.slot_puts == pin->slot &&
                       s.put_req_bytes == pin->put_bytes && s.head + s.get + s.put == pin->requests &&
                       s.by_class == pin->classes;
            }
            if (!good)
                ok = false;
            return good;
        };

        auto go = [&](arm_t arm, bool warm, unsigned round, unsigned pos) {
            auto r          = run_once(cfg, arm);
            r.warmup        = warm;
            r.round         = round;
            r.position      = pos;
            const bool good = check_run(r);
            emit_sample(run_id, r);
            if (!good)
                std::fprintf(stderr, "objperf_slots: run %s round %u pos %u FAILED verification\n",
                             arm_name(arm), round, pos);
            runs.push_back(std::move(r));
        };

        for (unsigned w = 0; w < cfg.warmup; ++w) {
            go(arm_t::serial, true, 0, 0);
            go(arm_t::concurrent, true, 0, 1);
        }
        for (unsigned round = 1; round <= cfg.rounds; ++round) {
            unsigned pos = 0;
            for (auto arm : {arm_t::serial, arm_t::concurrent, arm_t::concurrent, arm_t::serial})
                go(arm, false, round, pos++);
        }

        // Summary over the measured runs only.
        auto pick = [&](arm_t arm, auto field) {
            std::vector<double> v;
            for (const auto &r : runs)
                if (!r.warmup && r.arm == arm)
                    v.push_back(field(r));
            return v;
        };
        auto pub_s   = [](const run_result_t &r) { return r.timers.publish.value_or(std::nan("")); };
        auto flush_s = [](const run_result_t &r) { return r.timers.close.value_or(std::nan("")); };
        auto total   = [](const run_result_t &r) { return r.total_s; };
        for (auto arm : {arm_t::serial, arm_t::concurrent}) {
            auto j = record("summary", run_id);
            j.str("arm", arm_name(arm))
                .u64("runs", pick(arm, total).size())
                .num("median_publish_s", median(pick(arm, pub_s)))
                .num("median_flush_s", median(pick(arm, flush_s)))
                .num("median_total_s", median(pick(arm, total)));
            emit(j);
        }
        {
            auto       j  = record("comparison", run_id);
            const auto sp = median(pick(arm_t::serial, pub_s)), cp = median(pick(arm_t::concurrent, pub_s));
            const auto sf = median(pick(arm_t::serial, flush_s)),
                       cf = median(pick(arm_t::concurrent, flush_s));
            const auto st = median(pick(arm_t::serial, total)), ct = median(pick(arm_t::concurrent, total));
            unsigned   max_head = 0;
            for (const auto &r : runs)
                if (r.arm == arm_t::concurrent)
                    max_head = std::max(max_head, r.max_inflight_head);
            j.str("note", "one control on one machine; medians of ABBA-ordered runs, no confidence interval")
                .num("serial_over_concurrent_publish", cp > 0 ? sp / cp : std::nan(""))
                .num("serial_over_concurrent_flush", cf > 0 ? sf / cf : std::nan(""))
                .num("serial_over_concurrent_total", ct > 0 ? st / ct : std::nan(""))
                .u64("max_inflight_head_concurrent_arm", max_head);
            emit(j);
        }
        {
            auto j = record("result", run_id);
            j.u64("runs", runs.size()).str("status", ok ? "ok" : "FAILED");
            emit(j);
        }
        CHECK(ok);
    });
}
