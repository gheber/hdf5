// M7.8a: opt-in, read-only smoke check of s3_store_t against a live S3 object (HEAD, full and range
// reads through the real CRT transport). Never written by this test. See docs/history/m7-s3.md.
// Exit status 77 (CTest SKIP_RETURN_CODE) when OBJSTORE_LIVE_S3_KEY is unset.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "objstore/s3_store.hpp"

namespace {
using namespace objstore;

constexpr std::string_view expected = "Hello from the HDF5 object-store VFD!\n";

int failures = 0;

#define EXPECT(cond)                                                                                         \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond);                          \
            ++failures;                                                                                      \
        }                                                                                                    \
    } while (0)

std::string
env(const char *name, const char *fallback = "")
{
    const char *v = std::getenv(name);
    return v && *v ? v : fallback;
}

std::string
text(const std::vector<std::byte> &b)
{
    return {reinterpret_cast<const char *>(b.data()), b.size()};
}
} // namespace

int
main()
{
    // Key is relative to the external prefix, e.g. "20261222T214738Z/hello.txt" under experiments/smoke.
    const auto key = env("OBJSTORE_LIVE_S3_KEY");
    if (key.empty()) {
        std::puts("SKIP: OBJSTORE_LIVE_S3_KEY not set");
        return 77;
    }
    // No defaults for bucket and region: a wrong region only shows up as an opaque redirect error.
    const auto bucket = env("OBJSTORE_LIVE_S3_BUCKET");
    const auto region = env("OBJSTORE_LIVE_S3_REGION");
    if (bucket.empty() || region.empty()) {
        std::fprintf(stderr,
                     "OBJSTORE_LIVE_S3_BUCKET and OBJSTORE_LIVE_S3_REGION must be set with the key\n");
        return 1;
    }
    s3_store_config_t cfg;
    cfg.bucket          = bucket;
    cfg.region          = region;
    cfg.external_prefix = env("OBJSTORE_LIVE_S3_PREFIX", "experiments/smoke");
    const auto version  = env("OBJSTORE_LIVE_S3_VERSION");
    if (version.empty())
        cfg.immutable_external_keys.insert(key); // Operator asserts the key is never overwritten.

    auto store = s3_store_t::open(cfg);
    if (!store) {
        std::fprintf(stderr, "open failed: %s\n", store.error().message.c_str());
        return 1;
    }
    external_ref_t ref{key, version};

    auto meta = (*store)->stat_external(ref);
    if (!meta) {
        std::fprintf(stderr, "HEAD failed: %s: %s\n", std::string(to_string(meta.error().code)).c_str(),
                     meta.error().message.c_str());
        return 1;
    }
    EXPECT(meta->size == expected.size());
    EXPECT(meta->version == version);

    // Full read with the size taken from HEAD, then with a checked size (no second HEAD).
    std::vector<std::byte> all(expected.size());
    auto                   r = (*store)->get_external_range(ref, 0, all);
    EXPECT(r.has_value());
    EXPECT(text(all) == expected);
    external_ref_t checked = ref;
    checked.checked_size   = meta->size;
    std::vector<std::byte> again(expected.size());
    EXPECT((*store)->get_external_range(checked, 0, again).has_value());
    EXPECT(text(again) == expected);

    // Interior range [6, 10) is "from"; the last byte is the newline.
    std::vector<std::byte> mid(4), last(1);
    EXPECT((*store)->get_external_range(ref, 6, mid).has_value());
    EXPECT(text(mid) == "from");
    EXPECT((*store)->get_external_range(checked, expected.size() - 1, last).has_value());
    EXPECT(text(last) == "\n");

    // A range past the end must fail and leave the buffer untouched.
    std::vector<std::byte> over(2, std::byte{0x5a});
    auto                   bad = (*store)->get_external_range(ref, expected.size() - 1, over);
    EXPECT(!bad.has_value());
    EXPECT(over[0] == std::byte{0x5a} && over[1] == std::byte{0x5a});

    // The store refuses writes before any network access.
    std::byte b{};
    auto      put = (*store)->put_immutable(immutable_kind_t::pack, std::string(64, '0'), {&b, 1});
    EXPECT(!put.has_value() && put.error().code == errc_t::unsupported);

    std::printf("live S3 smoke: %s (%s), key %s/%s, size %llu, version %s\n", failures ? "FAILED" : "ok",
                cfg.bucket.c_str(), cfg.external_prefix.c_str(), key.c_str(),
                static_cast<unsigned long long>(meta->size), version.empty() ? "<immutable key>" : "pinned");
    return failures ? 1 : 0;
}
