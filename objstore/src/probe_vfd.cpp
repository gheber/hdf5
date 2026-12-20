#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>

#include "H5FDdevelop.h"
#include "objstore_probe.h"
#include "probe_core.hpp"

#ifndef OBJSTORE_PROBE_DEFAULT_FLMAP
#define OBJSTORE_PROBE_DEFAULT_FLMAP 0
#endif

#define OBJSTORE__ERR(minor, msg)                                                                            \
    H5Epush2(H5E_DEFAULT, __FILE__, __func__, __LINE__, H5E_ERR_CLS, H5E_VFL, minor, "%s", msg)

namespace objstore::probe {
namespace {

struct fapl_info_t {
    objstore_probe_txn       *txn = nullptr;
    objstore_probe_features_t features{1, 1, 1, 1};
};

struct file_t {
    H5FD_t                    pub; // must stay first: HDF5 hands us H5FD_t* for the whole object
    int                       fd          = -1;
    haddr_t                   eoa         = 0;
    haddr_t                   eof         = 0; // logical: high-water mark of written bytes
    uint64_t                  instance_id = 0;
    uint64_t                  serial      = 0;
    objstore_probe_txn       *txn         = nullptr;
    objstore_probe_features_t features{1, 1, 1, 1};
    bool                      bound_here = false;
    std::string               name;

    file_t()                          = default;
    file_t(const file_t &)            = delete;
    file_t &operator=(const file_t &) = delete;
    ~file_t()
    {
        if (fd >= 0)
            ::close(fd);
    }
};

std::atomic<int> g_enforce{1};

bool
is_sticky_cb(const char *cb)
{
    return !std::strcmp(cb, "write") || !std::strcmp(cb, "flush") || !std::strcmp(cb, "truncate");
}

void
record_sticky(objstore_probe_txn *txn, const char *cb, uint64_t seq)
{
    std::lock_guard lk(txn->mu);
    if (txn->sticky_set)
        return;
    txn->sticky_set = true;
    txn->sticky_cb  = cb;
    txn->sticky_seq = seq;
}

// Appends one record when it goes out of scope, so every return path is traced.
class call_t {
  public:
    call_t(const char *cb, const file_t *f, int closing = -1)
        : rec_(make_record(cb)), f_(f), fault_(fault_hit(cb, closing))
    {
        if (f_) {
            rec_.instance_id = f_->instance_id;
            rec_.txn_serial  = f_->serial;
            rec_.eoa_before  = f_->eoa;
            rec_.eof_before  = f_->eof;
        }
    }
    ~call_t() noexcept
    {
        if (f_) {
            rec_.eoa_after = f_->eoa;
            rec_.eof_after = f_->eof;
        }
        rec_.status = status_;
        // A record that cannot be appended is dropped; a destructor must not throw.
        const uint64_t seq = trace_append_noexcept(rec_);
        if (status_ != 0 && f_ && f_->txn && is_sticky_cb(rec_.callback)) {
            try {
                record_sticky(f_->txn, rec_.callback, seq);
            }
            catch (...) {
            }
        }
    }
    call_t(const call_t &)            = delete;
    call_t &operator=(const call_t &) = delete;

    record_t &
    rec()
    {
        return rec_;
    }
    bool
    injected() const
    {
        return fault_;
    }
    // Re-bind after the file object came into being (open) or went away (close).
    void
    attach(const file_t *f)
    {
        f_               = f;
        rec_.instance_id = f->instance_id;
        rec_.txn_serial  = f->serial;
        rec_.eoa_before  = f->eoa;
        rec_.eof_before  = f->eof;
    }
    void
    detach_snapshot()
    {
        if (f_) {
            rec_.eoa_after = f_->eoa;
            rec_.eof_after = f_->eof;
        }
        f_ = nullptr;
    }
    herr_t
    ok(herr_t v = 0)
    {
        status_ = static_cast<int>(v);
        return v;
    }
    herr_t
    fail(H5E_minor_t minor, const char *msg)
    {
        OBJSTORE__ERR(minor, msg);
        status_ = -1;
        return -1;
    }

