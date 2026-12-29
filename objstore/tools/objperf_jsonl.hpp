// Versioned JSON Lines result serializer shared by every objperf mode. Schema: objstore/docs/objperf.md.
// One JSON object per line, flushed per line so a crash keeps the completed records.
#pragma once
#include <hdf5.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace objperf {

inline constexpr std::string_view schema_name    = "objperf.result";
inline constexpr unsigned         schema_version = 1;

class json_t {
    std::string       buf_;
    std::vector<bool> comma_; // one entry per open container: has it got a member yet

    void
    sep(const char *key)
    {
        if (!comma_.empty()) {
            if (comma_.back())
                buf_ += ',';
            comma_.back() = true;
        }
        if (key) {
            quote(key);
            buf_ += ':';
        }
    }

    // Invalid UTF-8 (a path or argument that is not text) becomes U+FFFD so every line stays valid JSON.
    void
    quote(std::string_view s)
    {
        buf_ += '"';
        for (size_t i = 0; i < s.size();) {
            unsigned char c = (unsigned char)s[i];
            if (c == '"' || c == '\\') {
                buf_ += '\\';
                buf_ += (char)c;
                i++;
            }
            else if (c < 0x20) {
                char e[8];
                std::snprintf(e, sizeof e, "\\u%04x", c);
                buf_ += e;
                i++;
            }
            else if (c < 0x80) {
                buf_ += (char)c;
                i++;
            }
            else {
                size_t n  = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 0;
                bool   ok = n && c <= 0xF4 && i + n <= s.size();
                for (size_t k = 1; ok && k < n; k++)
                    ok = ((unsigned char)s[i + k] & 0xC0) == 0x80;
                if (ok && n >= 3) {
                    unsigned char c1 = (unsigned char)s[i + 1];
                    ok               = !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0) &&
                         !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90);
                }
                if (ok) {
                    buf_.append(s.substr(i, n));
                    i += n;
                }
                else {
                    buf_ += "\\ufffd";
                    i++;
                }
            }
        }
        buf_ += '"';
    }

  public:
    json_t &
    begin_object(const char *key = nullptr)
    {
        sep(key);
        buf_ += '{';
        comma_.push_back(false);
        return *this;
    }
    json_t &
    end_object()
    {
        buf_ += '}';
        comma_.pop_back();
        return *this;
    }
    json_t &
    begin_array(const char *key = nullptr)
    {
        sep(key);
        buf_ += '[';
        comma_.push_back(false);
        return *this;
    }
    json_t &
    end_array()
    {
        buf_ += ']';
        comma_.pop_back();
        return *this;
    }
    json_t &
    str(const char *key, std::string_view v)
    {
        sep(key);
        quote(v);
        return *this;
    }
    json_t &
    u64(const char *key, uint64_t v)
    {
        sep(key);
        buf_ += std::to_string(v);
        return *this;
    }
    json_t &
    i64(const char *key, int64_t v)
    {
        sep(key);
        buf_ += std::to_string(v);
        return *this;
    }
    json_t &
    boolean(const char *key, bool v)
    {
        sep(key);
        buf_ += v ? "true" : "false";
        return *this;
    }
    json_t &
    null(const char *key)
    {
        sep(key);
        buf_ += "null";
        return *this;
    }
    // Non-finite values have no JSON form and become null.
    json_t &
    num(const char *key, double v)
    {
        if (!std::isfinite(v))
            return null(key);
        sep(key);
        char t[48];
        std::snprintf(t, sizeof t, "%.9f", v);
        buf_ += t;
        return *this;
    }
    json_t &
    num(const char *key, const std::optional<double> &v)
    {
        return v ? num(key, *v) : null(key);
    }
    json_t &
    i64(const char *key, const std::optional<int64_t> &v)
    {
        return v ? i64(key, *v) : null(key);
    }

    const std::string &
    text() const
    {
        return buf_;
    }
};

// Wall time of each phase in seconds from steady_clock. A phase that does not exist for the
// operation (for example write during a read) stays unset and serializes as null.
struct timers_t {
    std::optional<double> open, read, write, close, decide, publish, free;
};

// Counters the tool can observe. Counters the public API does not expose stay unset and serialize
// as null. Zero would be a false measurement.
struct counters_t {
    std::optional<int64_t> logical_bytes;        // bytes requested or written through HDF5
    std::optional<int64_t> eoa_bytes, eof_bytes; // os_info after publish
    std::optional<int64_t> store_dir_bytes;      // regular file bytes under <store>/store after the operation
    std::optional<int64_t> store_dir_bytes_delta; // growth of store_dir_bytes caused by the operation
    // Never available from this tool. Always null in schema version 1.
    std::optional<int64_t> requests, bytes_read, bytes_written, cache_hits, cache_misses, retries;
};

inline void
put_timers(json_t &j, const timers_t &t)
{
    j.begin_object("timers_s")
        .num("open", t.open)
        .num("read", t.read)
        .num("write", t.write)
        .num("close", t.close)
        .num("decide", t.decide)
        .num("publish", t.publish)
        .num("free", t.free)
        .end_object();
}

