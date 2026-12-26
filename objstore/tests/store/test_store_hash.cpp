#include <cstdlib>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <openssl/opensslv.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/provider.h>
#endif

#include "objstore/hash.hpp"
#include "objstore/object_store.hpp"
#include "store_test_common.hpp"

namespace {

using namespace objstore;
using namespace std::string_view_literals;

static_assert(std::is_abstract_v<object_store_t> && std::has_virtual_destructor_v<object_store_t>);

std::span<const std::byte>
bytes(std::string_view text)
{
    return std::as_bytes(std::span(text));
}

template <class T>
bool
has_error(const result_t<T> &result, errc_t code = errc_t::invalid_argument)
{
    return !result && result.error().code == code && !result.error().message.empty();
}

void
check_sha(std::string_view input, std::string_view expected)
{
    const auto digest = sha256(bytes(input));
    CHECK(digest && format_hex64(*digest) == expected);
    CHECK(sha256_hex(bytes(input)) == expected);
    CHECK(parse_hex64(expected) == *digest);
}

void
test_hashes()
{
    check_sha("", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    check_sha("abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    check_sha(std::string(1'000'000, 'a'),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    CHECK(crc32c({}) == 0);
    CHECK(crc32c(bytes("123456789")) == 0xE3069283u);
    // RFC 3720 B.4 vectors, then every alignment and tail length against a bitwise reference, so the
    // hardware path (8-byte words plus a byte tail) and the table path must agree exactly.
    CHECK(crc32c(std::vector<std::byte>(32, std::byte{0})) == 0x8A9136AAu);
    CHECK(crc32c(std::vector<std::byte>(32, std::byte{0xff})) == 0x62A8AB43u);
    {
        auto reference = [](std::span<const std::byte> data) {
            std::uint32_t crc = 0xFFFFFFFFu;
            for (auto b : data) {
                crc ^= std::to_integer<std::uint32_t>(b);
                for (int bit = 0; bit < 8; ++bit)
                    crc = (crc >> 1) ^ ((crc & 1) ? 0x82F63B78u : 0u);
            }
            return crc ^ 0xFFFFFFFFu;
        };
        std::vector<std::byte> data(200);
        for (std::size_t i = 0; i < data.size(); ++i)
            data[i] = std::byte(static_cast<unsigned char>(i * 131 + 7));
        for (std::size_t offset = 0; offset < 9; ++offset)
            for (std::size_t size = 0; offset + size <= data.size(); ++size) {
                const auto part = std::span<const std::byte>(data).subspan(offset, size);
                CHECK(crc32c(part) == reference(part));
            }
    }

    const auto first  = mint_id128();
    const auto second = mint_id128();
    CHECK(first && !is_all_zero(*first));
    CHECK(second && !is_all_zero(*second));
    CHECK(*first != *second);
    CHECK(parse_hex32(format_hex32(*first)) == *first);
}

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
void
test_openssl_errors()
{
    // The null provider disables automatic fallback to the default provider.
    // Use a fresh thread-local context so neither SHA-256 nor a seeded RNG is cached.
    std::unique_ptr<OSSL_LIB_CTX, decltype(&OSSL_LIB_CTX_free)> ctx(OSSL_LIB_CTX_new(), OSSL_LIB_CTX_free);
    CHECK(ctx);
    std::unique_ptr<OSSL_PROVIDER, decltype(&OSSL_PROVIDER_unload)> provider(
        OSSL_PROVIDER_load(ctx.get(), "null"), OSSL_PROVIDER_unload);
    CHECK(provider);
    auto *previous = OSSL_LIB_CTX_set0_default(ctx.get());
    CHECK(previous);
    const auto digest = sha256(bytes("abc"));
    const auto hex    = sha256_hex(bytes("abc"));
    const auto id     = mint_id128();
    OSSL_LIB_CTX_set0_default(previous);
    ERR_clear_error();
    CHECK(has_error(digest, errc_t::io_error));
    CHECK(has_error(hex, errc_t::io_error));
    CHECK(has_error(id, errc_t::io_error));
}
#endif

void
reject_hex64(std::string_view text)
{
    CHECK(!is_lower_hex64(text));
    CHECK(has_error(parse_hex64(text)));
    CHECK(has_error(validate_object_id(text)));
}

void
test_hex()
{
    const std::string hex32 = "00112233445566778899aabbccddeeff";
    const std::string hex64 = hex32 + hex32;
    const auto        id    = parse_hex32(hex32);
    const auto        hash  = parse_hex64(hex64);
    CHECK(id && id->front() == 0 && id->back() == 0xff && format_hex32(*id) == hex32);
    CHECK(hash && format_hex64(*hash) == hex64);
    CHECK(is_lower_hex64(hex64));
    CHECK(validate_object_id(hex64));
    CHECK(validate_object_id(std::string(64, '0')));
    CHECK(is_all_zero(id128_t{}));
    CHECK(is_all_zero(sha256_t{}));

    for (auto size : {0, 63, 65})
        reject_hex64(std::string(size, 'a'));
    for (auto size : {0, 31, 33})
        CHECK(has_error(parse_hex32(std::string(size, 'a'))));
    for (char bad : "ABCDEFg:/ `\xff"sv) {
        reject_hex64(bad + hex64.substr(1));
        reject_hex64(hex64.substr(1) + bad);
        CHECK(has_error(parse_hex32(bad + hex32.substr(1))));
        CHECK(has_error(parse_hex32(hex32.substr(1) + bad)));
    }
    reject_hex64(hex64.substr(1) + '\0');
    CHECK(has_error(parse_hex32(hex32.substr(1) + '\0')));
}

void
test_names()
{
    CHECK(kind_prefix(immutable_kind_t::pack) == "packs");
    CHECK(kind_prefix(immutable_kind_t::node) == "nodes");
    CHECK(kind_prefix(immutable_kind_t::commit) == "commits");
    for (auto size : {1, 251, 252, 253, 254, 255})
        CHECK(validate_branch_name(std::string(size, 'b')));
    CHECK(validate_branch_name("-_Az.09.."));
    CHECK(has_error(validate_branch_name(std::string(256, 'b'))));
    for (auto bad : {""sv, "."sv, ".."sv, ".main"sv, "a/b"sv, "a\\b"sv, "a\0b"sv, "a b"sv, "@"sv, "é"sv})
        CHECK(has_error(validate_branch_name(bad)));

    CHECK(validate_external_key("a"));
    CHECK(validate_external_key(".bases/測試/.../sample 1.h5"));
    CHECK(validate_external_key("\xc2\x80\xe0\xa0\x80\xed\x9f\xbf\xf0\x90\x80\x80\xf4\x8f\xbf\xbf"));
    CHECK(validate_external_key(std::string(4094, 'a') + "\xc3\xa9"));
    CHECK(has_error(validate_external_key(std::string(4095, 'a') + "\xc3\xa9")));
    for (auto bad : {""sv, "/"sv, "/a"sv, "a/"sv, "a//b"sv, "."sv, ".."sv, "./a"sv, "a/.."sv, "a/./b"sv,
                     "a/../b"sv, "a\\b"sv, "a\0b"sv})
        CHECK(has_error(validate_external_key(bad)));
    // Stray, truncated, bad continuation, overlong, surrogate and out-of-range UTF-8.
    for (auto bad :
         {"\x80", "\xc2", "\xe1\x80", "\xf1\x80\x80", "\xc2x", "\xe1\x80x", "\xc0\xaf", "\xe0\x9f\xbf",
          "\xf0\x8f\xbf\xbf", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80"})
        CHECK(has_error(validate_external_key(bad)));
}

void
test_scratch_dir()
{
    std::filesystem::path root;
    {
        objstore_test::scratch_dir_t dir("store_hash");
        root = dir.lineage_root().parent_path();
        CHECK(dir.lineage_root() == root / "lineage");
        CHECK(dir.external_root() == root / "external");
        CHECK(!std::filesystem::exists(dir.lineage_root()));
        CHECK(std::filesystem::is_directory(dir.external_root()));

        // Use stand-ins under our own scratch root, never a real checkout.
        namespace fs = std::filesystem;
        fs::create_directory(root / "repos");
        fs::create_directory(root / "worktrees");
        fs::create_directory_symlink(root / "worktrees", root / "alias");
        const char       *tmp        = std::getenv("TMPDIR");
        const bool        was_set    = tmp != nullptr;
        const std::string saved      = tmp ? tmp : "";
        const auto        check_base = [](const fs::path &base, const fs::path &expected) {
            CHECK(::setenv("TMPDIR", base.c_str(), 1) == 0);
            objstore_test::scratch_dir_t nested("store_hash");
            CHECK(nested.lineage_root().parent_path().parent_path() == expected);
        };
        const auto build = fs::canonical(OBJSTORE_TEST_DIR);
        check_base(root, root);
        check_base(fs::relative(root / "repos"), build);
        check_base(root / "alias", build);
        CHECK((was_set ? ::setenv("TMPDIR", saved.c_str(), 1) : ::unsetenv("TMPDIR")) == 0);
    }
    CHECK(!std::filesystem::exists(root));
}

} // namespace

int
main()
{
    return objstore_test::run_test_main([] {
        test_hashes();
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        test_openssl_errors();
#endif
        test_hex();
        test_names();
        test_scratch_dir();
    });
}
