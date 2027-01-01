#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

#include "H5PLextern.h"

#include "index_stats.hpp"
#include "vfd_metrics.hpp"

#ifdef OBJSTORE_METRICS_HOST
// Optional host export: stock HDF5 tools load this module without objperf.
extern "C" __attribute__((weak, visibility("default"))) objstore::vfd_metrics_t *
objperf_vfd_metrics_v1() noexcept;
#endif
#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#ifdef OBJSTORE_WITH_S3
#include "objstore/s3_store.hpp"
#include "store/s3_transport.hpp"
#endif

namespace {

using namespace objstore;

constexpr haddr_t       max_address    = HADDR_MAX;
constexpr std::uint64_t cache_unit     = 64 * 1024;
constexpr std::uint64_t cache_limit    = 128 * 1024 * 1024;
constexpr std::size_t   cache_pages    = 16; // Omitted cache_bytes: the historical 16 native pages.
constexpr std::uint64_t prefetch_chunk = k_prefetch_payload_bytes;
constexpr std::uint64_t probe_bytes    = 1024 * 1024;

struct options_t {
    sha256_t                   commit{};
    std::string_view           region;
    std::optional<std::string> endpoint;
    unsigned                   concurrency      = 1;
    unsigned                   loopback_port    = 0;
    page_validation_t          validation       = page_validation_t::strict;
    page_locality_t            locality         = page_locality_t::normal;
    bool                       have_cache_bytes = false;
    std::uint64_t              cache_bytes      = 0;
    std::uint64_t              prefetch_bytes   = 0;
    bool                       hot_readahead    = false;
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
         have_prefetch = false, have_concurrency = false, have_readahead = false;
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
        else if (field.starts_with("endpoint=") && !options.endpoint) {
            options.endpoint = field.substr(9);
            if (options.endpoint->empty())
                throw std::invalid_argument("empty S3 endpoint");
        }
        else if (field.starts_with("loopback-port=") && options.loopback_port == 0) {
            const auto port = field.substr(14);
            const auto [end, ec] =
                std::from_chars(port.data(), port.data() + port.size(), options.loopback_port);
            if (ec != std::errc{} || end != port.data() + port.size() || port.size() > 5 ||
                options.loopback_port == 0 || options.loopback_port > 65535)
                throw std::invalid_argument("invalid loopback port");
        }
        else if (field.starts_with("concurrency=") && !have_concurrency) {
            const auto value = field.substr(12);
            if (value.size() != 1 || value.front() < '1' || value.front() > '4')
                throw std::invalid_argument("expected concurrency=1, 2, 3 or 4");
            options.concurrency = static_cast<unsigned>(value.front() - '0');
            have_concurrency    = true;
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
        else if (field.starts_with("readahead=") && !have_readahead) {
            const auto value = field.substr(10);
            if (value != "off" && value != "hot")
                throw std::invalid_argument("expected readahead=off or readahead=hot");
            options.hot_readahead = value == "hot";
            have_readahead        = true;
        }
        else if (field.starts_with("locality=") && !have_locality) {
            const auto value = field.substr(9);
            if (value == "normal")
                options.locality = page_locality_t::normal;
            else if (value == "prefix")
                options.locality = page_locality_t::prefix;
            else if (value == "adaptive")
                options.locality = page_locality_t::adaptive;
            else if (value == "probe")
                options.locality = page_locality_t::probe;
            else
                throw std::invalid_argument(
                    "expected locality=normal, locality=prefix, locality=adaptive or locality=probe");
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
    if (options.endpoint.has_value() != (options.region == "auto") ||
        (options.endpoint && options.loopback_port))
        throw std::invalid_argument("endpoint requires region=auto and excludes loopback-port");
    if (options.hot_readahead && options.locality != page_locality_t::probe)
        throw std::invalid_argument("readahead=hot requires locality=probe");
    return options;
}

struct http_stats_t {
    std::mutex    mutex;
    std::uint64_t head        = 0;
    std::uint64_t get         = 0;
    std::uint64_t body_bytes  = 0;
    std::uint64_t outstanding = 0;
    std::uint64_t peak        = 0;
};

#ifdef OBJSTORE_WITH_S3
class http_scope_t {
  public:
    http_scope_t(http_stats_t *stats, unsigned concurrency, vfd_metrics_t *metrics) noexcept
        : stats_(stats), metrics_(metrics)
    {
        previous_ = m7_s3::current_http_sink();
        // Never forward an existing thread-bound admission or recording hook to a worker.
        const bool safe = !previous_.record && !previous_.admit && !previous_.user &&
                          !previous_.parallel_ranges && !previous_.vfd_slots;
        // Keep a serial VFD binding even when there are no callbacks or stats.
        const unsigned slots = safe ? concurrency : 1;
        if (stats_)
            m7_s3::set_http_sink({admit, record, this, slots >= 2, slots});
        else
            m7_s3::set_http_sink({previous_.admit, previous_.record, previous_.user, slots >= 2, slots});
    }
    ~http_scope_t()
    {
        m7_s3::set_http_sink(previous_);
    }
    http_scope_t(const http_scope_t &)            = delete;
    http_scope_t &operator=(const http_scope_t &) = delete;

  private:
    static bool
    admit(m7_s3::http_method_t method, void *user) noexcept
    {
        const auto &self = *static_cast<const http_scope_t *>(user);
        const bool  allowed =
            self.previous_.admit ? self.previous_.admit(method, self.previous_.user) : !self.previous_.record;
        if (!allowed)
            return false;
        std::lock_guard lock(self.stats_->mutex);
        if (auto *m = self.metrics_)
            m->transition(self.stats_->outstanding, self.stats_->outstanding + 1);
        ++self.stats_->outstanding;
        self.stats_->peak = std::max(self.stats_->peak, self.stats_->outstanding);
        return true;
    }

    static void
    record(const m7_s3::http_exchange_t &exchange, void *user) noexcept
    {
        const auto &self = *static_cast<const http_scope_t *>(user);
        {
            std::lock_guard lock(self.stats_->mutex);
            if (auto *m = self.metrics_) {
                m->transition(self.stats_->outstanding, self.stats_->outstanding - 1);
                m->phase->record(exchange);
                m->total.record(exchange);
            }
            --self.stats_->outstanding;
            if (exchange.method == m7_s3::http_method_t::head)
                ++self.stats_->head;
            else if (exchange.method == m7_s3::http_method_t::get)
                ++self.stats_->get;
            self.stats_->body_bytes += exchange.response_body_bytes;
        }
        if (self.previous_.record)
            self.previous_.record(exchange, self.previous_.user);
    }

    http_stats_t      *stats_ = nullptr;
    vfd_metrics_t     *metrics_;
    m7_s3::http_sink_t previous_{};
};
#endif

struct file_t : H5FD_t {
    std::string                 name;
    std::string                 region;
    std::optional<std::string>  endpoint;
    unsigned                    concurrency;
    unsigned                    loopback_port;
    page_validation_t           validation;
    page_locality_t             locality;
    bool                        have_cache_bytes;
    std::uint64_t               cache_bytes;
    std::uint64_t               prefetch_bytes;
    bool                        hot_readahead;
    std::uint64_t               probe_end    = 0; // Pending decision only; not part of file identity.
    std::uint64_t               prefetch_end = 0; // Initial prefetch deferred to the first valid read.
    bool                        emit_stats   = false;
    std::uint64_t               read_calls   = 0;
    std::uint64_t               read_bytes   = 0;
    std::optional<http_stats_t> http;
    // The session borrows the store; reverse declaration order destroys it first.
    std::unique_ptr<object_store_t> store;
    std::unique_ptr<session_t>      session;
};

vfd_metrics_t *
current_metrics() noexcept
{
#ifdef OBJSTORE_METRICS_HOST
    if (objperf_vfd_metrics_v1)
        return objperf_vfd_metrics_v1();
#endif
    return nullptr;
}

bool
stats_enabled() noexcept
{
    const char *value = std::getenv("HDF5_OBJSTORE_STATS");
    return value && std::string_view(value) == "1";
}

void
write_stats(const file_t &file) noexcept
{
    if (!file.session)
        return;
    const auto   s = file.session->read_stats();
    stats_line_t line;
    line.field("read_calls", file.read_calls);
    line.field("read_bytes", file.read_bytes);
    line.field("page_hits", s.page_hits);
    line.field("page_misses", s.page_misses);
    line.field("admissions", s.admissions);
    line.field("evictions", s.evictions);
    line.field("rejections", s.rejections);
    line.field("invalidations", s.invalidations);
    line.field("prefetch_pages", s.prefetch_pages);
    line.field("prefetch_admitted", s.prefetch_admitted);
    line.field("prefetch_used", s.prefetch_used);
    line.field("prefetch_unused", s.prefetch_unused);
    line.field("warm_check_reused", s.warm_check_reused);
    line.field("warm_check_fresh", s.warm_check_fresh);
    line.field("coalesced_runs", s.coalesced_runs);
    line.field("coalesced_pages", s.coalesced_pages);
    line.field("http_head", file.http ? std::optional(file.http->head) : std::nullopt);
    line.field("http_get", file.http ? std::optional(file.http->get) : std::nullopt);
    line.field("http_body_bytes", file.http ? std::optional(file.http->body_bytes) : std::nullopt);
    line.field("http_peak", file.http ? std::optional(file.http->peak) : std::nullopt);
    line.finish(*file.session);
}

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

// Restore EOA before returning to HDF5, including on deferred prefetch failure.
void
prefetch_range(session_t &session, std::uint64_t begin, std::uint64_t end)
{
    struct prefetch_scope_t {
        session_t &session;
        explicit prefetch_scope_t(session_t &s) noexcept : session(s)
        {
            session.set_prefetching(true);
        }
        ~prefetch_scope_t()
        {
            session.set_prefetching(false);
        }
    } scope(session);
    const auto  old_eoa = session.eoa();
    const auto  n       = std::min(end, session.eof());
    std::string failure;
    try {
        if (begin < n) {
            if (auto set = session.set_eoa(n); !set)
                failure = set.error().message;
            else {
                std::vector<std::byte> buf(static_cast<std::size_t>(std::min(prefetch_chunk, n - begin)));
                for (auto a = begin; a < n && failure.empty(); a += buf.size()) {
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

    std::array<char, 512> info{};
    const auto            len = H5Pget_driver_config_str(fapl, info.data(), info.size());
    if (len <= 0 || static_cast<std::size_t>(len) >= info.size())
        throw std::invalid_argument("missing or oversized objstore configuration");
    const auto             options = parse_options({info.data(), static_cast<std::size_t>(len)});
    const std::string_view location(name);
    auto                   file          = std::make_unique<file_t>();
    const bool             collect_index = index_stats_enabled();
    file->emit_stats                     = stats_enabled() || collect_index;
    file->region                         = options.region;
    file->loopback_port                  = options.loopback_port;
    file->concurrency                    = options.concurrency;
    file->validation                     = options.validation;
    file->locality                       = options.locality;
    file->have_cache_bytes               = options.have_cache_bytes;
    file->cache_bytes                    = options.cache_bytes;
    file->prefetch_bytes                 = options.prefetch_bytes;
    file->hot_readahead                  = options.hot_readahead;
#ifdef OBJSTORE_WITH_S3
    auto *metrics = current_metrics();
    if ((file->emit_stats || metrics) && location.starts_with("s3://")) {
        file->http.emplace();
        if (metrics)
            metrics->http_observed = true;
    }
    http_scope_t http_scope(file->http ? &*file->http : nullptr, file->concurrency, metrics);
#endif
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
        cfg.endpoint       = options.endpoint;
        file->endpoint     = options.endpoint;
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
        if (options.hot_readahead)
            throw std::invalid_argument("readahead=hot requires direct S3");
        if (location.contains("://") || !options.region.empty() || options.loopback_port || options.endpoint)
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
    config.index_stats      = collect_index;
    config.hot_readahead    = options.hot_readahead;
    if (options.concurrency >= 3 && location.starts_with("s3://"))
        config.pack_read_concurrency = 2;
    file->session = require(session_t::open_commit(*file->store, options.commit, config));
    if (file->session->eof() > maxaddr)
        throw std::invalid_argument("commit EOF exceeds the address limit");
    if (options.prefetch_bytes) {
        // Effective payload capacity: what the cache can retain for this commit's page size.
        const auto page = file->session->page_size();
        const auto capacity =
            options.have_cache_bytes ? options.cache_bytes / page * page : cache_pages * page;
        if (options.prefetch_bytes > capacity)
            throw std::invalid_argument("prefetch_bytes exceeds the page cache payload capacity");
        auto end = options.prefetch_bytes;
        if (options.locality == page_locality_t::probe) {
            end = std::min(end, prefetch_chunk);
            // Keep whole-snapshot verification for small files. Never split a native page.
            const auto initial = std::max(probe_bytes, page);
            if (end > initial && file->session->eof() > end) {
                file->probe_end = end;
                end             = initial;
            }
        }
        // Defer the warm-up: H5FDopen does no pack GET. Every open-time check above has already run, so only
        // the commit and node reads happen here. H5Fis_accessible does read (the superblock signature), so it
        // pays for the warm-up through the first read.
        file->prefetch_end = end;
    }
    if (auto *m = current_metrics())
        m->cache_observed = true;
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
    auto *f = static_cast<file_t *>(file);
    if (f && f->emit_stats)
        write_stats(*f);
    delete f;
    return 0;
}

int
compare(const H5FD_t *a, const H5FD_t *b) noexcept
{
    const auto key = [](const H5FD_t *ptr) {
        const auto &f = *static_cast<const file_t *>(ptr);
        return std::tie(f.name, f.region, f.endpoint, f.loopback_port, f.validation, f.locality,
                        f.have_cache_bytes, f.cache_bytes, f.prefetch_bytes, f.concurrency, f.hot_readahead,
                        f.session->pinned_commit());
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
    auto &f       = *static_cast<file_t *>(file);
    auto *metrics = current_metrics();
#ifdef OBJSTORE_WITH_S3
    http_scope_t http_scope(f.http ? &*f.http : nullptr, f.concurrency, metrics);
#endif
    const auto before = metrics ? f.session->read_stats() : decltype(f.session->read_stats()){};
    // The first valid nonempty demand pays for the deferred initial prefetch. On failure the work stays
    // pending (EOA is already restored by prefetch_range), so a retry cannot skip whole-snapshot
    // verification.
    if (f.prefetch_end && size && addr <= f.session->eoa() && size <= f.session->eoa() - addr) {
        prefetch_range(*f.session, 0, f.prefetch_end);
        f.prefetch_end = 0;
    }
    // Only the first valid demand leaving the probe gets a vote. Never chase a distant jump
    // or use the temporary prefetch EOA to authorize a demand.
    if (f.probe_end && size && addr <= f.session->eoa() && size <= f.session->eoa() - addr) {
        const auto initial = std::max(probe_bytes, f.session->page_size());
        if (addr + size > initial) {
            const auto end = f.probe_end;
            f.probe_end    = 0;
            if (addr + size <= end)
                prefetch_range(*f.session, initial, end);
        }
    }
    const auto result =
        f.session->read(addr, size ? std::span(static_cast<std::byte *>(buf), size) : std::span<std::byte>{});
    if (!result)
        return report(__func__, H5E_READERROR, result.error().message.c_str());
    if (metrics) {
        const auto after = f.session->read_stats();
        for (auto *p : {&metrics->total, metrics->phase}) {
            p->hits += after.page_hits - before.page_hits;
            p->misses += after.page_misses - before.page_misses;
        }
    }
    ++f.read_calls;
    f.read_bytes += size;
    return 0;
}
catch (const std::exception &e) {
    return report(__func__, H5E_READERROR, e.what());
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
    cls.value     = static_cast<H5FD_class_value_t>(515); // Experimental; the transactional adapter uses 514.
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
