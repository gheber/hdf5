#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <memory>
#include <vector>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

#include "H5PLextern.h"

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#ifdef OBJSTORE_WITH_S3
#include "objstore/s3_store.hpp"
#endif

namespace {

using namespace objstore;

constexpr haddr_t       max_address    = HADDR_MAX;
constexpr std::uint64_t cache_unit     = 64 * 1024;
constexpr std::uint64_t cache_limit    = 128 * 1024 * 1024;
constexpr std::size_t   cache_pages    = 16; // Omitted cache_bytes: the historical 16 native pages.
constexpr std::uint64_t prefetch_chunk = 1024 * 1024;

struct options_t {
    sha256_t          commit{};
    std::string_view  region;
    unsigned          loopback_port    = 0;
    page_validation_t validation       = page_validation_t::strict;
    page_locality_t   locality         = page_locality_t::normal;
    bool              have_cache_bytes = false;
    std::uint64_t     cache_bytes      = 0;
    std::uint64_t     prefetch_bytes   = 0;
};

// Canonical decimal digits only: no sign, space, hex or leading zero. Reject overflow before use.
std::uint64_t
parse_size(std::string_view value, const char *key)
{
    std::uint64_t bytes   = 0;
    const auto    end     = value.data() + value.size();
    const auto [stop, ec] = std::from_chars(value.data(), end, bytes);
    if (value.empty() || ec != std::errc{} || stop != end || (value.size() > 1 && value[0] == '0') ||
        !std::isdigit(static_cast<unsigned char>(value[0])) || bytes > cache_limit || bytes % cache_unit != 0)
        throw std::invalid_argument(std::string("expected ") + key +
                                    " as decimal digits, a multiple of 65536, at most 134217728");
    return bytes;
}

options_t
parse_options(std::string_view text)
{
    options_t options;
    bool      have_commit = false, have_validation = false, have_bytes = false, have_locality = false,
         have_prefetch = false;
    for (;;) {
        const auto separator = text.find(';');
        auto       field     = text.substr(0, separator);
        if (field.starts_with("commit=") && !have_commit) {
            const auto id = parse_hex64(field.substr(7));
            if (!id || is_all_zero(*id))
                throw std::invalid_argument("expected a nonzero lowercase 64-digit commit ID");
            options.commit = *id;
            have_commit    = true;
        }
        else if (field.starts_with("region=") && options.region.empty()) {
            const auto region = field.substr(7);
            if (region.empty() || region.size() > 63 || region.starts_with('-') || region.ends_with('-') ||
                region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string_view::npos)
                throw std::invalid_argument("invalid S3 region");
            options.region = region;
        }
        else if (field.starts_with("loopback-port=") && options.loopback_port == 0) {
            const auto port = field.substr(14);
            const auto [end, ec] =
                std::from_chars(port.data(), port.data() + port.size(), options.loopback_port);
            if (ec != std::errc{} || end != port.data() + port.size() || port.size() > 5 ||
                options.loopback_port == 0 || options.loopback_port > 65535)
                throw std::invalid_argument("invalid loopback port");
        }
        else if (field.starts_with("validation=") && !have_validation) {
            // Exact lowercase words only. A repeated key is ambiguous even when the values agree.
            const auto value = field.substr(11);
            if (value == "strict")
                options.validation = page_validation_t::strict;
            else if (value == "reuse")
                options.validation = page_validation_t::reuse;
            else
                throw std::invalid_argument("expected validation=strict or validation=reuse");
            have_validation = true;
        }
        else if (field.starts_with("cache_bytes=") && !have_bytes) {
            options.cache_bytes      = parse_size(field.substr(12), "cache_bytes");
            options.have_cache_bytes = true;
            have_bytes               = true;
        }
        else if (field.starts_with("prefetch_bytes=") && !have_prefetch) {
            options.prefetch_bytes = parse_size(field.substr(15), "prefetch_bytes");
            have_prefetch          = true;
        }
        else if (field.starts_with("locality=") && !have_locality) {
            const auto value = field.substr(9);
            if (value == "normal")
                options.locality = page_locality_t::normal;
            else if (value == "prefix")
                options.locality = page_locality_t::prefix;
            else
                throw std::invalid_argument("expected locality=normal or locality=prefix");
            have_locality = true;
        }
        else
            throw std::invalid_argument("unknown, duplicate, or empty objstore option");
        if (separator == std::string_view::npos)
            break;
        text.remove_prefix(separator + 1);
    }
    if (!have_commit)
        throw std::invalid_argument("commit is required");
    return options;
}

struct file_t : H5FD_t {
    std::string       name;
    std::string       region;
    unsigned          loopback_port;
    page_validation_t validation;
    page_locality_t   locality;
    bool              have_cache_bytes;
    std::uint64_t     cache_bytes;
    std::uint64_t     prefetch_bytes;
    // The session borrows the store; reverse declaration order destroys it first.
    std::unique_ptr<object_store_t> store;
    std::unique_ptr<session_t>      session;
};

herr_t
report(const char *function, hid_t minor, const char *message) noexcept
{
    H5Epush2(H5E_DEFAULT, __FILE__, function, __LINE__, H5E_ERR_CLS, H5E_VFL, minor, "%s", message);
    return -1;
}

template <class T, class E>
T
require(std::expected<T, E> result)
{
    if (!result)
        throw std::runtime_error(result.error().message);
    return std::move(*result);
}

// Warms the logical prefix through the ordinary verified read path, in chunks of at most 1 MiB, clipped to
// EOF. The EOA is always restored first. A read or EOA error is not best effort: it is rethrown after the
// restore, so the open fails.
void
prefetch_prefix(session_t &session, std::uint64_t bytes)
{
    const auto  old_eoa = session.eoa();
    const auto  n       = std::min<std::uint64_t>(bytes, session.eof());
    std::string failure;
    try {
        if (n) {
            if (auto set = session.set_eoa(n); !set)
                failure = set.error().message;
            else {
                std::vector<std::byte> buf(static_cast<std::size_t>(std::min(prefetch_chunk, n)));
                for (std::uint64_t a = 0; a < n && failure.empty(); a += buf.size()) {
                    const auto len = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), n - a));
                    if (auto read = session.read(a, std::span(buf.data(), len)); !read)
                        failure = read.error().message;
                }
            }
        }
    }
    catch (const std::exception &e) {
        failure = e.what();
    }
    catch (...) {
        failure = "unexpected prefetch failure";
    }
    if (auto restored = session.set_eoa(old_eoa); !restored)
        throw std::runtime_error("prefetch could not restore the EOA: " + restored.error().message);
    if (!failure.empty())
        throw std::runtime_error(failure);
}

