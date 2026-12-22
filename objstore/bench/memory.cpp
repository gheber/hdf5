// Standalone, single-threaded M6.4 probe. One operation per process.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

#include <unistd.h>

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"

namespace {
std::uint64_t calls, bytes;
}

void *
operator new(std::size_t n)
{
    auto *p = std::malloc(n ? n : 1);
    if (!p)
        throw std::bad_alloc();
    ++calls;
    bytes += n;
    return p;
}
void *
operator new[](std::size_t n)
{
    return ::operator new(n);
}
void
operator delete(void *p) noexcept
{
    std::free(p);
}
void
operator delete[](void *p) noexcept
{
    std::free(p);
}
void
operator delete(void *p, std::size_t) noexcept
{
    std::free(p);
}
void
operator delete[](void *p, std::size_t) noexcept
{
    std::free(p);
}

namespace {
using namespace objstore;
namespace fs            = std::filesystem;
constexpr unsigned page = 4096;
using buffer_t          = std::array<std::byte, page>;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x))                                                                                            \
            throw std::runtime_error(#x);                                                                    \
    } while (0)

// VmHWM belongs to this executable's address space, not the launcher before exec.
long
peak_kib()
{
    auto *file = std::fopen("/proc/self/status", "r");
    CHECK(file);
    char line[256];
    long peak = 0;
    while (std::fgets(line, sizeof line, file))
        if (std::sscanf(line, "VmHWM: %ld kB", &peak) == 1)
            break;
    std::fclose(file);
    CHECK(peak > 0);
    return peak;
}

buffer_t
contents(unsigned p)
{
    buffer_t data;
    data.fill(std::byte{0x35});
    for (unsigned i = 0; i < 4; ++i)
        data[i] = std::byte(p >> (8 * i));
    return data;
}

void
run(std::string_view op, map_policy_t policy, unsigned pages, unsigned depth)
{
    if (op == "init") {
        CHECK(fs::create_directory("external"));
        CHECK(fs::create_directory("journal"));
        fs::permissions("journal", fs::perms::owner_all);
    }
    const auto            root  = fs::current_path();
    auto                  store = local_store_t::open({root / "lineage", root / "external"}).value();
    const engine_config_t config{.pack_target_bytes = k_pack_header_bytes + 256 * (page + 4),
                                 .map_policy        = policy};
    const auto            eof         = pages * page;
    auto                  edited_page = [pages](unsigned i) { return (37 * i) % pages; };
    if (op == "empty" || op == "tip" || op == "verify") {
        auto r = session_t::open_branch_read(*store, "main", config).value();
        CHECK(r->eof() == eof);
        if (op == "empty")
            return;
        CHECK(r->set_eoa(eof));
        for (unsigned p = 0; p < pages; ++p) {
            if (op == "tip" && p != edited_page(depth - 1))
                continue;
            auto expected = contents(p);
            for (unsigned i = 0; i < depth; ++i)
                if (p == edited_page(i))
                    expected[5] = std::byte(i + 1);
            buffer_t got{};
            CHECK(r->read(p * page, got) && got == expected);
        }
        return;
    }
    auto journal = local_journal_t::open(root / "journal", {"bench", {1}}).value();
    if (op == "init") {
        CHECK(create_genesis(*store, *journal, {"main", 12, {}, {}}).status == publish_status_t::published);
        return;
    }
    CHECK(op == "dense" || op == "history");
    for (unsigned i = 0; i < (op == "dense" ? 1 : depth); ++i) {
        auto w = session_t::open_branch_write(*store, *journal, "main", config).value();
        CHECK(w->eof() == (op == "dense" ? 0 : eof));
        CHECK(w->set_eoa(eof));
        if (op == "dense") {
            for (unsigned p = 0; p < pages; ++p)
                CHECK(w->write(p * page, contents(p)));
        }
        else {
            const auto patch = std::byte(i + 1);
            CHECK(w->write(edited_page(i) * page + 5, {&patch, 1}));
        }
        CHECK(w->publish().status == publish_status_t::published);
    }
}
} // namespace

int
main(int argc, char **argv)
{
    CHECK(argc == 5);
    const std::string_view policy = argv[2];
    CHECK(policy == "fixed" || policy == "hybrid");
    const unsigned mib = std::stoul(argv[3]), depth = std::stoul(argv[4]);
    CHECK(mib <= 16 && depth <= 64);
    CHECK((mib == 0) == (std::string_view(argv[1]) == "empty"));
    const std::string_view op = argv[1];
    if (op != "verify")
        CHECK((depth > 0) == (op == "tip" || op == "history"));
    calls = bytes = 0;
    run(argv[1], policy == "fixed" ? map_policy_t::fixed : map_policy_t::hybrid, mib * 256, depth);
    const auto count = calls, total = bytes;
    CHECK(count && total);
    std::printf("%s,%s,%u,%u,%d,%ld,%llu,%llu\n", argv[1], argv[2], mib, depth, getpid(), peak_kib(),
                (unsigned long long)count, (unsigned long long)total);
}
