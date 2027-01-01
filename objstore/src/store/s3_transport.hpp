#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace m7_s3 {
#ifdef OBJSTORE_WITH_S3
enum class http_method_t { head, get, put };
enum class http_object_t { pack, node, commit, ref, slot, external, other };
struct http_exchange_t {
    http_method_t method = http_method_t::get;
    bool          ranged{}, ok{};
    int           status{};
    // Payload supplied to CRT and body chunks delivered by CRT, not wire traffic.
    std::uint64_t request_body_bytes{}, response_body_bytes{};
    std::uint64_t acquire_ns{}, ttfb_ns{}, stream_ns{};
    http_object_t object = http_object_t::other;
    bool          retry{};
};
struct http_sink_t {
    bool (*admit)(http_method_t, void *) noexcept;
    void (*record)(const http_exchange_t &, void *) noexcept;
    void    *user;
    bool     parallel_ranges = false; // Opt in only with worker-safe callbacks.
    unsigned vfd_slots       = 0;     // Only a VFD scope without inherited hooks may authorize waves.
    // Explicit: admit and record tolerate two concurrent HEADs from the calling thread and one
    // helper thread. Unrelated to parallel_ranges; a sink with callbacks and no flag stays serial.
    bool concurrent_heads = false;
};
// Bindings are thread-local. With parallel_ranges, callbacks may also run concurrently
// on CRC and pack workers. set_http_sink returns the previous binding on the calling thread.
http_sink_t current_http_sink() noexcept;
http_sink_t set_http_sink(http_sink_t sink) noexcept;
#endif

struct response_t {
    int                        status = 0;
    bool                       ok     = false;
    std::string                length, range, version, etag;
    std::vector<unsigned char> body;
};

enum class read_kind_t { lineage, external };

class transport_t {
  public:
    virtual ~transport_t()                                              = default;
    virtual response_t request(bool head, const std::string &key, const std::string &version,
                               const std::string &range, size_t limit,
                               read_kind_t kind = read_kind_t::lineage) = 0;

    virtual response_t bounded_get(const std::string &key, size_t limit) = 0;

    // Whole-object GET without a sizing HEAD, for an admitted slot client only. Content-Length may be
    // anything up to limit. Capability is decided before dispatch by slot_bounded_get_admitted;
    // after dispatch an empty response (status 0) is a failed attempt, never a cue to fall back.
    virtual bool
    slot_bounded_get_admitted(const std::string &) const
    {
        return false;
    }

    virtual response_t
    slot_bounded_get(const std::string &, size_t)
    {
        return {};
    }

    // Bucket-relative object reads on an admitted, bounded loopback slot client only.
    virtual response_t
    slot_read(bool, const std::string &, const std::string &, const std::string &, size_t)
    {
        return {};
    }

    // Test-only conditional exchange. Ordinary AWS connections always refuse it.
    // Check ok before interpreting status: headers can precede a truncated reply.
    virtual response_t
    ref_request(const std::string &method, const std::string &key, const std::string &if_none_match,
                const std::string &if_match, const std::string &body, size_t limit)
    {
        (void)method, (void)key, (void)if_none_match, (void)if_match, (void)body, (void)limit;
        return {};
    }
};

// How put_immutable confirms an immutable upload through the experimental slot writer.
// Every mode still checks the caller's ID against the local SHA-256 and requires a well-formed
// reply (status, Content-Length, empty 200 body) before it returns a receipt.
enum class immutable_readback_t {
    full,              // Default. Always GET the object back and compare every byte, for 200 and 412.
    trust_200,         // Skip the GET only for a complete 200 with an ETag; always verify a 412.
    trust_200_and_412, // Also skip it for 412. Trusted fresh test prefixes only; see
                       // docs/history/m88-readback.md.
};

// request and ref_request use keys relative to the fresh run directory after reservation.
struct live_write_config_t {
    // Caller supplies experiments/publish/<unique Unix nanoseconds>, at most five minutes old.
    std::string bucket, region, prefix;
    bool        allow_write   = false;
    unsigned    loopback_port = 0; // Anonymous IPv4 loopback only for the offline control.
    // Only loopback_slots: admission and retries share the client count and wall clock.
    unsigned max_requests = 4096;
    unsigned max_retries  = 2; // Extra attempts per transient GET.
    unsigned timeout_ms   = 60000;
    // Per-writer. Affects only put_immutable of s3_slot_store_t; refs, slots and reads never change.
    immutable_readback_t immutable_readback = immutable_readback_t::full;
    // Opt in to overlapping the metadata checks of two sibling nodes. Honoured only for a writer
    // with full readback; every other configuration keeps serial checks.
    bool concurrent_sibling_heads = false;
    // objperf scope: a fresh child of experiments/objperf/ instead of experiments/publish/. Live S3 is
    // then pinned to objperf_bucket/objperf_region and needs max_retries == 0, a request cap of
    // 1..objperf_max_requests and a body byte cap of 1..objperf_max_bytes. Other scopes are unchanged.
    bool               objperf   = false;
    unsigned long long max_bytes = 0; // Request plus response body bytes; 0 means unlimited.
};
inline constexpr const char        *objperf_bucket       = "gheber-hdf5-objstore-test";
inline constexpr const char        *objperf_region       = "us-east-2";
inline constexpr unsigned           objperf_max_requests = 2048;
inline constexpr unsigned long long objperf_max_bytes    = 256ull << 20;
bool                                valid_run(const live_write_config_t &config);
// Returns a scoped client only after an exclusive marker PUT. Never retry an ambiguous reservation.
std::unique_ptr<transport_t> connect_live_write(const live_write_config_t &config);
// Separate test scope: create-only slots, never the ETag probe. With allow_write=false
// only read access to an existing slot run is possible (fresh-process recovery).
std::unique_ptr<transport_t> connect_slots(const live_write_config_t &config);

enum class slot_access_t { provision, attach };
std::unique_ptr<transport_t> loopback_slots(const live_write_config_t &config, slot_access_t access,
                                            const std::string &identity);

// Read-only path: never uses AWS discovery, anonymous loopback or the writer's retry policy.
std::unique_ptr<transport_t> connect_endpoint(const std::string &bucket, const std::string &endpoint,
                                              unsigned max_connections);

std::unique_ptr<transport_t> connect(const std::string &bucket, const std::string &region,
                                     unsigned loopback_port, unsigned max_connections = 4);
} // namespace m7_s3