  private:
    record_t      rec_;
    const file_t *f_;
    bool          fault_;
    int           status_ = -1;
};

// ---- FAPL callbacks ----

void *
fapl_copy_impl(const void *p)
{
    call_t c("fapl_copy", nullptr);
    auto  *src = static_cast<const fapl_info_t *>(p);
    if (c.injected()) {
        c.fail(H5E_CANTCOPY, "injected fapl_copy fault");
        return nullptr;
    }
    auto dst = std::make_unique<fapl_info_t>(*src);
    if (dst->txn) {
        uint64_t serial = 0;
        if (!txn_live_serial(dst->txn, serial)) {
            c.fail(H5E_CANTCOPY, "transaction handle already freed");
            return nullptr;
        }
        c.rec().txn_serial = serial;
        c.rec().aux        = static_cast<uint64_t>(++dst->txn->fapl_borrows);
    }
    c.ok();
    return dst.release(); // owned by HDF5 until fapl_free
}

herr_t
fapl_free_impl(void *p)
{
    std::unique_ptr<fapl_info_t> info(static_cast<fapl_info_t *>(p));
    call_t                       c("fapl_free", nullptr);
    uint64_t                     serial = 0;
    if (info->txn && txn_live_serial(info->txn, serial)) {
        c.rec().txn_serial = serial;
        c.rec().aux        = static_cast<uint64_t>(--info->txn->fapl_borrows);
    }
    return c.ok();
}

void *
fapl_get_impl(H5FD_t *f)
{
    auto       *file = reinterpret_cast<file_t *>(f);
    call_t      c("fapl_get", file);
    fapl_info_t tmp{file->txn, file->features};
    if (tmp.txn && txn_is_live(tmp.txn))
        c.rec().aux = static_cast<uint64_t>(tmp.txn->fapl_borrows.load() + 1);
    // fapl_copy_impl logs its own record and does the increment.
    void *r = fapl_copy_impl(&tmp);
    c.ok(r ? 0 : -1);
    return r;
}

// ---- file callbacks ----

H5FD_t *
open_impl(const char *name, unsigned flags, hid_t fapl, haddr_t maxaddr)
{
    call_t c("open", nullptr);
    c.rec().aux  = flags;
    c.rec().size = maxaddr;
    auto fail    = [&](H5E_minor_t m, const char *msg) -> H5FD_t    *{
        c.fail(m, msg);
        return nullptr;
    };
    if (c.injected())
        return fail(H5E_CANTOPENFILE, "injected open fault");
    if (!name || !*name)
        return fail(H5E_BADVALUE, "invalid file name");

    H5F_close_degree_t degree = H5F_CLOSE_DEFAULT;
    if (H5Pget_fclose_degree(fapl, &degree) < 0)
        return fail(H5E_CANTGET, "cannot read close degree");
    if (g_enforce.load() && degree != H5F_CLOSE_SEMI)
        return fail(H5E_BADVALUE, "objstore probe requires H5F_CLOSE_SEMI");

    const auto *info = static_cast<const fapl_info_t *>(H5Pget_driver_info(fapl));
    if (!info)
        return fail(H5E_BADVALUE, "FAPL carries no objstore probe info");

    const bool rdwr = (flags & H5F_ACC_RDWR) != 0;
    auto       f    = std::make_unique<file_t>();
    f->name         = name;
    f->txn          = info->txn;
    f->features     = info->features;

    // Undoes the attachment count and the name binding on every early exit; the
    // descriptor is closed by ~file_t.
    struct rollback_t {
        file_t *f;
        bool    counted = false;
        bool    armed   = true;
        ~rollback_t() noexcept
        {
            if (!armed || !f->txn)
                return;
            try {
                if (counted && txn_is_live(f->txn))
                    txn_event(f->serial, "attach_dec", f->instance_id, --f->txn->attachments);
                if (f->bound_here && txn_is_live(f->txn)) {
                    std::lock_guard lk(f->txn->mu);
                    f->txn->bound_name.clear();
                }
            }
            catch (...) {
            }
        }
    } rb{f.get()};

    if (f->txn) {
        uint64_t serial = 0;
        if (!txn_live_serial(f->txn, serial))
            return fail(H5E_BADVALUE, "transaction handle already freed");
        c.rec().txn_serial = serial;
        f->serial          = serial;
        std::lock_guard lk(f->txn->mu);
        if (!f->txn->bound_name.empty() && f->txn->bound_name != f->name)
            return fail(H5E_BADVALUE, "transaction is bound to a different file name");
        if (f->txn->bound_name.empty()) {
            f->txn->bound_name = f->name;
            f->bound_here      = true;
        }
    }
    else {
        if (rdwr)
            return fail(H5E_BADVALUE, "writable open needs a transaction");
        f->serial          = next_serial();
        c.rec().txn_serial = f->serial;
    }
    f->instance_id = next_instance_id();

    int oflags = rdwr ? O_RDWR : O_RDONLY;
    if (flags & H5F_ACC_TRUNC)
        oflags |= O_TRUNC;
    if (flags & H5F_ACC_CREAT)
        oflags |= O_CREAT;
    if (flags & H5F_ACC_EXCL)
        oflags |= O_EXCL;
    f->fd = ::open(name, oflags, 0666);
    if (f->fd < 0)
        return fail(H5E_CANTOPENFILE, std::strerror(errno));
    struct stat sb;
    if (::fstat(f->fd, &sb) < 0)
        return fail(H5E_CANTOPENFILE, "fstat failed");
    f->eof = static_cast<haddr_t>(sb.st_size);
    f->eoa = 0;
    c.attach(f.get());
    if (f->txn) {
        int n      = ++f->txn->attachments;
        rb.counted = true;
        txn_event(f->serial, "attach_inc", f->instance_id, n);
    }
    c.ok();
    rb.armed = false;
    return reinterpret_cast<H5FD_t *>(f.release()); // freed in close_impl
}

herr_t
close_impl(H5FD_t *_f)
{
    std::unique_ptr<file_t> f(reinterpret_cast<file_t *>(_f));
    call_t                  c("close", f.get());
    herr_t                  rc = 0;
    // The descriptor is released whether or not a fault is injected; the fault only changes the status.
    const int cr = ::close(f->fd);
    f->fd        = -1;
    if (c.injected())
        rc = c.fail(H5E_CLOSEERROR, "injected close fault");
    else if (cr < 0)
        rc = c.fail(H5E_CLOSEERROR, "close failed");
    else
        c.ok();
    c.detach_snapshot();
    if (f->txn && txn_is_live(f->txn)) {
        // Nothing of the transaction may be read once the count can reach zero.
        const uint64_t serial = f->serial;
        const int      n      = --f->txn->attachments;
        txn_event(serial, "attach_dec", f->instance_id, n);
    }
    return rc;
}

int
cmp_impl(const H5FD_t *a, const H5FD_t *b)
{
    auto  *fa = reinterpret_cast<const file_t *>(a);
    auto  *fb = reinterpret_cast<const file_t *>(b);
    call_t c("cmp", fa);
    c.rec().aux = fb->serial;
    int r       = fa->serial < fb->serial ? -1 : (fa->serial > fb->serial ? 1 : 0);
    c.ok(r);
    return r;
}

herr_t
query_impl(const H5FD_t *f, unsigned long *flags)
{
    call_t c("query", reinterpret_cast<const file_t *>(f));
    if (flags) {
        // HDF5 also queries the class with f == NULL (H5FD_driver_query); report defaults then.
        const objstore_probe_features_t defaults{1, 1, 1, 1};
        const auto                     &ft = f ? reinterpret_cast<const file_t *>(f)->features : defaults;
        *flags = H5FD_FEAT_DEFAULT_VFD_COMPATIBLE | H5FD_FEAT_READWRITE_NO_H5_CALLS;
        if (ft.aggregate_metadata)
            *flags |= H5FD_FEAT_AGGREGATE_METADATA;
        if (ft.accumulate_metadata)
            *flags |= H5FD_FEAT_ACCUMULATE_METADATA;
        if (ft.data_sieve)
            *flags |= H5FD_FEAT_DATA_SIEVE;
        if (ft.aggregate_smalldata)
            *flags |= H5FD_FEAT_AGGREGATE_SMALLDATA;
        c.rec().aux = *flags;
    }
    return c.ok();
}

haddr_t
get_eoa_impl(const H5FD_t *f, H5FD_mem_t t)
{
    auto  *file = reinterpret_cast<const file_t *>(f);
    call_t c("get_eoa", file);
    c.rec().mem_type = t;
    c.rec().addr     = file->eoa;
    c.ok();
    return file->eoa;
}

herr_t
set_eoa_impl(H5FD_t *f, H5FD_mem_t t, haddr_t addr)
{
    auto  *file = reinterpret_cast<file_t *>(f);
    call_t c("set_eoa", file);
    c.rec().mem_type = t;
    c.rec().addr     = addr;
    if (c.injected())
        return c.fail(H5E_CANTSET, "injected set_eoa fault");
    file->eoa = addr;
    return c.ok();
}

haddr_t
get_eof_impl(const H5FD_t *f, H5FD_mem_t t)
{
    auto  *file = reinterpret_cast<const file_t *>(f);
    call_t c("get_eof", file);
    c.rec().mem_type = t;
    c.rec().addr     = file->eof; // logical EOF, never EOA
    c.ok();
    return file->eof;
}

herr_t
get_handle_impl(H5FD_t *f, hid_t, void **handle)
{
    auto  *file = reinterpret_cast<file_t *>(f);
    call_t c("get_handle", file);
    if (!handle)
        return c.fail(H5E_BADVALUE, "null handle pointer");
    *handle = &file->fd;
    return c.ok();
}

herr_t
read_impl(H5FD_t *f, H5FD_mem_t t, hid_t, haddr_t addr, size_t size, void *buf)
{
    auto  *file = reinterpret_cast<file_t *>(f);
    call_t c("read", file);
    c.rec().mem_type = t;
    c.rec().addr     = addr;
    c.rec().size     = size;
    if (c.injected())
        return c.fail(H5E_READERROR, "injected read fault");
    if (addr > file->eoa || size > file->eoa - addr)
        return c.fail(H5E_ARGS, "read past EOA");
    auto  *out  = static_cast<unsigned char *>(buf);
    size_t done = 0;
    // Bytes at or past logical EOF read as zero without touching the file.
    const size_t from_file =
        addr >= file->eof ? 0 : static_cast<size_t>(std::min<haddr_t>(size, file->eof - addr));
    while (done < from_file) {
        ssize_t n = ::pread(file->fd, out + done, from_file - done, static_cast<off_t>(addr + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return c.fail(H5E_READERROR, std::strerror(errno));
        }
        if (n == 0)
            break; // sparse tail not yet on disk
        done += static_cast<size_t>(n);
    }
    if (size > done)
        std::memset(out + done, 0, size - done);
    return c.ok();
}

herr_t
write_impl(H5FD_t *f, H5FD_mem_t t, hid_t, haddr_t addr, size_t size, const void *buf)
{
    auto  *file = reinterpret_cast<file_t *>(f);
    call_t c("write", file);
    c.rec().mem_type = t;
    c.rec().addr     = addr;
    c.rec().size     = size;
    if (c.injected())
        return c.fail(H5E_WRITEERROR, "injected write fault");
    if (addr > file->eoa || size > file->eoa - addr)
        return c.fail(H5E_ARGS, "write past EOA");
    auto  *in   = static_cast<const unsigned char *>(buf);
    size_t done = 0;
    while (done < size) {
        ssize_t n = ::pwrite(file->fd, in + done, size - done, static_cast<off_t>(addr + done));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return c.fail(H5E_WRITEERROR, std::strerror(errno));
        }
        done += static_cast<size_t>(n);
    }
    file->eof = std::max<haddr_t>(file->eof, addr + size);
    return c.ok();
}

herr_t
flush_impl(H5FD_t *f, hid_t, hbool_t closing)
{
    auto  *file = reinterpret_cast<file_t *>(f);
    call_t c("flush", file, closing ? 1 : 0);
    c.rec().closing = closing ? 1 : 0;
    if (c.injected())
        return c.fail(H5E_WRITEERROR, "injected flush fault");
#ifdef OBJSTORE_PROBE_FSYNC
    if (::fsync(file->fd) < 0)
        return c.fail(H5E_WRITEERROR, std::strerror(errno));
#endif
    return c.ok();
}

herr_t
truncate_impl(H5FD_t *f, hid_t, hbool_t closing)
{
    auto  *file = reinterpret_cast<file_t *>(f);
    call_t c("truncate", file, closing ? 1 : 0);
    c.rec().closing = closing ? 1 : 0;
    if (c.injected())
        return c.fail(H5E_SEEKERROR, "injected truncate fault");
    if (::ftruncate(file->fd, static_cast<off_t>(file->eoa)) < 0)
        return c.fail(H5E_SEEKERROR, std::strerror(errno));
    file->eof = file->eoa;
    return c.ok();
}

// The probe records lock traffic but takes no OS lock: a flock would make a
// second open of the same path fail, which would hide what HDF5 does next.
herr_t
lock_impl(H5FD_t *f, hbool_t rw)
{
    call_t c("lock", reinterpret_cast<file_t *>(f));
    c.rec().aux = rw ? 1 : 0;
    if (c.injected())
        return c.fail(H5E_CANTLOCKFILE, "injected lock fault");
    return c.ok();
}

herr_t
unlock_impl(H5FD_t *f)
{
    call_t c("unlock", reinterpret_cast<file_t *>(f));
    if (c.injected())
        return c.fail(H5E_CANTUNLOCKFILE, "injected unlock fault");
    return c.ok();
}

// No C++ exception may reach HDF5: every callback is installed through this wrapper.
template <class F> struct sig_t;
template <class R, class... A> struct sig_t<R (*)(A...)> {
    template <auto Fn, auto Fail>
    static R
    call(A... a) noexcept
    {
        try {
            return Fn(a...);
        }
        catch (...) {
            OBJSTORE__ERR(H5E_CANTINIT, "C++ exception in probe callback");
            if constexpr (std::is_pointer_v<R>)
                return nullptr;
            else
                return static_cast<R>(Fail);
        }
    }
};
template <auto Fn, auto Fail> constexpr auto guarded = &sig_t<decltype(Fn)>::template call<Fn, Fail>;

H5FD_class_t
make_class(const char *name, H5FD_class_value_t value, bool single)
{
    H5FD_class_t c;
    std::memset(&c, 0, sizeof c);
    c.version    = H5FD_CLASS_VERSION;
    c.value      = value;
    c.name       = name;
    c.maxaddr    = static_cast<haddr_t>(INT64_MAX); // pread offsets are off_t
    c.fc_degree  = H5F_CLOSE_SEMI;
    c.fapl_size  = sizeof(fapl_info_t);
    c.fapl_get   = guarded<fapl_get_impl, 0>;
    c.fapl_copy  = guarded<fapl_copy_impl, 0>;
    c.fapl_free  = guarded<fapl_free_impl, -1>;
    c.open       = guarded<open_impl, 0>;
    c.close      = guarded<close_impl, -1>;
    c.cmp        = guarded<cmp_impl, -1>;
    c.query      = guarded<query_impl, -1>;
    c.get_eoa    = guarded<get_eoa_impl, HADDR_UNDEF>;
    c.set_eoa    = guarded<set_eoa_impl, -1>;
    c.get_eof    = guarded<get_eof_impl, HADDR_UNDEF>;
    c.get_handle = guarded<get_handle_impl, -1>;
    c.read       = guarded<read_impl, -1>;
    c.write      = guarded<write_impl, -1>;
    c.flush      = guarded<flush_impl, -1>;
    c.truncate   = guarded<truncate_impl, -1>;
    c.lock       = guarded<lock_impl, -1>;
    c.unlock     = guarded<unlock_impl, -1>;
    // alloc and free stay NULL: HDF5 does its own free-space management.
    const H5FD_mem_t dich[H5FD_MEM_NTYPES]    = H5FD_FLMAP_DICHOTOMY;
    const H5FD_mem_t single_[H5FD_MEM_NTYPES] = H5FD_FLMAP_SINGLE;
    std::memcpy(c.fl_map, single ? single_ : dich, sizeof c.fl_map);
    return c;
}

const H5FD_class_t g_class_dich   = make_class("objstore_probe", 512, false);
const H5FD_class_t g_class_single = make_class("objstore_probe_single", 513, true);

} // namespace
} // namespace objstore::probe

