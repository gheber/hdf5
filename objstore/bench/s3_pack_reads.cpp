// Anonymous CRT loopback only. Measure one read, not commit open or transport setup.
#include <array>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>

#include "objstore/engine.hpp"
#include "objstore/s3_store.hpp"
#include "s3_loopback.hpp"

namespace {
using namespace objstore;
using namespace objstore_test;
using namespace std::chrono_literals;

constexpr std::size_t packs = 4, pages = 8, page_size = 4096, payload = pages * page_size;
constexpr auto        pack_prefix = "/bucket/lineage/packs/";

struct image_t {
    std::map<std::string, std::string> objects;
    std::vector<std::byte>             expected;
    sha256_t                           commit;
    std::string                        last_pack;

    image_t() : expected(packs * payload)
    {
        auto put = [&](const std::string &prefix, const std::vector<std::byte> &bytes) {
            auto id = sha256(bytes).value();
            CHECK(objects
                      .emplace(prefix + format_hex64(id),
                               std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()))
                      .second);
            return id;
        };
        for (std::size_t i = 0; i < expected.size(); ++i)
            expected[i] = std::byte((i * 17 + i / page_size * 31) & 255);
        node_t leaf;
        for (std::size_t p = 0; p < packs; ++p) {
            auto bytes = std::span(expected).subspan(p * payload, payload);
            auto id    = put(pack_prefix, encode_pack(12, bytes).value());
            last_pack  = pack_prefix + format_hex64(id);
            for (std::size_t i = 0; i < pages; ++i)
                leaf.slots[p * pages + i] = {slot_kind_t::page, id, k_pack_header_bytes + i * page_size};
        }
        commit_t pin;
        pin.branch       = "main";
        pin.op_id[0]     = 1;
        pin.eof          = expected.size();
        pin.height       = 1;
        pin.root_node_id = put("/bucket/lineage/nodes/", encode_node(leaf).value());
        commit           = put("/bucket/lineage/commits/", encode_commit(pin).value());
    }
};

struct traffic_t {
    std::size_t heads = 0, gets = 0, bytes = 0;
    bool        operator==(const traffic_t &) const = default;
};

struct sample_t {
    traffic_t             total, pack;
    std::set<std::string> seen;
    std::size_t           peak     = 0;
    bool                  injected = false;
};

// Count requests in the responder, not with thread-local transport hooks (which disable overlap).
struct responder_t {
    const image_t             image;
    std::mutex                mutex;
    std::condition_variable   arrived;
    std::set<std::string>     active;
    sample_t                  sample;
    std::chrono::milliseconds delay{};
    std::size_t               rendezvous = 0;
    bool                      corrupt    = false;

    void
    reset(std::chrono::milliseconds latency, std::size_t goal = 0, bool fault = false)
    {
        std::lock_guard lock(mutex);
        CHECK(active.empty());
        sample     = {};
        delay      = latency;
        rendezvous = goal;
        corrupt    = fault;
    }

    sample_t
    result()
    {
        std::lock_guard lock(mutex);
        CHECK(active.empty());
        return sample;
    }

    std::string
    operator()(const std::string &method, const std::string &path, const std::string &range)
    {
        const auto &object = image.objects.at(path);
        const bool  pack   = path.starts_with(pack_prefix);
        const bool  head   = method == "HEAD";
        std::size_t first = 0, last = object.size() - 1;
        std::string status = "200 OK";
        if (!range.empty()) {
            CHECK(!head && pack);
            CHECK(std::sscanf(range.c_str(), "bytes=%zu-%zu", &first, &last) == 2);
            CHECK(first <= last && last < object.size());
            status = "206 Partial Content\r\nContent-Range: bytes " + std::to_string(first) + "-" +
                     std::to_string(last) + "/" + std::to_string(object.size());
        }
        const auto length = last - first + 1;
        auto       count  = [&](traffic_t &t) {
            if (head)
                ++t.heads;
            else {
                ++t.gets;
                t.bytes += length;
            }
        };
        std::unique_lock lock(mutex);
        count(sample.total);
        if (pack) {
            count(sample.pack);
            sample.seen.insert(path);
            CHECK(active.insert(path).second);
            sample.peak = std::max(sample.peak, active.size());
            // Regression only: wait for distinct outstanding requests, never for a speedup.
            if (rendezvous) {
                arrived.notify_all();
                CHECK(arrived.wait_for(lock, 3s, [&] { return sample.peak >= rendezvous; }));
            }
        }
        const auto latency = pack ? delay : 0ms;
        const bool fault   = corrupt && path == image.last_pack && first == k_pack_header_bytes + payload;
        lock.unlock();
        if (latency.count())
            std::this_thread::sleep_for(latency);
        auto reply = "HTTP/1.1 " + status +
                     "\r\nConnection: close\r\nContent-Length: " + std::to_string(length) + "\r\n\r\n";
        if (!head)
            reply.append(object, first, length);
        if (pack) {
            lock.lock();
            if (fault) {
                reply.back() ^= 1; // Last page CRC, leaving the immutable source intact.
                sample.injected = true;
            }
            active.erase(path); // End service before sending: a subsequent request cannot race teardown.
        }
        return reply;
    }
};