H5FD_t *
open_file(const char *name, unsigned flags, hid_t fapl, haddr_t maxaddr) noexcept
try {
    if (!name || !*name || flags != H5F_ACC_RDONLY || !maxaddr || maxaddr > max_address)
        throw std::invalid_argument(
            "objstore requires a name, read-only access without SWMR, and a valid address limit");

    std::array<char, 192> info{};
    const auto            len = H5Pget_driver_config_str(fapl, info.data(), info.size());
    if (len <= 0 || static_cast<std::size_t>(len) >= info.size())
        throw std::invalid_argument("missing or oversized objstore configuration");
    const auto             options = parse_options({info.data(), static_cast<std::size_t>(len)});
    const std::string_view location(name);
    auto                   file = std::make_unique<file_t>();
    file->region                = options.region;
    file->loopback_port         = options.loopback_port;
    file->validation            = options.validation;
    file->locality              = options.locality;
    file->have_cache_bytes      = options.have_cache_bytes;
    file->cache_bytes           = options.cache_bytes;
    file->prefetch_bytes        = options.prefetch_bytes;
    if (location.starts_with("s3://")) {
#ifdef OBJSTORE_WITH_S3
        const auto slash = location.find('/', 5);
        if (slash == std::string_view::npos || slash == 5 || options.region.empty())
            throw std::invalid_argument("expected s3://bucket/prefix and region=REGION");
        const auto bucket = location.substr(5, slash - 5);
        const auto prefix = location.substr(slash + 1);
        if (bucket.size() < 3 || bucket.size() > 63 || bucket.starts_with('-') || bucket.ends_with('-') ||
            bucket.starts_with('.') || bucket.ends_with('.') || bucket.contains("..") ||
            bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") != std::string_view::npos)
            throw std::invalid_argument("invalid S3 bucket");
        if (!validate_external_key(prefix) ||
            prefix.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~/") !=
                std::string_view::npos)
            throw std::invalid_argument("invalid S3 prefix");
        s3_store_config_t cfg;
        cfg.bucket         = bucket;
        cfg.region         = options.region;
        cfg.lineage_prefix = prefix;
        if (prefix == "external" || prefix.starts_with("external/"))
            cfg.external_prefix = "lineage";
        cfg.loopback_port          = options.loopback_port;
        cfg.check_pack_size_on_get = true;
        file->name                 = location;
        file->store                = require(s3_store_t::open(cfg));
#else
        throw std::invalid_argument("objstore was built without S3 support");
#endif
    }
    else {
        if (location.contains("://") || !options.region.empty() || options.loopback_port)
            throw std::invalid_argument("invalid local store name or S3 options for local storage");
        const auto path = std::filesystem::absolute(name);
        file->name      = path.native();
        file->store     = require(local_store_t::open_immutable_reader(path));
    }
    engine_config_t config;
    // Omitted: exactly 16 native pages whatever the geometry. Explicit zero: no cache (the engine reads a
    // zero byte budget as "unset", so leave page_cache_max at zero). Explicit N: the engine derives N / page
    // size.
    config.page_cache_max   = options.have_cache_bytes ? 0 : cache_pages;
    config.page_cache_bytes = static_cast<std::size_t>(options.cache_bytes);
    config.page_validation  = options.validation;
    config.page_locality    = options.locality;
    file->session           = require(session_t::open_commit(*file->store, options.commit, config));
    if (file->session->eof() > maxaddr)
        throw std::invalid_argument("commit EOF exceeds the address limit");
    if (options.prefetch_bytes) {
        // Effective payload capacity: what the cache can retain for this commit's page size.
        const auto page = file->session->page_size();
        const auto capacity =
            options.have_cache_bytes ? options.cache_bytes / page * page : cache_pages * page;
        if (options.prefetch_bytes > capacity)
            throw std::invalid_argument("prefetch_bytes exceeds the page cache payload capacity");
        prefetch_prefix(*file->session, options.prefetch_bytes);
    }
    return file.release();
}
catch (const std::exception &e) {
    report(__func__, H5E_CANTOPENFILE, e.what());
    return nullptr;
}
catch (...) {
    report(__func__, H5E_CANTOPENFILE, "unexpected objstore open failure");
    return nullptr;
}

herr_t
close_file(H5FD_t *file) noexcept
{
    delete static_cast<file_t *>(file);
    return 0;
}

int
compare(const H5FD_t *a, const H5FD_t *b) noexcept
{
    const auto key = [](const H5FD_t *ptr) {
        const auto &f = *static_cast<const file_t *>(ptr);
        return std::tie(f.name, f.region, f.loopback_port, f.validation, f.locality, f.have_cache_bytes,
                        f.cache_bytes, f.prefetch_bytes, f.session->pinned_commit());
    };
    const auto order = key(a) <=> key(b);
    return order < 0 ? -1 : order > 0 ? 1 : 0;
}

haddr_t
get_eoa(const H5FD_t *file, H5FD_mem_t) noexcept
{
    return static_cast<const file_t *>(file)->session->eoa();
}

haddr_t
get_eof(const H5FD_t *file, H5FD_mem_t) noexcept
{
    return static_cast<const file_t *>(file)->session->eof();
}

herr_t
set_eoa(H5FD_t *file, H5FD_mem_t, haddr_t addr) noexcept
try {
    if (addr > file->maxaddr)
        return report(__func__, H5E_OVERFLOW, "EOA exceeds the objstore address limit");
    auto result = static_cast<file_t *>(file)->session->set_eoa(addr);
    return result ? 0 : report(__func__, H5E_BADVALUE, result.error().message.c_str());
}
catch (...) {
    return report(__func__, H5E_BADVALUE, "unexpected objstore EOA failure");
}

herr_t
read_file(H5FD_t *file, H5FD_mem_t, hid_t, haddr_t addr, size_t size, void *buf) noexcept
try {
    if ((!buf && size) || addr > file->maxaddr || size > file->maxaddr - addr)
        return report(__func__, H5E_OVERFLOW, "invalid objstore read buffer or address range");
    auto      &session = *static_cast<file_t *>(file)->session;
    const auto result =
        session.read(addr, size ? std::span(static_cast<std::byte *>(buf), size) : std::span<std::byte>{});
    return result ? 0 : report(__func__, H5E_READERROR, result.error().message.c_str());
}
catch (...) {
    return report(__func__, H5E_READERROR, "unexpected objstore read failure");
}

herr_t
write_file(H5FD_t *, H5FD_mem_t, hid_t, haddr_t, size_t, const void *) noexcept
{
    return report(__func__, H5E_WRITEERROR, "objstore is read-only");
}

herr_t
truncate_file(H5FD_t *, hid_t, bool) noexcept
{
    return report(__func__, H5E_WRITEERROR, "objstore cannot truncate");
}

herr_t
delete_file(const char *, hid_t) noexcept
{
    return report(__func__, H5E_UNSUPPORTED, "objstore cannot delete");
}

const H5FD_class_t driver = [] {
    H5FD_class_t cls{};
    cls.version   = H5FD_CLASS_VERSION;
    cls.value     = static_cast<H5FD_class_value_t>(515); // Experimental; the native adapter uses 514.
    cls.name      = "objstore";
    cls.maxaddr   = max_address;
    cls.fc_degree = H5F_CLOSE_WEAK;
    cls.open      = open_file;
    cls.close     = close_file;
    cls.cmp       = compare;
    cls.get_eoa   = get_eoa;
    cls.set_eoa   = set_eoa;
    cls.get_eof   = get_eof;
    cls.read      = read_file;
    cls.write     = write_file;
    cls.truncate  = truncate_file;
    cls.del       = delete_file;
    for (auto &type : cls.fl_map)
        type = H5FD_MEM_SUPER;
    return cls;
}();

} // namespace

H5PL_type_t
H5PLget_plugin_type(void)
{
    return H5PL_TYPE_VFD;
}

const void *
H5PLget_plugin_info(void)
{
    return &driver;
}
