// M7.8a: opt-in live read of the M7.4 routed native fixture. The canonical file and its Onion sidecar
// live only on real S3 (staged by tests/store/live_s3_read.sh); lineage nodes and the commit are
// imported into a local directory. Production transport is read-only (HEAD and GET). Nothing here
// writes to S3. See docs/history/m7-s3.md.
//
//   test_store_s3_live_read emit <dir>    write the fixture bytes (offline, no environment needed)
//   test_store_s3_live_read import <work> import the pair from S3, verified; writes <work>/commit.hex
//   test_store_s3_live_read read <work>   exact export compared with the fixture, then native H5Dread
//   test_store_s3_live_read all           import, read, then read again in a fresh process
//
// Exit status 77 (CTest SKIP_RETURN_CODE) when OBJSTORE_LIVE_S3_KEY is unset. With
// OBJSTORE_LIVE_S3_EXPECT_FAIL=corrupt|not_found, import must fail with exactly that store error code
// (corrupt also requires "digest mismatch" in the message); success or any other failure fails the test.
// Linux only: the fresh reader re-executes /proc/self/exe.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <variant>

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "objstore/engine.hpp"
#include "objstore/hash.hpp"
#include "objstore/local_store.hpp"
#include "objstore/onion.hpp"
#include "objstore/routing_store.hpp"
#include "objstore/s3_store.hpp"
#include "objstore_vfd.h"
#include "onion_fixtures.hpp"
#include "store_test_common.hpp"

extern char **environ;

namespace {
using namespace objstore;
using namespace objstore_test;
namespace fs  = std::filesystem;
using bytes_t = std::vector<std::byte>;

constexpr auto        canonical = "pair.h5";
constexpr auto        sidecar_k = "pair.h5.onion";
constexpr std::size_t chunk     = 3688; // The unfiltered /DS1 chunk in the fixture image.

std::string
env(const char *name)
{
    const char *v = std::getenv(name);
    return v && *v ? v : "";
}

struct live_t {
    std::string bucket, region, prefix, key, base_version, sidecar_version;
    std::string expect_fail; // Empty: import must succeed. Else the required error code name.

    std::string
    external_prefix() const
    {
        return prefix + "/" + key;
    }
};

live_t
read_env()
{
    live_t l{env("OBJSTORE_LIVE_S3_BUCKET"),
             env("OBJSTORE_LIVE_S3_REGION"),
             env("OBJSTORE_LIVE_S3_PREFIX"),
             env("OBJSTORE_LIVE_S3_KEY"),
             env("OBJSTORE_LIVE_S3_BASE_VERSION"),
             env("OBJSTORE_LIVE_S3_SIDECAR_VERSION"),
             ""};
    if (l.prefix.empty())
        l.prefix = "experiments/read";
    l.expect_fail = env("OBJSTORE_LIVE_S3_EXPECT_FAIL");
    CHECK(l.expect_fail.empty() || l.expect_fail == "corrupt" || l.expect_fail == "not_found");
    // "None" is what the AWS CLI prints for a missing field; "null" is S3's unversioned ID.
    for (const auto *v : {&l.base_version, &l.sidecar_version})
        CHECK(*v != "None" && *v != "null");
    // There are no bucket or region defaults: a wrong region only shows up as an opaque redirect.
    CHECK(!l.bucket.empty() && !l.region.empty());
    return l;
}

// A key without a pin must be declared immutable. A pinned key never is.
std::vector<const char *>
immutable_keys(const live_t &l)
{
    std::vector<const char *> keys;
    if (l.base_version.empty())
        keys.push_back(canonical);
    if (l.sidecar_version.empty())
        keys.push_back(sidecar_k);
    return keys;
}

std::unique_ptr<s3_store_t>
open_s3(const live_t &l)
{
    s3_store_config_t cfg;
    cfg.bucket          = l.bucket;
    cfg.region          = l.region;
    cfg.external_prefix = l.external_prefix();
    for (const auto *k : immutable_keys(l))
        cfg.immutable_external_keys.insert(k);
    auto store = s3_store_t::open(cfg);
    CHECK(store.has_value());
    return std::move(*store);
}

std::string
describe(const onion_import_error_t &e)
{
    if (const auto *c = std::get_if<objstore::error_t>(&e.cause))
        return std::string(to_string(c->code)) + ": " + c->message;
    if (const auto *r = std::get_if<onion_rejection_t>(&e.cause))
        return "onion rejection " + std::to_string(static_cast<int>(*r));
    return "engine error";
}

std::uint32_t
le32(const bytes_t &b, std::size_t at)
{
    std::uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i)
        v |= static_cast<std::uint32_t>(std::to_integer<unsigned>(b.at(at + i))) << (8 * i);
    return v;
}