using namespace objstore::probe;

extern "C" {

hid_t
objstore_probe_register(objstore_probe_flmap_t flmap)
{
    return c_guard<hid_t>(H5I_INVALID_HID, [flmap] {
        static std::mutex mu;
        static hid_t      ids[2] = {H5I_INVALID_HID, H5I_INVALID_HID};
        std::lock_guard   lk(mu);
        const int         i = flmap == OBJSTORE_PROBE_FLMAP_SINGLE ? 1 : 0;
        // The id goes stale if the application calls H5close; re-register then.
        if (ids[i] != H5I_INVALID_HID && H5Iis_valid(ids[i]) > 0)
            return ids[i];
        ids[i] = H5FDregister(i ? &g_class_single : &g_class_dich);
        return ids[i];
    });
}

void
objstore_probe_features_default(objstore_probe_features_t *out)
{
    if (out)
        *out = objstore_probe_features_t{1, 1, 1, 1}; // cannot throw
}

herr_t
H5Pset_fapl_objstore_probe_ex(hid_t fapl, objstore_probe_txn_t *txn, objstore_probe_flmap_t flmap,
                              const objstore_probe_features_t *features)
{
    return c_guard<herr_t>(-1, [&]() -> herr_t {
        hid_t id = objstore_probe_register(flmap);
        if (id < 0)
            return -1;
        fapl_info_t info{txn};
        if (features)
            info.features = *features;
        if (H5Pset_driver(fapl, id, &info) < 0) // copies info through fapl_copy
            return -1;
        return H5Pset_fclose_degree(fapl, H5F_CLOSE_SEMI);
    });
}

herr_t
H5Pset_fapl_objstore_probe_flmap(hid_t fapl, objstore_probe_txn_t *txn, objstore_probe_flmap_t flmap)
{
    return H5Pset_fapl_objstore_probe_ex(fapl, txn, flmap, nullptr);
}

herr_t
H5Pset_fapl_objstore_probe(hid_t fapl, objstore_probe_txn_t *txn)
{
    return H5Pset_fapl_objstore_probe_flmap(
        fapl, txn, static_cast<objstore_probe_flmap_t>(OBJSTORE_PROBE_DEFAULT_FLMAP));
}

void
objstore_probe_set_enforce_close_degree(int enforce)
{
    g_enforce.store(enforce != 0);
}

} // extern "C"
