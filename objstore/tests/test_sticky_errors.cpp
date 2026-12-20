#include <sys/wait.h>

#include "H5FDdevelop.h"
#include "common.hpp"

// Each case runs in a forked child: a failed write/flush/truncate during close can leave HDF5
// with a live file ID whose shared state is gone, and that must not take the test runner down.

namespace {

struct sticky_t {
    int         set;
    std::string cb;
    uint64_t    seq;
};

sticky_t
sticky(const objstore_probe_txn_t *t)
{
    char     cb[32] = "";
    uint64_t seq    = 0;
    int      r      = objstore_probe_txn_sticky_error(t, cb, sizeof cb, &seq);
    return {r, cb, seq};
}

void
say_sticky(const char *tag, const sticky_t &s)
{
    std::fprintf(stderr, "[%s] sticky set=%d callback=%s seq=%llu\n", tag, s.set, s.cb.c_str(),
                 (unsigned long long)s.seq);
}

const rec_t *
rec_by_seq(const std::vector<rec_t> &t, uint64_t seq)
{
    for (const auto &r : t)
        if (r.seq == seq)
            return &r;
    return nullptr;
}

struct session_t {
    std::string           path = tmp_path("sticky");
    objstore_probe_txn_t *txn  = objstore_probe_txn_create();
    hid_t                 fapl = H5Pcreate(H5P_FILE_ACCESS);
    hid_t                 f    = -1;
    hid_t                 ds   = -1;
    session_t()
    {
        CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);
        f = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
        CHECK(f >= 0);
        hsize_t dims[1] = {64};
        hid_t   sp      = H5Screate_simple(1, dims, nullptr);
        ds              = H5Dcreate2(f, "ds", H5T_NATIVE_INT, sp, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        CHECK(ds >= 0);
        H5Sclose(sp);
    }
    void
    write_data()
    {
        int buf[64];
        for (int i = 0; i < 64; ++i)
            buf[i] = i;
        CHECK(H5Dwrite(ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf) >= 0);
    }
};

int
case_write_then_flush()
{
    session_t s;
    CHECK(sticky(s.txn).set == 0);
    objstore_probe_trace_clear();
    CHECK(objstore_probe_fault_set("write", 1) == 0);
    s.write_data();
    herr_t fl1 = H5Fflush(s.f, H5F_SCOPE_GLOBAL);
    objstore_probe_fault_clear();
    sticky_t st1 = sticky(s.txn);
    say_sticky("after failed flush", st1);
    CHECK(st1.set == 1 && st1.cb == "write");
    const auto   t1 = trace();
    const rec_t *r  = rec_by_seq(t1, st1.seq);
    CHECK(r && std::string(r->callback) == "write" && r->status == -1);

    objstore_probe_trace_clear();
    herr_t   fl2 = H5Fflush(s.f, H5F_SCOPE_GLOBAL);
    sticky_t st2 = sticky(s.txn);
    CHECK(fl2 >= 0); // the sticky error is a record, it does not poison later flushes
    {
        // Retention is not vacuous: later operations on the same transaction succeeded.
        const auto t2       = trace();
        int        ok_after = 0;
        for (const auto &r : t2)
            if ((std::string(r.callback) == "write" || std::string(r.callback) == "flush") && r.status == 0 &&
                r.seq > st1.seq)
                ++ok_after;
        CHECK(ok_after >= 1);
    }
    say_sticky("after second flush", st2);
    std::fprintf(stderr, "OBSERVATION: write fault: H5Dwrite ok, H5Fflush #1 -> %d, H5Fflush #2 -> %d\n",
                 (int)fl1, (int)fl2);
    CHECK(st2.set == 1 && st2.cb == st1.cb && st2.seq == st1.seq);

    // A second, different failure must not replace the first.
    CHECK(objstore_probe_fault_set("flush", 1) == 0);
    (void)H5Fflush(s.f, H5F_SCOPE_GLOBAL);
    objstore_probe_fault_clear();
    sticky_t st3 = sticky(s.txn);
    say_sticky("after injected flush", st3);
    {
        // The injected flush really failed and was recorded, yet the first error is kept.
        const auto t3           = trace();
        bool       flush_failed = false;
        for (const auto &r : t3)
            if (std::string(r.callback) == "flush" && r.status == -1 && r.seq > st1.seq)
                flush_failed = true;
        CHECK(flush_failed);
    }
    CHECK(st3.set == 1 && st3.cb == "write" && st3.seq == st1.seq);
    dump_trace();
    return 0;
}

int
case_close_fault(const char *cb)
{
    session_t s;
    s.write_data();
    CHECK(H5Dclose(s.ds) >= 0);
    objstore_probe_trace_clear();
    CHECK(objstore_probe_fault_set_closing(cb, 1, 1) == 0);
    herr_t rc1 = H5Fclose(s.f);
    objstore_probe_fault_clear();
    const int valid_after = (int)H5Iis_valid(s.f);
    const int att_after   = objstore_probe_txn_attachments(s.txn);
    auto      t           = trace();
    const int vfd_closes  = count_cb(t, "close");
    sticky_t  st          = sticky(s.txn);
    say_sticky(cb, st);
    std::fprintf(
        stderr,
        "OBSERVATION: %s fault with closing=1: H5Fclose -> %d, VFD close calls=%d, file id valid=%d, "
        "attachments=%d\n",
        cb, (int)rc1, vfd_closes, valid_after, att_after);
    H5Eclear2(H5E_DEFAULT);
    CHECK(st.set == 1 && st.cb == cb);
    const rec_t *r = rec_by_seq(t, st.seq);
    CHECK(r && std::string(r->callback) == cb && r->status == -1 && r->closing == 1);
    // OBSERVATION: H5Fclose reports failure, yet the VFD close ran (attachment count 0) and
    // the file ID is still valid: the trap described in the task (H5F__dest closed the VFD
    // and left a live ID).
    CHECK(rc1 < 0);
    CHECK(vfd_closes == 1);
    CHECK(att_after == 0);
    CHECK(valid_after > 0);
    herr_t rc2 = H5Fclose(s.f);
    std::fprintf(stderr, "OBSERVATION: second H5Fclose -> %d, file id valid=%d\n", (int)rc2,
                 (int)H5Iis_valid(s.f));
    CHECK(count_cb(trace(), "close") == 1); // the VFD is not closed twice
    CHECK(rc2 >= 0 && H5Iis_valid(s.f) <= 0);
    sticky_t st_after = sticky(s.txn);
    say_sticky("after second close", st_after);
    CHECK(st_after.set == 1 && st_after.cb == cb && st_after.seq == st.seq);
    H5Pclose(s.fapl);
    CHECK(objstore_probe_txn_free(s.txn) == OBJSTORE_PROBE_OK);
    ::unlink(s.path.c_str());
    dump_trace();
    return 0;
}

// First failure is a non-closing flush, then a write fails: the flush stays.
int
case_flush_first()
{
    session_t s;
    s.write_data();
    objstore_probe_trace_clear();
    CHECK(objstore_probe_fault_set_closing("flush", 1, 0) == 0);
    herr_t fl = H5Fflush(s.f, H5F_SCOPE_GLOBAL);
    objstore_probe_fault_clear();
    sticky_t st1 = sticky(s.txn);
    say_sticky("flush first", st1);
    std::fprintf(stderr, "OBSERVATION: injected non-closing flush: H5Fflush -> %d\n", (int)fl);
    CHECK(st1.set == 1 && st1.cb == "flush");
    const auto   tr = trace();
    const rec_t *r  = rec_by_seq(tr, st1.seq);
    CHECK(r && std::string(r->callback) == "flush" && r->status == -1 && r->closing == 0);

    // A different, later failure: the next write that reaches the VFD fails.
    CHECK(objstore_probe_fault_set("write", 1) == 0);
    int buf[64] = {};
    (void)H5Dwrite(s.ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf);
    (void)H5Fflush(s.f, H5F_SCOPE_GLOBAL);
    objstore_probe_fault_clear();
    bool write_failed = false;
    for (const auto &x : trace())
        if (std::string(x.callback) == "write" && x.status == -1 && x.seq > st1.seq)
            write_failed = true;
    CHECK(write_failed);
    sticky_t st2 = sticky(s.txn);
    say_sticky("flush first, after write failure", st2);
    CHECK(st2.set == 1 && st2.cb == "flush" && st2.seq == st1.seq);
    dump_trace();
    return 0;
}

// First failure is a non-closing truncate reached through H5Fflush (OBSERVATION: H5Fflush calls
// truncate with closing=0), then a write fails: the truncate stays.
int
case_truncate_via_flush()
{
    session_t s;
    s.write_data();
    objstore_probe_trace_clear();
    CHECK(objstore_probe_fault_set_closing("truncate", 1, 0) == 0);
    herr_t fl = H5Fflush(s.f, H5F_SCOPE_GLOBAL);
    objstore_probe_fault_clear();
    sticky_t st1 = sticky(s.txn);
    say_sticky("truncate via flush", st1);
    std::fprintf(stderr, "OBSERVATION: injected non-closing truncate: H5Fflush -> %d\n", (int)fl);
    CHECK(st1.set == 1 && st1.cb == "truncate");
    const auto   tr = trace();
    const rec_t *r  = rec_by_seq(tr, st1.seq);
    CHECK(r && std::string(r->callback) == "truncate" && r->status == -1 && r->closing == 0);
    CHECK(objstore_probe_fault_set("write", 1) == 0);
    int buf[64] = {};
    (void)H5Dwrite(s.ds, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, buf);
    (void)H5Fflush(s.f, H5F_SCOPE_GLOBAL);
    objstore_probe_fault_clear();
    bool write_failed = false;
    for (const auto &x : trace())
        if (std::string(x.callback) == "write" && x.status == -1 && x.seq > st1.seq)
            write_failed = true;
    CHECK(write_failed);
    sticky_t st2 = sticky(s.txn);
    CHECK(st2.set == 1 && st2.cb == "truncate" && st2.seq == st1.seq);
    return 0;
}

// Same through the public VFD API, without HDF5 above the driver.
int
case_truncate_first()
{
    auto  path = tmp_path("sticky_trunc");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);
    H5FD_t *vf = H5FDopen(path.c_str(), H5F_ACC_RDWR | H5F_ACC_CREAT | H5F_ACC_TRUNC, fapl, HADDR_MAX);
    CHECK(vf);
    CHECK(H5FDset_eoa(vf, H5FD_MEM_DRAW, 1024) >= 0);
    objstore_probe_trace_clear();
    CHECK(objstore_probe_fault_set("truncate", 1) == 0);
    CHECK(H5FDtruncate(vf, H5P_DEFAULT, false) < 0);
    objstore_probe_fault_clear();
    H5Eclear2(H5E_DEFAULT);
    sticky_t st1 = sticky(txn);
    say_sticky("truncate first", st1);
    CHECK(st1.set == 1 && st1.cb == "truncate");
    const auto   tr = trace();
    const rec_t *r  = rec_by_seq(tr, st1.seq);
    CHECK(r && std::string(r->callback) == "truncate" && r->status == -1 && r->closing == 0);