void
write_file(const fs::path &path, const bytes_t &bytes)
{
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    CHECK(out.good());
}

// The M7.4 fixture: unaligned 6064-byte base, 512-byte pages, revision 1 changes /DS1[0,0] to 42.
onion_fixtures::fixture_t
fixture()
{
    auto f = onion_fixtures::make_hdf5(onion_fixtures::layout_t::unaligned);
    CHECK(f.base.size() == 6064 && f.expected.size() == 8199 && !f.sidecar.empty());
    return f;
}

int
emit(const fs::path &dir)
{
    const auto f = fixture();
    fs::create_directories(dir);
    write_file(dir / canonical, f.base);
    write_file(dir / sidecar_k, f.sidecar);
    write_file(dir / "expected.bin", f.expected);
    // Same size, one byte different: a replacement of the sidecar that keeps the pinned size.
    auto replaced = f.sidecar;
    replaced.at(40) ^= std::byte{1};
    write_file(dir / "replaced.onion", replaced);
    std::printf("emit: base %zu B sha256 %s; sidecar %zu B sha256 %s; logical %zu B sha256 %s\n",
                f.base.size(), sha256_hex(f.base).value().c_str(), f.sidecar.size(),
                sha256_hex(f.sidecar).value().c_str(), f.expected.size(),
                sha256_hex(f.expected).value().c_str());
    return 0;
}

onion_import_spec_t
make_spec(const live_t &l, const onion_fixtures::fixture_t &f)
{
    return {{sidecar_k, l.sidecar_version, f.sidecar.size(), sha256(f.sidecar).value()},
            commit_base_binding_t{canonical, l.base_version, f.base.size(), sha256(f.base).value()},
            1,
            "label",
            base_verify_t::on, // The live bytes are digest-checked against the fixture.
            map_policy_t::fixed};
}

// Verified import: nodes and one commit go to <work>/lineage; nothing is copied from S3.
int
do_import(const live_t &l, const fs::path &work)
{
    const auto f = fixture();
    fs::create_directories(work / "lineage");
    fs::create_directories(work / "external");
    auto local = local_store_t::open({work / "lineage", work / "external"});
    CHECK(local.has_value());
    auto           s3 = open_s3(l);
    routed_store_t routed(*s3, **local);
    auto           id = import_onion(routed, make_spec(l, f));
    s3.reset();
    CHECK(fs::is_empty(work / "external")); // No local source copy.
    if (!id) {
        const auto *c = std::get_if<objstore::error_t>(&id.error().cause);
        const bool  exact =
            c && to_string(c->code) == l.expect_fail &&
            (l.expect_fail != "corrupt" || c->message.find("digest mismatch") != std::string::npos);
        std::printf("import: failed (%s exact match: %s): %s\n", l.expect_fail.c_str(), exact ? "yes" : "no",
                    describe(id.error()).c_str());
        return exact ? 0 : 1;
    }
    if (!l.expect_fail.empty()) {
        std::fprintf(stderr, "import succeeded but was expected to fail\n");
        return 1;
    }
    const auto hex = format_hex64(*id);
    std::ofstream(work / "commit.hex") << hex << "\n";
    std::printf("import: ok commit %s (%s pins)\n", hex.c_str(), l.base_version.empty() ? "no" : "version");
    return 0;
}

sha256_t
read_commit_id(const fs::path &work)
{
    std::ifstream in(work / "commit.hex");
    std::string   hex;
    CHECK(static_cast<bool>(in >> hex));
    auto id = parse_hex64(hex);
    CHECK(id.has_value());
    return *id;
}

// Exact commit export, compared byte for byte with the independent fixture image.
void
check_export(const live_t &l, const fs::path &work, const sha256_t &id, const bytes_t &expected)
{
    auto local = local_store_t::open({work / "lineage", work / "external", false});
    CHECK(local.has_value());
    auto           s3 = open_s3(l);
    routed_store_t routed(*s3, **local);
    bytes_t        image;
    auto           r = export_commit(routed, id, engine_config_t{.base_verify = base_verify_t::on},
                                     [&](auto part) -> result_t<void> {
                               image.insert(image.end(), part.begin(), part.end());
                               return {};
                           });
    s3.reset();
    CHECK(r.has_value());
    CHECK(image == expected);
    CHECK(fs::is_empty(work / "external"));
    std::printf("export: %zu B equal to fixture, sha256 %s\n", image.size(),
                sha256_hex(image).value().c_str());
}

