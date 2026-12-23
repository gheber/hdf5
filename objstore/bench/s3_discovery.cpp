#include <iostream>
#include <string>
#include <string_view>

#include "s3_accounting.hpp"
#include "s3_slot_store.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using namespace objstore_bench;

// Distinct heads make returning an earlier slot detectable even with the correct token.
auto
slot_body(unsigned i)
{
    ref_head_t ref{};
    ref.incarnation.fill(1);
    ref.generation.fill(i);
    ref.tip_commit_id.fill(i);
    return encode_ref(ref).value();
}

void
row(unsigned n, const char *operation, unsigned selected, const s3_sample_t &s)
{
    std::cout << n << ',' << operation << ',' << selected << ',' << s.gets << ',' << s.heads << ',' << s.puts
              << ',' << s.request_bytes << ',' << s.response_bytes << ',' << s.elapsed.count() << '\n';
}

void
run(unsigned n)
{
    using namespace std::chrono;
    s3_ref_emulator_t          server;
    const auto                 stamp = duration_cast<nanoseconds>(system_clock::now().time_since_epoch());
    m7_s3::live_write_config_t config{
        "bucket", "us-east-1", "experiments/publish/" + std::to_string(stamp.count()), true, server.port};
    server.slots      = true;
    server.run_prefix = config.prefix + "/";
    server.start();

    const std::string                root = "lineage/slots/main/";
    std::unique_ptr<s3_slot_store_t> reader;
    const auto                       setup       = measure_s3(server, [&] {
        // Seed directly with conditional creates, not N increasingly expensive advance scans.
        auto writer = m7_s3::connect_slots(config);
        CHECK(writer);
        for (unsigned i = 1; i <= n; ++i) {
            const auto        bytes = slot_body(i);
            const std::string body(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            const auto        r = writer->ref_request("PUT", root + std::to_string(i), "*", {}, body, 4096);
            CHECK(r.ok && r.status == 200);
        }
        config.allow_write = false;
        reader             = s3_slot_store_t::open(config);
        CHECK(reader);
    });
    constexpr auto                   marker_size = std::string_view("M7.8d").size();
    CHECK(setup.puts == n + 1 && setup.gets == 1 && setup.heads == 0);
    CHECK(setup.request_bytes == marker_size + n * k_ref_encoded_size && setup.response_bytes == marker_size);
    row(n, "setup", 0, setup);

    result_t<ref_object_t> head;
    const auto             scan = measure_s3(server, [&] { head = reader->get_ref("main"); });
    server.stop();
    CHECK(!server.violations && !server.signed_requests);
    CHECK(scan.requests.size() == n + 1 && scan.gets == n + 1 && !scan.heads && !scan.puts);
    constexpr auto miss_size = std::string_view("<Error><Code>NoSuchKey</Code></Error>").size();
    CHECK(!scan.request_bytes && scan.response_bytes == n * k_ref_encoded_size + miss_size);
    for (unsigned i = 0; i <= n; ++i) {
        const auto &r = scan.requests[i];
        CHECK(r.key == server.run_prefix + root + std::to_string(i + 1));
        CHECK(r.status == (i == n ? 404 : 200));
        CHECK(r.response_body_bytes == (i == n ? miss_size : k_ref_encoded_size));
    }
    if (n) {
        CHECK(head && std::ranges::equal(head->body, slot_body(n)));
        CHECK(head->version_token == slot_namespace(config) + "/" + root + std::to_string(n));
    }
    else
        CHECK(!head && head.error().code == errc_t::not_found);
    row(n, "get_ref", head ? n : 0, scan);
}
constexpr std::size_t miss_size    = std::string_view("<Error><Code>NoSuchKey</Code></Error>").size();
constexpr std::size_t precond_size = std::string_view("PreconditionFailed").size();

void
slots_row(const char *kind, unsigned depth, const char *operation, const char *outcome, unsigned selected,
          const s3_sample_t &s)
{
    std::cout << kind << ',' << depth << ',' << operation << ',' << outcome << ',' << selected << ','
              << s.gets << ',' << s.heads << ',' << s.puts << ',' << s.request_bytes << ','
              << s.response_bytes << ',' << s.elapsed.count() << '\n';
}

m7_s3::live_write_config_t
slots_config(s3_ref_emulator_t &server)
{
    using namespace std::chrono;
    const auto stamp = duration_cast<nanoseconds>(system_clock::now().time_since_epoch());
    return {"bucket", "us-east-1", "experiments/publish/" + std::to_string(stamp.count()), true, server.port};
}

void
run_step(unsigned n)
{
    s3_ref_emulator_t server;
    auto              config = slots_config(server);
    server.slots             = true;
    server.run_prefix        = config.prefix + "/";
    // Seed directly; _reserved stays absent so open() reserves it without n setup requests.
    for (unsigned i = 1; i <= n; ++i) {
        const auto bytes = slot_body(i);
        server.objects[server.run_prefix + "lineage/slots/main/" + std::to_string(i)] = {
            std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
            "\"seed" + std::to_string(i) + "\""};
    }
    server.start();

    auto ro_config        = config;
    ro_config.allow_write = false;
    auto writer           = s3_slot_store_t::open(config);
    CHECK(writer);
    auto reader = s3_slot_store_t::open(ro_config);
    CHECK(reader);

    result_t<ref_object_t> head;
    const auto             get = measure_s3(server, [&] { head = reader->get_ref("main"); });
    CHECK(get.gets == n + 1 && !get.heads && !get.puts && !get.request_bytes);
    CHECK(get.response_bytes == n * k_ref_encoded_size + miss_size);
    if (n == 0) {
        CHECK(!head && head.error().code == errc_t::not_found);
        slots_row("step", n, "get_ref", "not_found", 0, get);
    }
    else {
        CHECK(head && std::ranges::equal(head->body, slot_body(n)));
        slots_row("step", n, "get_ref", "ok", n, get);
    }

    const ref_condition_t cond = n == 0 ? ref_condition_t{if_none_match_star_t{}}
                                        : ref_condition_t{if_match_t{head->version_token}};
    const auto            next_bytes = slot_body(n + 1);
    put_ref_result_t      put_res;
    const auto            put =
        measure_s3(server, [&] { put_res = writer->put_ref("main", next_bytes, cond); });
    CHECK(put_res.outcome == cas_outcome_t::ok);
    CHECK(put_res.version_token == slot_namespace(config) + "/lineage/slots/main/" + std::to_string(n + 1));
    CHECK(put.gets == n + 1 && !put.heads && put.puts == 1 && put.request_bytes == k_ref_encoded_size);
    CHECK(put.response_bytes == n * k_ref_encoded_size + miss_size);
    slots_row("step", n, "put_ref", "ok", n + 1, put);

    const auto       stale_bytes = slot_body(n + 2);
    put_ref_result_t stale_res;
    const auto       stale =
        measure_s3(server, [&] { stale_res = writer->put_ref("main", stale_bytes, cond); });
    CHECK(stale_res.outcome == cas_outcome_t::lost && stale_res.err == errc_t::precondition_failed);
    CHECK(stale.gets == n + 2 && !stale.heads && stale.puts == 1);
    CHECK(stale.request_bytes == k_ref_encoded_size);
    CHECK(stale.response_bytes == (n + 1) * k_ref_encoded_size + miss_size + precond_size);
    slots_row("step", n, "stale_put_ref", "lost", 0, stale);

    server.stop();
    CHECK(!server.violations && !server.signed_requests);
}

void
run_chain(unsigned m)
{
    s3_ref_emulator_t server;
    auto              config = slots_config(server);
    server.slots             = true;
    server.run_prefix        = config.prefix + "/";
    server.start();
    auto writer = s3_slot_store_t::open(config);
    CHECK(writer);

    std::vector<decltype(slot_body(1))> bodies; // slot_body returns a fixed array, not a vector
    for (unsigned k = 1; k <= m; ++k)
        bodies.push_back(slot_body(k));

    std::string prev;
    const auto  s = measure_s3(server, [&] {
        for (unsigned k = 1; k <= m; ++k) {
            const ref_condition_t cond =
                k == 1 ? ref_condition_t{if_none_match_star_t{}} : ref_condition_t{if_match_t{prev}};
            const auto r = writer->put_ref("main", bodies[k - 1], cond);
            CHECK(r.outcome == cas_outcome_t::ok);
            prev = r.version_token;
        }
    });
    CHECK(s.gets == m * (m + 1) / 2 && !s.heads && s.puts == m && s.request_bytes == k_ref_encoded_size * m);
    CHECK(s.response_bytes == 40 * m * (m - 1) + miss_size * m);
    const auto head = writer->get_ref("main");
    CHECK(head && std::ranges::equal(head->body, slot_body(m)));
    CHECK(head->version_token == slot_namespace(config) + "/lineage/slots/main/" + std::to_string(m));
    server.stop();
    CHECK(!server.violations && !server.signed_requests);
    slots_row("chain", m, "publish_chain", "ok", m, s);
}
} // namespace

int
main(int argc, char **argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "slots")
        return run_test_main([] {
            std::cout << "kind,depth,operation,outcome,selected_slot,get,head,put,request_body_bytes,"
                         "response_body_bytes,elapsed_ns\n";
            for (unsigned n : {0, 1, 4, 16, 64, 100})
                run_step(n);
            for (unsigned m : {1, 4, 8, 16})
                run_chain(m);
            CHECK(std::cout.flush());
        });
    if (argc != 1) {
        std::cerr << "usage: bench_s3_discovery [slots]\n";
        return 2;
    }
    return run_test_main([] {
        std::cout << "slots,operation,selected_slot,get,head,put,request_body_bytes,response_body_bytes,"
                     "elapsed_ns\n";
        for (unsigned n : {0, 1, 10, 100})
            run(n);
        CHECK(std::cout.flush());
    });
}
