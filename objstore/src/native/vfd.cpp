#include <new>
#include <type_traits>

#include "native.hpp"
#include <H5FDdevelop.h>
#include <H5VLconnector_passthru.h>
#include <H5VLnative.h>

namespace {
constexpr haddr_t limit  = std::min<uint64_t>(HADDR_MAX, INT64_MAX);
hid_t             driver = H5I_INVALID_HID;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
hid_t control = H5I_INVALID_HID;
#endif

struct binding_t {
    os_txn  *txn;
    uint64_t serial;
};
struct instance_t {
    H5FD_t    pub;
    binding_t binding;
    haddr_t   maxaddr;
};
static_assert(std::is_standard_layout_v<instance_t> && offsetof(instance_t, pub) == 0);

const instance_t &
instance(const H5FD_t *file) noexcept
{
    return *reinterpret_cast<const instance_t *>(file);
}

herr_t
error(const char *where, const char *message) noexcept
{
    H5Epush2(H5E_DEFAULT, __FILE__, where, __LINE__, H5E_ERR_CLS, H5E_VFL, H5E_BADVALUE, "%s", message);
    return -1;
}

void *
acquire_binding(const void *raw, [[maybe_unused]] const char *op) noexcept
{
    auto b = static_cast<const binding_t *>(raw);
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    nt::event_scope_t event(b ? b->txn : nullptr, op);
#endif
    if (b && b->txn && b->serial == b->txn->info.serial && b->txn->info.borrows < UINT64_MAX) {
        if (auto copy = new (std::nothrow) binding_t(*b)) {
            ++b->txn->info.borrows;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
            event.finish(0);
#endif
            return copy;
        }
    }
    error(__func__, "cannot acquire transaction borrow");
    return nullptr;
}

herr_t
free_binding(void *raw) noexcept
{
    std::unique_ptr<binding_t> b(static_cast<binding_t *>(raw));
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    nt::event_scope_t event(b ? b->txn : nullptr, "fapl_free");
    event.finish(0);
#endif
    if (b)
        --b->txn->info.borrows;
    return 0;
}

const binding_t *
binding(hid_t fapl) noexcept
{
    H5F_close_degree_t degree;
    auto               id   = H5Pget_driver(fapl);
    bool               ours = id >= 0 && id == driver;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    ours = ours || (id >= 0 && id == control);
#endif
    if (!ours || H5Pget_fclose_degree(fapl, &degree) < 0 || degree != H5F_CLOSE_SEMI)
        return nullptr;
    return static_cast<const binding_t *>(H5Pget_driver_info(fapl));
}

H5FD_t *
open_file(const char *name, unsigned flags, hid_t fapl, haddr_t maxaddr) noexcept
{
    const auto b = binding(fapl);
    auto       t = b ? b->txn : nullptr;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    nt::event_scope_t event(t, "open", H5FD_MEM_DEFAULT, maxaddr);
    if (auto entry = event.entry()) {
        entry->flags = flags;
        try {
            entry->name = name ? name : "";
        }
        catch (...) {
            nt::trace().lost = true;
        }
    }
#endif
    bool admitted = t && t->info.eof && flags == t->flags();
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    if (t && t->creating)
        admitted = t->mode == OS_UPDATE && !t->info.eof &&
                   flags == (H5F_ACC_RDWR | H5F_ACC_CREAT | H5F_ACC_TRUNC);
#endif
    if (!admitted || !t->armed || t->info.state != OS_OPENING || t->info.attachments ||
        b->serial != t->info.serial || !name || t->name != name || !maxaddr ||
        maxaddr > limit || t->info.eof > maxaddr) {
        error(__func__, "open requires matching checked admission");
        return nullptr;
    }
    t->armed  = false;
    auto file = new (std::nothrow) instance_t{{}, *b, maxaddr};
    if (!file) {
        error(__func__, "cannot allocate driver instance");
        return nullptr;
    }
    ++t->info.attachments;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    t->live = &file->pub;
    event.finish(0);
#endif
    return &file->pub;
}

herr_t set_eoa(H5FD_t *, H5FD_mem_t, haddr_t) noexcept;

herr_t
close_file(H5FD_t *file) noexcept
{
    std::unique_ptr<instance_t> owner(reinterpret_cast<instance_t *>(file));
    auto                       &t = *owner->binding.txn;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    if (t.info.state == OS_CLOSING && !t.info.veto) {
        if (nt::take(nt::fault_t::eoa_low, t.info.serial))
            set_eoa(file, H5FD_MEM_DEFAULT, t.info.eof - 1);
        if (nt::take(nt::fault_t::eoa_high, t.info.serial))
            set_eoa(file, H5FD_MEM_DEFAULT, t.info.eof + 1);
    }
    nt::event_scope_t event(&t, "close");
    t.live = nullptr;
    event.finish(0);
#endif
    t.sizes();
    --t.info.attachments;
    t.detached_cleanly = t.info.state == OS_CLOSING && !t.info.veto && !t.info.first_failure;
    if (!t.detached_cleanly)
        t.fail();
    return 0;
}

// One exception boundary for all callbacks which can enter M2. Keep failure
// storage independent of allocation, HDF5 diagnostics and optional tracing.
template <class Op>
herr_t
invoke(H5FD_t *file, const char *name, bool sticky, Op op,
       [[maybe_unused]] H5FD_mem_t type = H5FD_MEM_DEFAULT, [[maybe_unused]] haddr_t addr = 0,
       [[maybe_unused]] size_t n = 0, [[maybe_unused]] const std::byte *buf = nullptr,
       [[maybe_unused]] bool closing = false, bool validated_write = false) noexcept
{
    auto      &t         = *instance(file).binding.txn;
    const bool exhausted = t.sequence == UINT64_MAX;
    if (!exhausted)
        ++t.sequence;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    nt::event_scope_t event(&t, name, type, addr, n, closing);
#endif
    auto fail = [&](std::string_view code, std::string_view reason) {
        if (sticky && !t.info.first_failure) {
            t.diagnose(code, reason);
            t.info.first_failure = t.sequence;
            t.info.veto          = 1;
            save_text(t.info.callback, name);
        }
        // A negative late write strands HDF5's cache (Debug H5SL_term_package
        // aborts). Only inside our H5Fclose, after latching the real failure,
        // acknowledge the discarded bytes so destruction can finish. Even a
        // successful H5Fclose cannot qualify this transaction for publication.
        if (validated_write && t.closing_primary && t.info.veto) {
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
            event.finish(0);
            if (auto entry = event.entry())
                entry->discarded = true;
#endif
            return 0;
        }
        return error(name, "object store operation failed");
    };
    if (exhausted)
        return fail("invalid", "overflow");
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    using nt::fault_t;
    const std::string_view op_name(name);
    if (validated_write)
        event.finish(-1, buf);
    auto inject = [&](fault_t fault) { return nt::take(fault, t.info.serial); };
    if ((op_name == "write" && inject(fault_t::write)) ||
        (op_name == "flush" && (inject(fault_t::flush) || (closing && inject(fault_t::closing_flush)))) ||
        (op_name == "truncate" &&
         (inject(fault_t::truncate) || (closing && inject(fault_t::closing_truncate)))))
        return fail("io_error", "injected");
#endif
    if (t.damaged)
        return fail("exception", "exception");
    try {
        auto result = op(t);
        t.sizes();
        if (!result)
            return fail(objstore::to_string(result.error().code), objstore::to_string(result.error().reason));
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        event.finish(0, op_name == "read" ? buf : nullptr);
#endif
        return 0;
    }
    catch (...) {
        t.exception();
        return fail("exception", "exception");
    }
}

using result_t = objstore::eresult_t<void>;
result_t
invalid(objstore::reason_t why)
{
    return std::unexpected(objstore::engine_error_t{objstore::errc_t::invalid_argument, why, {}});
}

herr_t
set_eoa(H5FD_t *file, H5FD_mem_t type, haddr_t addr) noexcept
{
    return invoke(
        file, "set_eoa", false,
        [=](os_txn &t) {
            if (addr > instance(file).maxaddr)
                return invalid(objstore::reason_t::overflow);
            return t.session->set_eoa(addr);
        },
        type, addr);
}

template <class Byte>
herr_t
transfer(H5FD_t *file, H5FD_mem_t type, haddr_t addr, size_t n, Byte *buf) noexcept
{
    using objstore::reason_t;
    constexpr bool writing = std::is_const_v<Byte>;
    const auto    &f       = instance(file);
    const auto    &txn     = *f.binding.txn;
    auto           why     = reason_t::none;
    if (writing && txn.mode != OS_UPDATE)
        why = reason_t::read_only;
    else if ((!buf && n) || addr > f.maxaddr || !objstore::checked_length(n))
        why = reason_t::overflow;
    else if (addr > txn.info.eoa || txn.info.eoa > f.maxaddr || n > txn.info.eoa - addr)
        why = reason_t::beyond_eoa;
    return invoke(
        file, writing ? "write" : "read", writing,
        [=](os_txn &t) -> result_t {
            if (why != reason_t::none)
                return invalid(why);
            if (!n)
                return {};
            if constexpr (writing)
                return t.session->write(addr, {buf, n});
            else
                return t.session->read(addr, {buf, n});
        },
        type, addr, n, buf, false, writing &&why == reason_t::none);
}

H5FD_class_t
make_class() noexcept
{
    H5FD_class_t c{};
    c.version   = H5FD_CLASS_VERSION;
    c.value     = 514;
    c.name      = "objstore_experimental";
    c.terminate = []() noexcept {
        driver = H5I_INVALID_HID;
        return 0;
    };
    c.maxaddr   = limit;
    c.fc_degree = H5F_CLOSE_SEMI;
    c.fapl_size = sizeof(binding_t);
    c.fapl_copy = [](const void *raw) noexcept { return acquire_binding(raw, "fapl_copy"); };
    c.fapl_get  = [](H5FD_t *f) noexcept { return acquire_binding(&instance(f).binding, "fapl_get"); };
    c.fapl_free = free_binding;
    c.open      = open_file;
    c.close     = close_file;
    c.cmp       = [](const H5FD_t *a, const H5FD_t *b) noexcept {
        auto x = instance(a).binding.serial, y = instance(b).binding.serial;
        int  result = x < y ? -1 : x > y ? 1 : 0;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        nt::event_scope_t event(instance(a).binding.txn, "cmp");
        if (auto entry = event.entry())
            entry->peer = y;
        event.finish(result);
#endif
        return result;
    };
    c.query = []([[maybe_unused]] const H5FD_t *f, unsigned long *flags) noexcept {
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        nt::event_scope_t event(f ? instance(f).binding.txn : nullptr, "query");
        event.finish(0);
#endif
        if (flags)
            *flags = 0;
        return 0;
    };
    c.get_eoa = [](const H5FD_t *f, [[maybe_unused]] H5FD_mem_t type) noexcept -> haddr_t {
        auto t = instance(f).binding.txn;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        nt::event_scope_t event(t, "get_eoa", type, t->info.eoa);
        event.finish(0);
#endif
        return t->info.eoa;
    };
    c.set_eoa = set_eoa;
    c.get_eof = [](const H5FD_t *f, [[maybe_unused]] H5FD_mem_t type) noexcept -> haddr_t {
        auto t = instance(f).binding.txn;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        nt::event_scope_t event(t, "get_eof", type, t->info.eof);
        event.finish(0);
#endif
        return t->info.eof;
    };
    c.read = [](H5FD_t *f, H5FD_mem_t type, hid_t, haddr_t a, size_t n, void *buf) noexcept {
        return transfer(f, type, a, n, static_cast<std::byte *>(buf));
    };
    c.write = [](H5FD_t *f, H5FD_mem_t type, hid_t, haddr_t a, size_t n, const void *buf) noexcept {
        return transfer(f, type, a, n, static_cast<const std::byte *>(buf));
    };
    c.flush = [](H5FD_t *f, hid_t, hbool_t closing) noexcept {
        return invoke(
            f, "flush", true, [](os_txn &t) { return t.mode == OS_UPDATE ? t.session->flush() : result_t{}; },
            H5FD_MEM_DEFAULT, 0, 0, nullptr, closing);
    };
    c.truncate = [](H5FD_t *f, hid_t, hbool_t closing) noexcept {
        return invoke(
            f, "truncate", true,
            [](os_txn &t) { return t.mode == OS_UPDATE ? t.session->truncate() : result_t{}; },
            H5FD_MEM_DEFAULT, 0, 0, nullptr, closing);
    };
    c.del = [](const char *, hid_t) noexcept { return error("delete", "deletion unsupported"); };
    // Leave lock and unlock absent: even no-op locks enable superblock status writes.
    const H5FD_mem_t map[H5FD_MEM_NTYPES] = H5FD_FLMAP_SINGLE;
    std::memcpy(c.fl_map, map, sizeof map);
    return c;
}
} // namespace