void
exercise(bool measure)
{
    responder_t   respond;
    s3_loopback_t server;
    server.start(std::ref(respond), 4);
    s3_store_config_t config;
    config.bucket        = "bucket";
    config.region        = "us-east-1";
    config.loopback_port = server.port;
    auto        store    = s3_store_t::open(config).value();
    const auto &image    = respond.image;
    auto        open     = [&](std::size_t width) {
        engine_config_t options{.page_cache_max = packs * pages, .pack_read_concurrency = width};
        auto            reader = session_t::open_commit(*store, image.commit, options).value();
        CHECK(reader->pinned_commit() == image.commit && reader->set_eoa(image.expected.size()));
        return reader;
    };

    // Keep synchronization and fault injection out of all reported samples.
    for (std::size_t width : {1, 2, 4}) {
        auto                   reader = open(width);
        std::vector<std::byte> out(image.expected.size());
        respond.reset(0ms, width);
        CHECK(reader->read(0, out) && out == image.expected);
        CHECK(respond.result().peak == width);
    }
    {
        auto                   reader = open(4);
        std::vector<std::byte> out(image.expected.size(), std::byte{0xa5});
        const auto             before = out;
        respond.reset(0ms, 4, true);
        auto read = reader->read(0, out);
        CHECK(respond.result().injected && !read && read.error().code == errc_t::corrupt);
        CHECK(out == before);
        respond.reset(0ms);
        CHECK(reader->read(0, out) && out == image.expected);
        CHECK(respond.result().seen.contains(image.last_pack));
    }

    std::puts("packs,delay_ms,trial,concurrency,elapsed_ns,peak_packs,heads,gets,body_bytes,"
              "pack_heads,pack_gets,pack_body_bytes");
    constexpr std::array<std::size_t, 3> widths{1, 2, 4};
    for (auto count : {packs, std::size_t{1}}) {
        std::optional<traffic_t> baseline;
        auto                     run = [&](std::chrono::milliseconds delay, int trial, std::size_t width) {
            using namespace std::chrono;
            auto                   reader = open(width);
            std::vector<std::byte> out(count * payload);
            respond.reset(delay);
            const auto start   = steady_clock::now();
            auto       read    = reader->read(0, out);
            const auto elapsed = duration_cast<nanoseconds>(steady_clock::now() - start);
            CHECK(read && std::ranges::equal(out, std::span(image.expected).first(out.size())));
            const auto s = respond.result();
            CHECK(s.seen.size() == count && s.peak >= 1 && s.peak <= std::min(width, count));
            // One HEAD and three GETs (header, pages, CRCs) per cold run.
            CHECK(s.pack.heads == count && s.pack.gets == 3 * count);
            CHECK(s.pack.bytes == count * (k_pack_header_bytes + payload + 4 * pages));
            if (!baseline)
                baseline = s.total;
            CHECK(s.total == *baseline);
            if (trial) // Trial zero warms the transport, never the next reader's caches.
                std::printf("%zu,%lld,%d,%zu,%lld,%zu,%zu,%zu,%zu,%zu,%zu,%zu\n", count,
                                                static_cast<long long>(delay.count()), trial, width,
                                                static_cast<long long>(elapsed.count()), s.peak, s.total.heads, s.total.gets,
                                                s.total.bytes, s.pack.heads, s.pack.gets, s.pack.bytes);
        };
        for (auto delay : {0ms, 5ms})
            for (int trial = measure ? 0 : 1; trial <= (measure ? 9 : 1); ++trial)
                for (std::size_t i = 0; i < widths.size(); ++i)
                    run(delay, trial, widths[(i + trial) % widths.size()]);
    }
    store.reset();
    server.stop();
    if (server.failure)
        std::rethrow_exception(server.failure);
}
} // namespace

int
main(int argc, char **argv)
{
    return objstore_test::run_test_main([&] {
        CHECK(argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--measure"));
        exercise(argc == 2);
    });
}
