#pragma once
// Opt-in offline diagnostics for pack HEAD requests. Compiled only with -DOBJSTORE_HEAD_TRACE; without
// it every macro below expands to nothing and no code or data is added. Never used for decisions: the
// trace reads values the caller already has and never changes validation, ordering or errors.
// Schema and activation: docs/head-trace.md.
//
// Lines go to fd 2 with one write(2) each, prefixed "OBJSTORE_HEAD_TRACE " and followed by one JSON
// object. There is no thread-local state, so a static library linked into several shared objects cannot
// split the context. Context is joined offline: scope_b/scope_e records bracket an operation on one
// thread, and every head/get record carries pid, boot and tid.

#include <cstdint>

namespace objstore::head_trace {
// Layout of session_impl_t carries these always, so the macro cannot change an ODR-visible layout.
struct ids_t {
    std::uint64_t sid = 0, call = 0, run = 0, ptid = 0; // ptid: tid that launched a helper thread
};
} // namespace objstore::head_trace

#ifdef OBJSTORE_HEAD_TRACE
#include <unistd.h>
#include <sys/syscall.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>

namespace objstore::head_trace {

inline constexpr std::uint64_t none = ~std::uint64_t{0}; // "field absent" for optional numbers

enum counter_t : unsigned { c_seq, c_sid, c_call, c_run, c_scope, c_count };

inline std::uint64_t
next(counter_t which) noexcept
{
    static std::atomic<std::uint64_t> counters[c_count]{};
    return counters[which].fetch_add(1, std::memory_order_relaxed) + 1;
}

inline std::uint64_t
mono_ns() noexcept
{
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

// Wall clock at the first trace record of this process: with pid it names the process incarnation.
inline std::uint64_t
boot_ns() noexcept
{
    static const std::uint64_t boot =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count());
    return boot;
}

class line_t {
    std::string s_;
    bool        ok_ = false;

  public:
    explicit line_t(const char *ev) noexcept
    {
        try {
            s_ = "OBJSTORE_HEAD_TRACE {\"v\":1,\"ev\":\"";
            s_ += ev;
            s_ += "\"";
            ok_ = true;
            u("seq", next(c_seq));
            u("t_ns", mono_ns());
            u("boot", boot_ns());
            u("pid", static_cast<std::uint64_t>(::getpid()));
            u("tid", static_cast<std::uint64_t>(::syscall(SYS_gettid)));
        }
        catch (...) {
            ok_ = false;
        }
    }
    line_t &
    u(const char *k, std::uint64_t v) noexcept
    {
        if (ok_ && v != none)
            raw(k, std::to_string(v));
        return *this;
    }
    line_t &
    b(const char *k, bool v) noexcept
    {
        if (ok_)
            raw(k, v ? "true" : "false");
        return *this;
    }
    line_t &
    s(const char *k, std::string_view v) noexcept
    {
        if (!ok_)
            return *this;
        try {
            std::string q = "\"";
            for (const unsigned char c : v) {
                if (c == '"' || c == '\\') {
                    q += '\\';
                    q += static_cast<char>(c);
                }
                else if (c < 0x20) {
                    char hex[8];
                    std::snprintf(hex, sizeof hex, "\\u%04x", c);
                    q += hex;
                }
                else
                    q += static_cast<char>(c);
            }
            q += '"';
            raw(k, q);
        }
        catch (...) {
            ok_ = false;
        }
        return *this;
    }
    // Object names are never emitted raw. Only a trailing "packs/<64 lowercase hex>" (after the start of
    // the string or a '/') or a bare 64-hex pack id is kept, as "packs/<64hex>"; anything else is omitted.
    line_t &
    key(const char *k, std::string_view v) noexcept
    {
        const auto id = pack_suffix(v);
        if (!id.empty())
            s(k, id);
        return *this;
    }
    static std::string
    pack_suffix(std::string_view v) noexcept
    {
        constexpr std::size_t      hex = 64;
        constexpr std::string_view pre = "packs/";
        try {
            if (v.size() >= hex) {
                const auto tail = v.substr(v.size() - hex);
                bool       good = true;
                for (const char c : tail)
                    good = good && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
                if (!good)
                    return {};
                const auto head = v.substr(0, v.size() - hex);
                if (head.empty() || (head.ends_with(pre) && (head.size() == pre.size() ||
                                                             head[head.size() - pre.size() - 1] == '/')))
                    return std::string(pre) + std::string(tail);
            }
        }
        catch (...) {
        }
        return {};
    }
    void
    emit() noexcept
    {
        if (!ok_)
            return;
        try {
            s_ += "}\n";
            [[maybe_unused]] const auto n = ::write(2, s_.data(), s_.size());
        }
        catch (...) {
        }
    }

