#include <new>
#include <type_traits>

#include "native.hpp"
#include <H5FDdevelop.h>
#include <H5VLconnector_passthru.h>
#include <H5VLnative.h>

namespace {
constexpr haddr_t limit = std::min<uint64_t>(HADDR_MAX, INT64_MAX);
hid_t driver = H5I_INVALID_HID;

struct binding_t {
    os_txn *txn;
    uint64_t serial;
};
struct instance_t {
    H5FD_t pub;
    binding_t binding;
    haddr_t maxaddr;
};
static_assert(std::is_standard_layout_v<instance_t> && offsetof(instance_t, pub) == 0);

const instance_t &instance(const H5FD_t *file) noexcept
{
    return *reinterpret_cast<const instance_t *>(file);
}

herr_t error(const char *where, const char *message) noexcept
{
    H5Epush2(H5E_DEFAULT, __FILE__, where, __LINE__, H5E_ERR_CLS, H5E_VFL, H5E_BADVALUE, "%s", message);
    return -1;
}

void *copy_binding(const void *raw) noexcept
{
    auto b = static_cast<const binding_t *>(raw);
    if (b && b->txn && b->serial == b->txn->info.serial && b->txn->info.borrows < UINT64_MAX) {
        if (auto copy = new (std::nothrow) binding_t(*b)) {
            ++b->txn->info.borrows;
            return copy;
        }
    }
    error(__func__, "cannot acquire transaction borrow");
    return nullptr;
}

herr_t free_binding(void *raw) noexcept
{
    std::unique_ptr<binding_t> b(static_cast<binding_t *>(raw));
    if (b)
        --b->txn->info.borrows;
    return 0;
}

const binding_t *binding(hid_t fapl) noexcept
{
    H5F_close_degree_t degree;
    if (driver < 0 || H5Pget_driver(fapl) != driver || H5Pget_fclose_degree(fapl, &degree) < 0 ||
        degree != H5F_CLOSE_SEMI)
        return nullptr;
    return static_cast<const binding_t *>(H5Pget_driver_info(fapl));
}

H5FD_t *open_file(const char *name, unsigned flags, hid_t fapl, haddr_t maxaddr) noexcept
{
    const auto b = binding(fapl);
    auto t = b ? b->txn : nullptr;
    if (!t || !t->armed || t->info.state != OS_OPENING || t->info.attachments ||
        b->serial != t->info.serial || !name || t->name != name || flags != t->flags() ||
        !maxaddr || maxaddr > limit || !t->info.eof || t->info.eof > maxaddr) {
        error(__func__, "open requires matching checked admission");
        return nullptr;
    }
    t->armed = false;
    auto file = new (std::nothrow) instance_t{{}, *b, maxaddr};
    if (!file) {
        error(__func__, "cannot allocate driver instance");
        return nullptr;
    }
    ++t->info.attachments;
    return &file->pub;
}

herr_t close_file(H5FD_t *file) noexcept
{
    std::unique_ptr<instance_t> owner(reinterpret_cast<instance_t *>(file));
    auto &t = *owner->binding.txn;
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
herr_t invoke(H5FD_t *file, const char *name, bool sticky, Op op) noexcept
{
    auto &t = *instance(file).binding.txn;
    auto fail = [&](std::string_view code, std::string_view reason) {
        if (sticky && !t.info.first_failure) {
            t.diagnose(code, reason);
            t.info.first_failure = t.sequence;
            t.info.veto = 1;
            save_text(t.info.callback, name);
        }
        return error(name, "object store operation failed");
    };
    if (t.sequence == UINT64_MAX)
        return fail("invalid", "overflow");
    ++t.sequence;
    if (t.damaged)
        return fail("exception", "exception");
    try {
        auto result = op(t);
        t.sizes();
        if (!result)
            return fail(objstore::to_string(result.error().code), objstore::to_string(result.error().reason));
        return 0;
    }
    catch (...) {
        t.exception();
        return fail("exception", "exception");
    }
}

using result_t = objstore::eresult_t<void>;
result_t invalid(objstore::reason_t why)
{
    return std::unexpected(objstore::engine_error_t{objstore::errc_t::invalid_argument, why, {}});
}

herr_t set_eoa(H5FD_t *file, H5FD_mem_t, haddr_t addr) noexcept
{
    return invoke(file, "set_eoa", false, [=](os_txn &t) {
        if (addr > instance(file).maxaddr)
            return invalid(objstore::reason_t::overflow);
        return t.session->set_eoa(addr);
    });
}

template <class Byte>
herr_t transfer(H5FD_t *file, haddr_t addr, size_t n, Byte *buf) noexcept
{
    constexpr bool writing = std::is_const_v<Byte>;
    return invoke(file, writing ? "write" : "read", writing, [=](os_txn &t) -> result_t {
        if (writing && t.mode != OS_UPDATE)
            return invalid(objstore::reason_t::read_only);
        if ((!buf && n) || addr > instance(file).maxaddr || !objstore::checked_length(n))
            return invalid(objstore::reason_t::overflow);
        if (addr > t.info.eoa || t.info.eoa > instance(file).maxaddr || n > t.info.eoa - addr)
            return invalid(objstore::reason_t::beyond_eoa);
        if (!n)
            return {};
        if constexpr (writing)
            return t.session->write(addr, {buf, n});
        else
            return t.session->read(addr, {buf, n});
    });
}

H5FD_class_t make_class() noexcept
{
    H5FD_class_t c{};
    c.version = H5FD_CLASS_VERSION;
    c.value = 514;
    c.name = "objstore_experimental";
    c.maxaddr = limit;
    c.fc_degree = H5F_CLOSE_SEMI;
    c.fapl_size = sizeof(binding_t);
    c.fapl_copy = copy_binding;
    c.fapl_get = [](H5FD_t *f) noexcept { return copy_binding(&instance(f).binding); };
    c.fapl_free = free_binding;
    c.open = open_file;
    c.close = close_file;
    c.cmp = [](const H5FD_t *a, const H5FD_t *b) noexcept {
        auto x = instance(a).binding.serial, y = instance(b).binding.serial;
        return x < y ? -1 : x > y ? 1 : 0;
    };
    c.query = [](const H5FD_t *, unsigned long *flags) noexcept {
        if (flags)
            *flags = 0;
        return 0;
    };
    c.get_eoa = [](const H5FD_t *f, H5FD_mem_t) noexcept -> haddr_t {
        return instance(f).binding.txn->info.eoa;
    };
    c.set_eoa = set_eoa;
    c.get_eof = [](const H5FD_t *f, H5FD_mem_t) noexcept -> haddr_t {
        return instance(f).binding.txn->info.eof;
    };
    c.read = [](H5FD_t *f, H5FD_mem_t, hid_t, haddr_t a, size_t n, void *buf) noexcept {
        return transfer(f, a, n, static_cast<std::byte *>(buf));
    };
    c.write = [](H5FD_t *f, H5FD_mem_t, hid_t, haddr_t a, size_t n, const void *buf) noexcept {
        return transfer(f, a, n, static_cast<const std::byte *>(buf));
    };
    c.flush = [](H5FD_t *f, hid_t, hbool_t) noexcept {
        return invoke(f, "flush", true, [](os_txn &t) {
            return t.mode == OS_UPDATE ? t.session->flush() : result_t{};
        });
    };
    c.truncate = [](H5FD_t *f, hid_t, hbool_t) noexcept {
        return invoke(f, "truncate", true, [](os_txn &t) {
            return t.mode == OS_UPDATE ? t.session->truncate() : result_t{};
        });
    };
    c.del = [](const char *, hid_t) noexcept { return error("delete", "deletion unsupported"); };
    // Leave lock and unlock absent: even no-op locks enable superblock status writes.
    const H5FD_mem_t map[H5FD_MEM_NTYPES] = H5FD_FLMAP_SINGLE;
    std::memcpy(c.fl_map, map, sizeof map);
    return c;
}
} // namespace

bool native_fapl(hid_t fapl, const os_txn *t) noexcept
{
    auto b = binding(fapl);
    hid_t vol;
    if (!b || b->txn != t || b->serial != t->info.serial || H5Pget_vol_id(fapl, &vol) < 0)
        return false;
    int cmp = -1;
    bool native = H5VLcmp_connector_cls(&cmp, vol, H5VL_NATIVE) >= 0 && cmp == 0;
    return H5VLclose(vol) >= 0 && native;
}

herr_t H5Pset_fapl_objstore(hid_t fapl, os_txn_t *t)
{
    if (!t || t->mode == OS_FORK || t->info.state != OS_READY)
        return error(__func__, "expected ready file transaction");
    static const auto cls = make_class();
    if (driver < 0 || H5Iis_valid(driver) <= 0)
        driver = H5FDregister(&cls);
    binding_t b{t, t->info.serial};
    if (driver < 0 || H5Pset_driver(fapl, driver, &b) < 0)
        return -1;
    return H5Pset_fclose_degree(fapl, H5F_CLOSE_SEMI);
}
