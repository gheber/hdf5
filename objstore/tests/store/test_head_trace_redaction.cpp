// Redaction contract of the OBJSTORE_HEAD_TRACE records (docs/head-trace.md): no session address, no raw
// keys; only "packs/<64hex>" is emitted for pack events and every other key is suppressed.
#ifndef OBJSTORE_HEAD_TRACE
#define OBJSTORE_HEAD_TRACE 1
#endif
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "head_trace.hpp"

namespace {
int failures = 0;
#define EXPECT(c)                                                                                            \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            std::fprintf(stderr, "FAILED %s:%d %s\n", __FILE__, __LINE__, #c);                               \
            ++failures;                                                                                      \
        }                                                                                                    \
    } while (0)
} // namespace

int
main()
{
    using namespace objstore::head_trace;
    const std::string hex(64, 'a');
    char              path[] = "/tmp/head_trace_redactXXXXXX";
    const int         fd     = ::mkstemp(path);
    EXPECT(fd >= 0);
    const int saved = ::dup(2);
    ::dup2(fd, 2);

    int probe = 0;
    session_event(ids_t{1, 0, 0, 0}, &probe, "pinvalue", true);
    head_event("head", "secret-prefix/lineage/packs/" + hex, true, true, 7);
    head_event("head", "secret-prefix/lineage/nodes/" + hex, true, true, 7);
    head_event("head", "my-bucketpacks/" + hex, true, true, 7);
    get_event("fetch_range", "run/external/data.bin", 9, 0, 9);
    expect_event("stat", hex, 5, 5);
    expect_event("stat", "secret/" + hex, 5, 5);
    {
        scope_t sc("stat", "ledger_before", ids_t{}, nullptr, hex, 5, none, none);
        scope_t sn("stat", "sizing", ids_t{}, nullptr, "nodes/" + hex, 0, none, none);
    }
    ::fsync(2);
    ::dup2(saved, 2);

    std::string out;
    {
        std::FILE *f = std::fopen(path, "r");
        EXPECT(f != nullptr);
        char        buf[4096];
        std::size_t n;
        while (f && (n = std::fread(buf, 1, sizeof buf, f)) > 0)
            out.append(buf, n);
        if (f)
            std::fclose(f);
    }
    ::unlink(path);

    EXPECT(out.find("\"addr\"") == std::string::npos);
    EXPECT(out.find("secret") == std::string::npos);
    EXPECT(out.find("my-bucket") == std::string::npos);
    EXPECT(out.find("data.bin") == std::string::npos);
    EXPECT(out.find("nodes/") == std::string::npos);
    EXPECT(out.find("\"key\":\"packs/" + hex + "\"") != std::string::npos);
    EXPECT(out.find("\"obj\":\"packs/" + hex + "\"") != std::string::npos);
    EXPECT(out.find("\"pin\":\"pinvalue\"") != std::string::npos);
    EXPECT(out.find("\"name\":\"ledger_before\"") != std::string::npos);
    EXPECT(out.find("\"name\":\"sizing\"") != std::string::npos);
    // Accepted: the pack head, the bare-id expect and the ledger_before scope.
    std::size_t count = 0;
    for (auto p = out.find("packs/" + hex); p != std::string::npos; p = out.find("packs/" + hex, p + 1))
        ++count;
    EXPECT(count == 3);
    return failures ? 1 : 0;
}
