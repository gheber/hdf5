#include <iostream>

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
} // namespace

int
main()
{
    return run_test_main([] {
        std::cout << "slots,operation,selected_slot,get,head,put,request_body_bytes,response_body_bytes,"
                     "elapsed_ns\n";
        for (unsigned n : {0, 1, 10, 100})
            run(n);
        CHECK(std::cout.flush());
    });
}