  private:
    void
    raw(const char *k, const std::string &v) noexcept
    {
        try {
            s_ += ",\"";
            s_ += k;
            s_ += "\":";
            s_ += v;
        }
        catch (...) {
            ok_ = false;
        }
    }
};

inline line_t &
with_ids(line_t &l, const ids_t &id) noexcept
{
    return l.u("sid", id.sid).u("call", id.call).u("run", id.run);
}

// Brackets one operation on the current thread. cls "call" is a public session operation: it gets a
// fresh call id and a zero run id, stored in *slot for the nested records and restored afterwards.
// cls "stat" is a size check made for a stated reason. cls "run" brackets work done for one run on a
// helper thread.
class scope_t {
    std::uint64_t id_;
    const char   *cls_, *name_;
    ids_t         ids_, prev_{};
    ids_t        *slot_;

  public:
    scope_t(const char *cls, const char *name, ids_t ids, ids_t *slot, std::string_view obj,
            std::uint64_t expected, std::uint64_t addr, std::uint64_t len) noexcept
        : id_(next(c_scope)), cls_(cls), name_(name), ids_(ids), slot_(slot)
    {
        if (slot_) {
            prev_     = *slot_;
            ids_.call = next(c_call);
            ids_.run  = 0;
            *slot_    = ids_;
        }
        line_t l("scope_b");
        l.s("cls", cls_).s("name", name_).u("scope", id_);
        with_ids(l, ids_);
        if (!obj.empty())
            l.key("obj", obj);
        if (ids_.ptid)
            l.u("ptid", ids_.ptid);
        l.u("expected", expected).u("addr", addr).u("len", len).emit();
    }
    scope_t(const scope_t &)            = delete;
    scope_t &operator=(const scope_t &) = delete;
    ~scope_t()
    {
        line_t l("scope_e");
        l.s("cls", cls_).s("name", name_).u("scope", id_);
        with_ids(l, ids_).emit();
        if (slot_)
            *slot_ = prev_;
    }
};

inline void
session_event(const ids_t &id, const void *addr, std::string_view pin, bool scoped) noexcept
{
    line_t l("session");
    (void)addr; // The session address is never emitted.
    l.u("sid", id.sid).s("pin", pin).b("scoped", scoped).emit();
}

inline void
run_event(const ids_t &id, std::string_view obj, const char *kind, std::uint64_t pages) noexcept
{
    line_t l("run");
    with_ids(l, id);
    l.key("obj", obj).s("kind", kind).u("pages", pages).emit();
}

// Expected size of an object against the size a check observed. src: "stat" or "get_total".
inline void
expect_event(const char *src, std::string_view obj, std::uint64_t expected, std::uint64_t observed) noexcept
{
    line_t l("expect");
    l.s("src", src).key("obj", obj).u("expected", expected).u("observed", observed).emit();
}

// One logical HEAD as issued by the S3 store. via names the store entry point.
inline void
head_event(const char *via, std::string_view key, bool http_ok, bool length_ok, std::uint64_t size) noexcept
{
    line_t l("head");
    l.s("via", via).key("key", key).b("ok", http_ok).b("len_ok", length_ok).u("size", size).emit();
}

// One fully successful GET whose response proved the object's total size (Content-Range or Content-Length).
inline void
get_event(const char *via, std::string_view key, std::uint64_t total, std::uint64_t offset,
          std::uint64_t len) noexcept
{
    line_t l("get");
    l.s("via", via).key("key", key).u("total", total).u("offset", offset).u("len", len).emit();
}

} // namespace objstore::head_trace

