// Experimental read-only HDF5 VFD plugin "scoped": reads one immutable scoped snapshot from native S3.
// See H5.md. Name: scoped://BUCKET/REGION/LINEAGE/ROOT. LINEAGE may contain slashes and is the key
// prefix above nodes/ and packs/. ROOT is the 64-digit directory digest printed by `scoped write`.
// Select with HDF5_DRIVER=scoped and HDF5_PLUGIN_PATH. Optional HDF5_DRIVER_CONFIG keys, ';' separated:
//   loopback-port=N  anonymous HTTP to 127.0.0.1 (offline fixtures only; the default is signed HTTPS)
//   cache_pages=N    reader page cache, 0..65536 pages of 4 KiB (default 1024)
//   meta_bytes=N     reader metadata cache, 0..67108864 bytes (default 262144)
// Credentials come from the native S3 chain (AWS_PROFILE and friends). HDF5_SCOPED_STATS=1 writes one
// JSON line to stderr when a file closes.
// Environment, read at open and invalid values fail the open:
//   SCOPED_WINDOW_KIB  0 (default, demand reads only) or a power of two from 4 to 4096. A miss on a pack
//                      is widened to this many KiB, demand included, when the next logical pages are the
//                      next physical pages of the same pack and inside the same child. 4 equals 0.
//   SCOPED_ADAPTIVE    1 for feedback-driven read-ahead (requires zero fixed window), 0 by default.
//   SCOPED_CACHE_MIB   page cache size, 4..128 (default 4). Cannot be combined with cache_pages=.
//   SCOPED_META_KIB    mapping cache size, 0..65536 (default 256). Cannot be combined with meta_bytes=.
//   SCOPED_STATS=1     on file close write one stderr line `SCOPED_STATS {json}` (see SWEEP.md).
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "H5PLextern.h"

#include "objstore/s3_store.hpp"
#include "scoped.hpp"
#include "store/s3_transport.hpp"

#ifndef OBJSTORE_WITH_S3
#error "the scoped HDF5 plugin needs the native S3 store (OBJSTORE_WITH_S3)"
#endif

namespace {
using namespace scoped;

struct options_t {
    unsigned         loopback_port = 0;
    reader_options_t reader;
    unsigned         window_kib = 0, cache_mib = 4;
};

struct location_t {
    std::string bucket, region, lineage;
    sha256_t    root{};
};

struct http_counts_t {
    std::atomic<u64> head{0}, get{0}, body_bytes{0};
};

// Counts HEAD and GET on the calling thread only. Nothing is installed unless statistics are on.
class http_scope_t {
  public:
    explicit http_scope_t(http_counts_t *counts) noexcept : active_(counts != nullptr)
    {
        if (active_)
            previous_ = m7_s3::set_http_sink({admit, record, counts, false, 1});
    }
    ~http_scope_t()
    {
        if (active_)
            m7_s3::set_http_sink(previous_);
    }
    http_scope_t(const http_scope_t &)            = delete;
    http_scope_t &operator=(const http_scope_t &) = delete;