// Native H5Dread of /DS1 through the C adapter: lineage from the local directories, external files
// only from S3, verification on.
void
check_native(const live_t &l, const fs::path &work, const sha256_t &id, const bytes_t &expected,
             const bytes_t &base)
{
    const auto           ext     = l.external_prefix();
    const auto           keys    = immutable_keys(l);
    const auto           lineage = (work / "lineage").string(), external = (work / "external").string();
    const auto           hex = format_hex64(id);
    const os_s3_config_t cfg{l.bucket.c_str(),
                             l.region.c_str(),
                             nullptr,
                             ext.c_str(),
                             keys.empty() ? nullptr : keys.data(),
                             keys.size(),
                             0};
    os_store_t          *store = nullptr;
    CHECK(os_store_open_s3(&cfg, lineage.c_str(), external.c_str(), &store) == OS_OK && store);
    os_txn_t *t = nullptr;
    CHECK(os_begin_with_map(store, OS_COMMIT, hex.c_str(), nullptr, "logical.h5", 1, OS_MAP_FIXED, &t) ==
          OS_OK);
    hid_t                        p = H5Pcreate(H5P_FILE_ACCESS), f = H5I_INVALID_HID;
    std::array<std::int32_t, 16> data{};
    CHECK(p >= 0 && H5Pset_cache(p, 0, 0, 0, 0.0) >= 0 && H5Pset_fapl_objstore(p, t) >= 0);
    CHECK(os_open(t, p, &f) == OS_OK);
    const hid_t d = H5Dopen2(f, "/DS1", H5P_DEFAULT);
    CHECK(d >= 0);
    CHECK(H5Dread(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, data.data()) >= 0);
    CHECK(H5Dclose(d) >= 0);
    CHECK(os_close(t) == OS_OK && os_publish(t) == OS_REFUSED); // The view never publishes.
    CHECK(H5Pclose(p) >= 0);
    CHECK(os_abort(t) == OS_OK && os_free(&t) == OS_OK && !t);
    CHECK(os_store_free(&store) == OS_OK && !store);

    // Revision 1 changed [0,0] to 42. Every other element is the base value i+j.
    CHECK(le32(base, chunk) != 42 && data[0] == 42);
    CHECK(static_cast<std::uint32_t>(data[0]) == le32(expected, chunk));
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j)
            if (i || j) {
                CHECK(data[4 * i + j] == static_cast<std::int32_t>(i + j));
                CHECK(static_cast<std::uint32_t>(data[4 * i + j]) == le32(base, chunk + 4 * (4 * i + j)));
            }
    CHECK(fs::is_empty(work / "external"));
    std::printf("native H5Dread /DS1: [0,0]=%d, other 15 elements i+j, as in the fixture\n", data[0]);
}

int
do_read(const live_t &l, const fs::path &work)
{
    const auto f  = fixture();
    const auto id = read_commit_id(work);
    check_export(l, work, id, f.expected);
    check_native(l, work, id, f.expected, f.base);
    std::printf("read: ok (pid %d)\n", static_cast<int>(::getpid()));
    return 0;
}

// Repeat the reader in a fresh process, as a new run of this executable.
int
fresh_reader(const fs::path &work)
{
    const auto work_s = work.string();
    char       exe[] = "/proc/self/exe", mode[] = "read";
    char      *argv[] = {exe, mode, const_cast<char *>(work_s.c_str()), nullptr};
    pid_t      pid    = 0;
    CHECK(::posix_spawn(&pid, exe, nullptr, nullptr, argv, environ) == 0);
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    std::printf("fresh reader pid %d, parent pid %d\n", static_cast<int>(pid), static_cast<int>(::getpid()));
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

int
do_all(const live_t &l)
{
    const char *tmp = std::getenv("TMPDIR");
    auto        dir = std::string(tmp && *tmp ? tmp : "/tmp") + "/objstore_live_read_XXXXXX";
    CHECK(::mkdtemp(dir.data()) != nullptr);
    const fs::path work(dir);
    int            rc = do_import(l, work);
    if (!rc && l.expect_fail.empty())
        rc = do_read(l, work) ? 1 : fresh_reader(work);
    std::error_code ec;
    fs::remove_all(work, ec);
    return rc;
}
} // namespace

int
main(int argc, char **argv)
{
    int       rc  = 1;
    const int run = run_test_main([&] {
        const std::string_view mode = argc > 1 ? argv[1] : "all";
        if (mode == "emit") {
            CHECK(argc == 3);
            rc = emit(argv[2]);
            return;
        }
        if (env("OBJSTORE_LIVE_S3_KEY").empty()) {
            std::puts("SKIP: OBJSTORE_LIVE_S3_KEY not set");
            rc = 77;
            return;
        }
        const auto l = read_env();
        if (mode == "all") {
            CHECK(argc <= 2);
            rc = do_all(l);
        }
        else if (mode == "import") {
            CHECK(argc == 3);
            rc = do_import(l, argv[2]);
        }
        else if (mode == "read") {
            CHECK(argc == 3);
            rc = do_read(l, argv[2]);
        }
        else
            CHECK(false);
    });
    return run ? run : rc;
}