inline void
put_counters(json_t &j, const counters_t &c)
{
    j.begin_object("counters")
        .i64("logical_bytes", c.logical_bytes)
        .i64("eoa_bytes", c.eoa_bytes)
        .i64("eof_bytes", c.eof_bytes)
        .i64("store_dir_bytes", c.store_dir_bytes)
        .i64("store_dir_bytes_delta", c.store_dir_bytes_delta)
        .i64("requests", c.requests)
        .i64("bytes_read", c.bytes_read)
        .i64("bytes_written", c.bytes_written)
        .i64("cache_hits", c.cache_hits)
        .i64("cache_misses", c.cache_misses)
        .i64("retries", c.retries)
        .end_object();
}

struct output_t {
    bool        jsonl = false;
    std::string run_id;

    // Opens the top-level object with the envelope. The caller adds fields, then calls emit().
    json_t
    record(const char *kind) const
    {
        json_t j;
        j.begin_object()
            .str("schema", schema_name)
            .u64("schema_version", schema_version)
            .str("record", kind)
            .str("run_id", run_id);
        return j;
    }
    void
    emit(json_t &j) const
    {
        j.end_object();
        std::fwrite(j.text().data(), 1, j.text().size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
};

inline std::string
make_run_id()
{
    // Nanoseconds, not milliseconds: two runs of one pid number (pid namespaces, pid reuse) in the same
    // millisecond would share an id. The schema pattern only requires digits-digits.
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    return std::to_string(ns) + "-" + std::to_string((long)getpid());
}

// Drops URL userinfo (user:password@), query and fragment. Without a scheme only the query is cut.
inline std::string
redact_location(std::string_view loc)
{
    std::string out(loc);
    size_t      scheme = out.find("://");
    if (scheme != std::string::npos) {
        size_t auth = scheme + 3;
        size_t end  = out.find_first_of("/?#", auth);
        size_t at   = out.rfind('@', end == std::string::npos ? std::string::npos : end - 1);
        if (at != std::string::npos && at >= auth)
            out.erase(auth, at + 1 - auth);
        if (size_t f = out.find('#', auth); f != std::string::npos)
            out.erase(f);
    }
    if (size_t q = out.find('?'); q != std::string::npos)
        out.erase(q);
    return out;
}

namespace detail {
inline bool
secret_key(std::string k)
{
    for (auto &c : k)
        c = (char)std::tolower((unsigned char)c);
    for (const char *w : {"secret", "token", "password", "passwd", "pwd", "session", "credential", "key",
                          "signature", "sig", "auth", "cookie", "bearer"})
        if (k.find(w) != std::string::npos)
            return true;
    return false;
}
} // namespace detail

// Driver strings and URLs can carry credentials. Records keep the shape but drop secret values, URL
// userinfo and URL query strings (pre-signed URLs), also inside item values.
inline std::string
redact_info(std::string_view info)
{
    std::string out;
    size_t      pos = 0;
    while (pos <= info.size()) {
        size_t      end  = info.find(';', pos);
        std::string item = std::string(info.substr(pos, end == std::string_view::npos ? end : end - pos));
        size_t      eq   = item.find('=');
        if (eq != std::string::npos) {
            if (detail::secret_key(item.substr(0, eq)))
                item = item.substr(0, eq + 1) + "REDACTED";
            else
                item = item.substr(0, eq + 1) + redact_location(std::string_view(item).substr(eq + 1));
        }
        out += item;
        if (end == std::string_view::npos)
            break;
        out += ';';
        pos = end + 1;
    }
    return out;
}

inline std::string
redact_arg(std::string_view arg)
{
    size_t eq = arg.find('=');
    if (eq == std::string_view::npos)
        return arg.find("://") == std::string_view::npos ? std::string(arg) : redact_location(arg);
    std::string_view name = arg.substr(0, eq), value = arg.substr(eq + 1);
    if (name.ends_with("-info"))
        return std::string(name) + "=" + redact_info(value);
    return std::string(name) + "=" + redact_location(value);
}

inline void
put_metadata(json_t &j, int argc, char **argv)
{
    unsigned maj = 0, min = 0, rel = 0;
    H5get_libversion(&maj, &min, &rel);
    char host[256] = "";
    gethostname(host, sizeof host - 1);
    char        utc[32] = "";
    std::time_t now     = std::time(nullptr);
    std::tm     tm{};
    gmtime_r(&now, &tm);
    std::strftime(utc, sizeof utc, "%Y-%m-%dT%H:%M:%SZ", &tm);
    j.begin_object("metadata")
        .str("tool", "objperf")
        .str("started_utc", utc)
        .str("host", host)
        .i64("pid", (int64_t)getpid())
        .str("hdf5_version", std::to_string(maj) + "." + std::to_string(min) + "." + std::to_string(rel))
        .str("compiler", __VERSION__)
#ifdef OBJPERF_BUILD_TYPE
        .str("build_type", OBJPERF_BUILD_TYPE)
#else
        .null("build_type")
#endif
        .str("timer", "steady_clock")
        .str("time_unit", "seconds")
        .begin_array("argv");
    for (int i = 0; i < argc; i++)
        j.str(nullptr, redact_arg(argv[i]));
    j.end_array().end_object();
}

} // namespace objperf