bool
native_fapl(hid_t fapl, const os_txn *t) noexcept
{
    auto b = binding(fapl);
    // H5FD_open reads both after acquiring the instance, without closing it on failure.
    hsize_t threshold, alignment;
    hid_t   vol;
    if (!b || b->txn != t || b->serial != t->info.serial ||
        H5Pget_alignment(fapl, &threshold, &alignment) < 0 || H5Pget_vol_id(fapl, &vol) < 0)
        return false;
    int  cmp    = -1;
    bool native = H5VLcmp_connector_cls(&cmp, vol, H5VL_NATIVE) >= 0 && cmp == 0;
    return H5VLclose(vol) >= 0 && native;
}

herr_t
H5Pset_fapl_objstore(hid_t fapl, os_txn_t *t)
{
    if (!t || t->mode == OS_FORK || t->info.state != OS_READY)
        return error(__func__, "expected ready file transaction");
    if (fapl == H5P_DEFAULT || fapl == H5P_FILE_ACCESS_DEFAULT)
        return error(__func__, "expected a caller-owned file access list");
    static const auto cls        = make_class();
    auto             *selected   = &driver;
    auto             *definition = &cls;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    if (t->dichotomy) {
        static const auto other = [] {
            auto c      = make_class();
            c.value     = 515;
            c.name      = "objstore_dichotomy_test";
            c.terminate = []() noexcept {
                control = H5I_INVALID_HID;
                return 0;
            };
            const H5FD_mem_t map[H5FD_MEM_NTYPES] = H5FD_FLMAP_DICHOTOMY;
            std::memcpy(c.fl_map, map, sizeof map);
            return c;
        }();
        selected   = &control;
        definition = &other;
    }
#endif
    if (*selected < 0 || H5Iis_valid(*selected) <= 0)
        *selected = H5FDregister(definition);
    binding_t b{t, t->info.serial};
    if (*selected < 0 || H5Pset_driver(fapl, *selected, &b) < 0)
        return -1;
    return H5Pset_fclose_degree(fapl, H5F_CLOSE_SEMI);
}

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
namespace objstore::native_test {
callbacks_t
callbacks(os_txn_t *t) noexcept
{
    static const auto cls = make_class();
    if (!t || !t->session || t->damaged)
        return {};
    if (t->info.state == OS_READY) {
        auto file = new (std::nothrow) instance_t{{}, {t, t->info.serial}, limit};
        if (!file)
            return {};
        t->synthetic = true;
        t->live      = &file->pub;
        ++t->info.attachments;
        t->fail(); // No real H5Fopen: native publication must remain impossible.
    }
    if (!t->live || (!t->synthetic && t->info.state != OS_ACTIVE))
        return {};
    return {&cls, t->live};
}

publish_result_t
publish_synthetic(os_txn_t *t)
{
    if (!t || !t->synthetic || t->attached() || t->damaged || !t->session || t->info.first_failure ||
        t->mode != OS_UPDATE || t->info.state != OS_FAILED)
        return {};
    t->synthetic = false;
    publish_result_t result;
    try {
        result = t->session->publish();
    }
    catch (...) {
        t->exception();
        result.status = publish_status_t::unknown;
    }
    if (result.status == publish_status_t::unknown)
        t->info.state = OS_UNRESOLVED;
    return result;
}
} // namespace objstore::native_test
#endif