    CHECK(objstore_probe_fault_set("write", 1) == 0);
    char b[16] = {1};
    CHECK(H5FDwrite(vf, H5FD_MEM_DRAW, H5P_DEFAULT, 0, sizeof b, b) < 0);
    objstore_probe_fault_clear();
    H5Eclear2(H5E_DEFAULT);
    sticky_t st2 = sticky(txn);
    say_sticky("truncate first, after write failure", st2);
    CHECK(st2.set == 1 && st2.cb == "truncate" && st2.seq == st1.seq);
    CHECK(H5FDwrite(vf, H5FD_MEM_DRAW, H5P_DEFAULT, 0, sizeof b, b) >= 0); // not poisoned
    CHECK(H5FDclose(vf) >= 0);
    H5Pclose(fapl);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
    ::unlink(path.c_str());
    return 0;
}

int
run_child(const char *name, int (*fn)())
{
    std::fflush(nullptr);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
        int rc = fn();
        std::fflush(nullptr);
        _exit(rc);
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid);
    std::fprintf(stderr, "OBSERVATION: case %s child: exited=%d exit_status=%d signaled=%d signal=%d\n", name,
                 WIFEXITED(st) ? 1 : 0, WIFEXITED(st) ? WEXITSTATUS(st) : -1, WIFSIGNALED(st) ? 1 : 0,
                 WIFSIGNALED(st) ? WTERMSIG(st) : 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    return 0;
}

} // namespace

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    run_child("write_then_flush", case_write_then_flush);
    run_child("flush_first", case_flush_first);
    run_child("truncate_via_flush", case_truncate_via_flush);
    run_child("truncate_first", case_truncate_first);
    run_child("flush_closing", [] { return case_close_fault("flush"); });
    run_child("truncate_closing", [] { return case_close_fault("truncate"); });
    return 0;
}