#define OBJSTORE_HT_CAT2(a, b) a##b
#define OBJSTORE_HT_CAT(a, b)  OBJSTORE_HT_CAT2(a, b)
#define OBJSTORE_HT_NONE       ::objstore::head_trace::none
#define OBJSTORE_HT_NO_IDS                                                                                   \
    ::objstore::head_trace::ids_t                                                                            \
    {                                                                                                        \
    }
// Capture before launching a helper thread; pass as ids of its first scope.
#define OBJSTORE_HT_PARENT()                                                                                 \
    ::objstore::head_trace::ids_t                                                                            \
    {                                                                                                        \
        0, 0, 0, static_cast<std::uint64_t>(::syscall(SYS_gettid))                                           \
    }
// Public session operation: new call id, run cleared, both restored on exit.
#define OBJSTORE_HT_CALL(s, op, addr, len)                                                                   \
    ::objstore::head_trace::scope_t OBJSTORE_HT_CAT(ht_scope_, __LINE__)("call", op, (s).trace, &(s).trace,  \
                                                                         {}, OBJSTORE_HT_NONE, addr, len)
// Size check for a reason. ids: (s).trace in the engine, OBJSTORE_HT_NO_IDS in the store layer.
#define OBJSTORE_HT_STAT(ids, reason, obj, expected)                                                         \
    ::objstore::head_trace::scope_t OBJSTORE_HT_CAT(ht_scope_, __LINE__)(                                    \
        "stat", reason, ids, nullptr, obj, expected, OBJSTORE_HT_NONE, OBJSTORE_HT_NONE)
// Work for one run on a helper thread, which cannot see the caller's session state.
#define OBJSTORE_HT_RUNSCOPE(ids, name, obj)                                                                 \
    ::objstore::head_trace::scope_t OBJSTORE_HT_CAT(ht_scope_, __LINE__)(                                    \
        "run", name, ids, nullptr, obj, OBJSTORE_HT_NONE, OBJSTORE_HT_NONE, OBJSTORE_HT_NONE)
#define OBJSTORE_HT_SESSION(s, pin, scoped)                                                                  \
    do {                                                                                                     \
        (s).trace.sid = ::objstore::head_trace::next(::objstore::head_trace::c_sid);                         \
        ::objstore::head_trace::session_event((s).trace, &(s), pin, scoped);                                 \
    } while (0)
// Starts a new run id in (s).trace and records it.
#define OBJSTORE_HT_RUN(s, obj, kind, pages)                                                                 \
    do {                                                                                                     \
        (s).trace.run = ::objstore::head_trace::next(::objstore::head_trace::c_run);                         \
        ::objstore::head_trace::run_event((s).trace, obj, kind, pages);                                      \
    } while (0)
#define OBJSTORE_HT_RUN_END(s) ((s).trace.run = 0)
#define OBJSTORE_HT_EXPECT(src, obj, expected, observed)                                                     \
    ::objstore::head_trace::expect_event(src, obj, expected, observed)
#define OBJSTORE_HT_HEAD(via, key, http_ok, length_ok, size)                                                 \
    ::objstore::head_trace::head_event(via, key, http_ok, length_ok, size)
#define OBJSTORE_HT_GET(via, key, total, offset, len)                                                        \
    ::objstore::head_trace::get_event(via, key, total, offset, len)
#else
#define OBJSTORE_HT_NONE                                     0
#define OBJSTORE_HT_NO_IDS                                   0
#define OBJSTORE_HT_PARENT()                                 0
#define OBJSTORE_HT_CALL(s, op, addr, len)                   ((void)0)
#define OBJSTORE_HT_STAT(ids, reason, obj, expected)         ((void)0)
#define OBJSTORE_HT_RUNSCOPE(ids, name, obj)                 ((void)0)
#define OBJSTORE_HT_SESSION(s, pin, scoped)                  ((void)0)
#define OBJSTORE_HT_RUN(s, obj, kind, pages)                 ((void)0)
#define OBJSTORE_HT_RUN_END(s)                               ((void)0)
#define OBJSTORE_HT_EXPECT(src, obj, expected, observed)     ((void)0)
#define OBJSTORE_HT_HEAD(via, key, http_ok, length_ok, size) ((void)0)
#define OBJSTORE_HT_GET(via, key, total, offset, len)        ((void)0)
#endif