  private:
    static bool
    admit(m7_s3::http_method_t, void *) noexcept
    {
        return true;
    }
    static void
    record(const m7_s3::http_exchange_t &x, void *user) noexcept
    {
        auto &c = *static_cast<http_counts_t *>(user);
        if (x.method == m7_s3::http_method_t::head)
            ++c.head;
        else if (x.method == m7_s3::http_method_t::get)
            ++c.get;
        c.body_bytes += x.response_body_bytes;
    }
    bool               active_;
    m7_s3::http_sink_t previous_{};
};

u64
parse_number(std::string_view value, u64 limit, const char *key)
{
    u64        n          = 0;
    const auto end        = value.data() + value.size();
    const auto [stop, ec] = std::from_chars(value.data(), end, n);
    if (value.empty() || ec != std::errc{} || stop != end || (value.size() > 1 && value[0] == '0') ||
        n > limit)
        throw std::invalid_argument(std::string("invalid ") + key);
    return n;
}

// Unset means `fallback`. Anything else must be a plain decimal number.
u64
env_number(const char *name, u64 fallback, bool &set)
{
    const char *value = std::getenv(name);
    set               = value != nullptr;
    return value ? parse_number(value, 1u << 20, name) : fallback;
}

options_t
parse_options(std::string_view text)
{
    options_t  options;
    bool       port = false, pages = false, meta = false;
    bool       window_set = false, cache_set = false, meta_set = false;
    const auto window = env_number("SCOPED_WINDOW_KIB", 0, window_set);
    if (window && (window < 4 || window > 4096 || (window & (window - 1))))
        throw std::invalid_argument("SCOPED_WINDOW_KIB must be 0 or a power of two from 4 to 4096");
    bool       adaptive_set = false;
    const auto adaptive     = env_number("SCOPED_ADAPTIVE", 0, adaptive_set);
    if (adaptive > 1 || (adaptive && window))
        throw std::invalid_argument(
            "SCOPED_ADAPTIVE must be 0 or 1 and requires a zero fixed window when enabled");
    options.reader.adaptive = adaptive != 0;
    const auto cache        = env_number("SCOPED_CACHE_MIB", 4, cache_set);
    if (cache < 4 || cache > 128)
        throw std::invalid_argument("SCOPED_CACHE_MIB must be 4..128");
    const auto meta_kib = env_number("SCOPED_META_KIB", options.reader.meta_cache_bytes / 1024, meta_set);
    if (meta_kib > 65536)
        throw std::invalid_argument("SCOPED_META_KIB must be 0..65536");
    options.reader.meta_cache_bytes    = meta_kib * 1024;
    options.window_kib                 = static_cast<unsigned>(window);
    options.cache_mib                  = static_cast<unsigned>(cache);
    options.reader.page_cache_pages    = cache * 256;
    options.reader.readahead_pages     = window / 4;
    options.reader.range_confirms_size = true; // s3_store_t checks 206 and the exact Content-Range total
    while (!text.empty()) {
        const auto sep   = text.find(';');
        const auto field = text.substr(0, sep);
        if (field.starts_with("loopback-port=") && !port) {
            options.loopback_port =
                static_cast<unsigned>(parse_number(field.substr(14), 65535, "loopback-port"));
            if (!options.loopback_port)
                throw std::invalid_argument("invalid loopback-port");
            port = true;
        }
        else if (field.starts_with("cache_pages=") && !pages) {
            if (cache_set)
                throw std::invalid_argument("cache_pages conflicts with SCOPED_CACHE_MIB");
            options.reader.page_cache_pages = parse_number(field.substr(12), 65536, "cache_pages");
            options.cache_mib               = static_cast<unsigned>(options.reader.page_cache_pages / 256);
            pages                           = true;
        }
        else if (field.starts_with("meta_bytes=") && !meta) {
            if (meta_set)
                throw std::invalid_argument("meta_bytes conflicts with SCOPED_META_KIB");
            options.reader.meta_cache_bytes = parse_number(field.substr(11), 64u << 20, "meta_bytes");
            meta                            = true;
        }
        else
            throw std::invalid_argument("unknown, duplicate or empty scoped option");
        if (sep == std::string_view::npos)
            break;
        text.remove_prefix(sep + 1);
    }
    if (options.reader.readahead_pages > options.reader.page_cache_pages)
        throw std::invalid_argument("SCOPED_WINDOW_KIB exceeds the page cache");
    return options;
}

bool
valid_bucket(std::string_view b)
{
    return b.size() >= 3 && b.size() <= 63 && !b.starts_with('-') && !b.ends_with('-') &&
           !b.starts_with('.') && !b.ends_with('.') && !b.contains("..") &&
           b.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") == std::string_view::npos;
}

bool
valid_region(std::string_view r)
{
    return !r.empty() && r.size() <= 63 && !r.starts_with('-') && !r.ends_with('-') &&
           r.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string_view::npos;
}

location_t
parse_location(std::string_view name)
{
    constexpr std::string_view scheme = "scoped://";
    if (!name.starts_with(scheme))
        throw std::invalid_argument("expected scoped://BUCKET/REGION/LINEAGE/ROOT");
    const auto rest   = name.substr(scheme.size());
    const auto first  = rest.find('/');
    const auto second = first == std::string_view::npos ? first : rest.find('/', first + 1);
    const auto last   = rest.rfind('/');
    // LINEAGE needs at least one character between the second and the last slash.
    if (second == std::string_view::npos || last <= second + 1)
        throw std::invalid_argument("expected scoped://BUCKET/REGION/LINEAGE/ROOT");
    location_t loc;
    loc.bucket  = rest.substr(0, first);
    loc.region  = rest.substr(first + 1, second - first - 1);
    loc.lineage = rest.substr(second + 1, last - second - 1);
    if (!valid_bucket(loc.bucket))
        throw std::invalid_argument("invalid S3 bucket");
    if (!valid_region(loc.region))
        throw std::invalid_argument("invalid S3 region");
    if (!validate_external_key(loc.lineage) ||
        loc.lineage.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~/") != std::string::npos)
        throw std::invalid_argument("invalid lineage prefix");
    const auto root = parse_hex64(rest.substr(last + 1));
    if (!root || is_all_zero(*root))
        throw std::invalid_argument("ROOT must be a nonzero lowercase 64-digit hexadecimal digest");
    loc.root = *root;
    return loc;
}

struct file_t : H5FD_t {
    std::string   name;
    unsigned      loopback_port = 0;
    sha256_t      root{};
    haddr_t       eoa = 0, eof = 0;
    bool          emit_stats = false, scoped_stats = false, adaptive = false;
    unsigned      window_kib = 0, cache_mib = 0;
    std::size_t   meta_cache_bytes = 0;
    u64           read_calls = 0, read_bytes = 0;
    http_counts_t http;
    // The reader borrows the store, so declare the store first and it is destroyed last.
    std::unique_ptr<s3_store_t> store;
    std::unique_ptr<reader_t>   reader;
};

bool
stats_enabled() noexcept
{
    const char *value = std::getenv("HDF5_SCOPED_STATS");
    return value && std::string_view(value) == "1";
}

bool
scoped_stats_enabled() noexcept
{
    const char *value = std::getenv("SCOPED_STATS");
    return value && std::string_view(value) == "1";
}

void
write_scoped_stats(const file_t &f) noexcept
{
    if (!f.reader)
        return;
    const auto &s = f.reader->stats;
    std::fprintf(stderr,
                 "SCOPED_STATS {\"metadata_gets\":%llu,\"pack_heads\":%llu,\"range_gets\":%llu,"
                 "\"metadata_bytes\":%llu,\"payload_bytes\":%llu,\"useful_bytes\":%llu,"
                 "\"page_misses\":%llu,\"page_hits\":%llu,\"window_kib\":%u,\"cache_mib\":%u,"
                 "\"meta_kib\":%zu,\"meta_cache_bytes\":%zu,\"adaptive\":%d,"
                 "\"spec_pages\":%llu,\"spec_hits\":%llu,\"spec_evictions\":%llu,\"spec_fallbacks\":%llu,"
                 "\"window_grows\":%llu,\"window_shrinks\":%llu,\"window_resets\":%llu,"
                 "\"peak_window_kib\":%llu,\"final_window_kib\":%zu}\n",
                 (unsigned long long)s.metadata_gets, (unsigned long long)s.pack_heads,
                 (unsigned long long)s.range_gets, (unsigned long long)s.metadata_bytes,
                 (unsigned long long)s.payload_bytes, (unsigned long long)s.useful_bytes,
                 (unsigned long long)s.page_misses, (unsigned long long)s.page_hits, f.window_kib,
                 f.cache_mib, f.meta_cache_bytes / 1024, f.meta_cache_bytes, f.adaptive,
                 (unsigned long long)s.spec_pages, (unsigned long long)s.spec_hits,
                 (unsigned long long)s.spec_evictions, (unsigned long long)s.spec_fallbacks,
                 (unsigned long long)s.window_grows, (unsigned long long)s.window_shrinks,
                 (unsigned long long)s.window_resets, (unsigned long long)s.peak_window_pages * 4,
                 f.reader->readahead_pages() * 4);
}

void
write_stats(const file_t &f) noexcept
{
    if (!f.reader)
        return;
    const auto &s = f.reader->stats;
    std::fprintf(
        stderr,
        "{\"scoped\":{\"read_calls\":%llu,\"read_bytes\":%llu,\"meta_hits\":%llu,\"meta_misses\":%llu,"
        "\"page_hits\":%llu,\"page_misses\":%llu,\"runs\":%llu,\"meta_evictions\":%llu,"
        "\"page_evictions\":%llu,\"http_head\":%llu,\"http_get\":%llu,\"http_body_bytes\":%llu}}\n",
        (unsigned long long)f.read_calls, (unsigned long long)f.read_bytes, (unsigned long long)s.meta_hits,
        (unsigned long long)s.meta_misses, (unsigned long long)s.page_hits, (unsigned long long)s.page_misses,
        (unsigned long long)s.runs, (unsigned long long)f.reader->meta_evictions(),
        (unsigned long long)f.reader->page_evictions(), (unsigned long long)f.http.head.load(),
        (unsigned long long)f.http.get.load(), (unsigned long long)f.http.body_bytes.load());
}

herr_t
report(const char *function, hid_t minor, const char *message) noexcept
{
    H5Epush2(H5E_DEFAULT, __FILE__, function, __LINE__, H5E_ERR_CLS, H5E_VFL, minor, "%s", message);
    return -1;
}

H5FD_t *
open_file(const char *name, unsigned flags, hid_t fapl, haddr_t maxaddr) noexcept
try {
    if (!name || !*name || flags != H5F_ACC_RDONLY || !maxaddr || maxaddr > HADDR_MAX)
        throw std::invalid_argument(
            "scoped requires a name, read-only access without SWMR, and a valid address limit");
    std::string config;
    if (const auto len = H5Pget_driver_config_str(fapl, nullptr, 0); len < 0 || len > 512)
        throw std::invalid_argument("invalid scoped configuration");
    else if (len > 0) {
        config.resize(static_cast<std::size_t>(len) + 1);
        if (H5Pget_driver_config_str(fapl, config.data(), config.size()) != len)
            throw std::invalid_argument("invalid scoped configuration");
        config.resize(static_cast<std::size_t>(len));
    }
    const auto options = parse_options(config);
    const auto loc     = parse_location(name);

    auto file              = std::make_unique<file_t>();
    file->name             = name;
    file->loopback_port    = options.loopback_port;
    file->root             = loc.root;
    file->emit_stats       = stats_enabled();
    file->scoped_stats     = scoped_stats_enabled();
    file->adaptive         = options.reader.adaptive;
    file->window_kib       = options.window_kib;
    file->cache_mib        = options.cache_mib;
    file->meta_cache_bytes = options.reader.meta_cache_bytes;
    http_scope_t scope(file->emit_stats ? &file->http : nullptr);

    s3_store_config_t cfg;
    cfg.bucket                 = loc.bucket;
    cfg.region                 = loc.region;
    cfg.lineage_prefix         = loc.lineage;
    cfg.external_prefix        = loc.lineage + "-external"; // never read, but must differ from the lineage
    cfg.loopback_port          = options.loopback_port;
    cfg.check_pack_size_on_get = true;
    file->store                = take(s3_store_t::open(cfg));
    file->reader               = std::make_unique<reader_t>(*file->store, options.reader);
    // Fetch the root now so a wrong ROOT fails the open and the EOF is fixed for this reader.
    file->eof = file->reader->directory(loc.root)->eof;
    if (file->eof > maxaddr)
        throw std::invalid_argument("snapshot EOF exceeds the address limit");
    return file.release();
}
catch (const std::exception &e) {
    report(__func__, H5E_CANTOPENFILE, e.what());
    return nullptr;
}
catch (...) {
    report(__func__, H5E_CANTOPENFILE, "unexpected scoped open failure");
    return nullptr;
}

herr_t
close_file(H5FD_t *file) noexcept
{
    auto *f = static_cast<file_t *>(file);
    if (f && f->emit_stats)
        write_stats(*f);
    if (f && f->scoped_stats)
        write_scoped_stats(*f);
    delete f;
    return 0;
}

int
compare(const H5FD_t *a, const H5FD_t *b) noexcept
{
    const auto &x     = *static_cast<const file_t *>(a);
    const auto &y     = *static_cast<const file_t *>(b);
    const auto  order = std::tie(x.name, x.loopback_port) <=> std::tie(y.name, y.loopback_port);
    return order < 0 ? -1 : order > 0 ? 1 : 0;
}

haddr_t
get_eoa(const H5FD_t *file, H5FD_mem_t) noexcept
{
    return static_cast<const file_t *>(file)->eoa;
}
haddr_t
get_eof(const H5FD_t *file, H5FD_mem_t) noexcept
{
    return static_cast<const file_t *>(file)->eof;
}

herr_t
set_eoa(H5FD_t *file, H5FD_mem_t, haddr_t addr) noexcept
{
    if (addr > file->maxaddr)
        return report(__func__, H5E_OVERFLOW, "EOA exceeds the scoped address limit");
    static_cast<file_t *>(file)->eoa = addr;
    return 0;
}

herr_t
read_file(H5FD_t *file, H5FD_mem_t, hid_t, haddr_t addr, size_t size, void *buf) noexcept
try {
    auto &f = *static_cast<file_t *>(file);
    if ((!buf && size) || addr > f.eof || size > f.eof - addr)
        return report(__func__, H5E_OVERFLOW, "scoped read outside the snapshot");
    http_scope_t scope(f.emit_stats ? &f.http : nullptr);
    if (size)
        f.reader->read(f.root, addr, std::span(static_cast<std::byte *>(buf), size));
    ++f.read_calls;
    f.read_bytes += size;
    return 0;
}
catch (const std::exception &e) {
    return report(__func__, H5E_READERROR, e.what());
}
catch (...) {
    return report(__func__, H5E_READERROR, "unexpected scoped read failure");
}

herr_t
write_file(H5FD_t *, H5FD_mem_t, hid_t, haddr_t, size_t, const void *) noexcept
{
    return report(__func__, H5E_WRITEERROR, "scoped is read-only");
}

herr_t
truncate_file(H5FD_t *, hid_t, bool) noexcept
{
    return report(__func__, H5E_WRITEERROR, "scoped cannot truncate");
}

herr_t
delete_file(const char *, hid_t) noexcept
{
    return report(__func__, H5E_UNSUPPORTED, "scoped cannot delete");
}

const H5FD_class_t driver = [] {
    H5FD_class_t cls{};
    cls.version   = H5FD_CLASS_VERSION;
    cls.value     = static_cast<H5FD_class_value_t>(516); // Experimental; objstore uses 514 and 515.
    cls.name      = "scoped";
    cls.maxaddr   = HADDR_MAX;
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
