#include "gates.hpp"

namespace gates {
namespace {
void
bounds(const fixture_t &s, bool reader)
{
    auto t      = s.begin(reader ? OS_BRANCH : OS_UPDATE);
    auto [c, f] = nt::callbacks(t);
    CHECK(c && f && info(t).attachments == 1 && !info(t).owns_file && !info(t).borrows);
    CHECK(os_free(&t) == OS_BUSY && os_abort(t) == OS_BUSY);
    auto          set   = [&](haddr_t a) { return c->set_eoa(f, H5FD_MEM_SUPER, a); };
    auto          eoa   = [&] { return c->get_eoa(f, H5FD_MEM_DRAW); };
    auto          eof   = [&] { return c->get_eof(f, H5FD_MEM_DEFAULT); };
    unsigned char b     = 42;
    auto          read  = [&](haddr_t a, size_t n) { return c->read(f, H5FD_MEM_DRAW, 0, a, n, &b); };
    auto          write = [&](haddr_t a, size_t n) { return c->write(f, H5FD_MEM_DRAW, 0, a, n, &b); };
    CHECK(!eoa() && eof() == s.length);
    CHECK(set(8) >= 0 && eoa() == 8 && read(0, 1) >= 0 && b == 0x89);
    CHECK(set(s.length + 10) >= 0 && eof() == s.length);
    CHECK(read(s.length + 9, 1) >= 0 && !b && read(eoa(), 0) >= 0);
    CHECK(c->flush(f, 0, false) >= 0 && eof() == s.length);
    if (reader) {
        CHECK(c->truncate(f, 0, true) >= 0 && eof() == s.length);
        CHECK(set(1) >= 0 && c->truncate(f, 0, false) >= 0 && eof() == s.length);
        CHECK(write(0, 1) < 0 && info(t).first_failure && traffic() == traffic_t{});
    }
    else {
        CHECK(write(eoa(), 0) >= 0 && eof() == s.length);
        CHECK(c->truncate(f, 0, true) >= 0 && eof() == s.length + 10);
        CHECK(set(s.length - 1) >= 0 && eof() == s.length + 10);
        CHECK(c->truncate(f, 0, true) >= 0 && eof() == s.length - 1);
        CHECK(set(eof() + 1) >= 0 && read(eoa() + 1, 0) < 0);
        constexpr auto limit = std::min<uint64_t>(INT64_MAX, HADDR_MAX);
        CHECK(c->maxaddr == limit && set(limit) >= 0 && eoa() == limit);
        CHECK(set(limit + 1) < 0 && set(HADDR_UNDEF) < 0 && eoa() == limit);
        CHECK(read(limit, 0) >= 0 && write(limit, 0) >= 0 && eof() == s.length - 1);
        b = 71;
        CHECK(read(limit, 1) < 0 && read(limit + 1, 0) < 0 && read(HADDR_UNDEF, 0) < 0);
        CHECK(read(limit - 1, SIZE_MAX) < 0 && c->read(f, H5FD_MEM_DRAW, 0, 0, 1, nullptr) < 0);
        CHECK(b == 71 && !info(t).first_failure);
        CHECK(write(limit - 1, 1) >= 0 && eof() == limit);
        b = 0;
        CHECK(read(limit - 1, 1) >= 0 && b == 71);
        CHECK(write(limit, 1) < 0 && write(limit + 1, 0) < 0 && write(HADDR_UNDEF, 0) < 0);
        CHECK(write(limit - 1, SIZE_MAX) < 0 && c->write(f, H5FD_MEM_DRAW, 0, 0, 1, nullptr) < 0);
        CHECK(eoa() == limit && eof() == limit && info(t).first_failure);
        CHECK(set(8) >= 0 && write(9, 0) < 0 && eof() == limit);
    }
    CHECK(c->close(f) >= 0 && !info(t).attachments);
    barred(t);
    cleanup(t);
}

void
failed_open(os_txn_t *t, hid_t p, os_result_t expected)
{
    hid_t f = 0;
    CHECK(os_open(t, p, &f) == expected && f == H5I_INVALID_HID);
    CHECK(info(t).state == OS_FAILED && info(t).veto);
    auto calls = count("H5Fopen");
    CHECK(os_open(t, p, &f) == OS_INVALID && count("H5Fopen") == calls);
    CHECK(H5Pclose(p) >= 0);
    barred(t);
}

void
invalid_image(const fixture_t &s, string_view test)
{
    auto mode = test.ends_with("commit") ? OS_COMMIT : test.ends_with("update") ? OS_UPDATE : OS_BRANCH;
    auto t    = s.begin(mode);
    failed_open(t, fapl(t), s.length ? OS_ERROR : OS_REFUSED);
    CHECK(!info(t).owns_file && !info(t).attachments && !count("write"));
    if (!s.length)
        CHECK(!count("H5Fopen") && !count("open") && !count("close"));
    else {
        CHECK(count("H5Fopen") == 1 && last("H5Fopen").result < 0);
        CHECK(last("open").result == 0 && last("get_eof").address == s.length);
        CHECK(last("read").result == 0 && count("close") == 1);
    }
    cleanup(t);
    CHECK(traffic() == traffic_t{});
}

void
lists(const fixture_t &s)
{
    auto a = s.begin(OS_BRANCH), b = s.begin(OS_COMMIT);
    CHECK(info(a).serial < info(b).serial);
    auto p = fapl(a), copy = H5Pcopy(p);
    CHECK(copy >= 0 && info(a).borrows == 2);
    CHECK(H5Pset_fapl_objstore(copy, b) >= 0 && info(a).borrows == 1 && info(b).borrows == 1);
    CHECK(H5Pset_fapl_sec2(copy) >= 0 && !info(b).borrows && H5Pclose(copy) >= 0);
    hid_t fa;
    CHECK(os_open(a, p, &fa) == OS_OK && H5Pclose(p) >= 0);
    auto fb = open_file(b);
    CHECK(fa != fb && H5Fget_obj_count(fa, H5F_OBJ_FILE) == 1);
    auto [c, x] = nt::callbacks(a);
    auto y      = nt::callbacks(b).file;
    CHECK(x && y && c->cmp(x, x) == 0 && c->cmp(x, y) < 0 && c->cmp(y, x) > 0);
    auto held = H5Fget_access_plist(fa);
    CHECK(held >= 0 && count("fapl_get"));
    CHECK(os_close(a) == OS_OK && info(a).borrows == 1 && !info(a).attachments && !info(a).owns_file);
    barred(a);
    CHECK(os_abort(a) == OS_OK && os_free(&a) == OS_BUSY && a);
    CHECK(H5Pclose(held) >= 0 && !info(a).borrows && os_free(&a) == OS_OK);
    CHECK(os_close(b) == OS_OK && !info(b).borrows);
    barred(b);
    cleanup(b);
    CHECK(count("fapl_free") == count("fapl_get") + count("fapl_copy"));
    CHECK(traffic() == traffic_t{});
}

void
defaults(const fixture_t &s)
{
    auto               t        = s.begin();
    auto               p        = H5P_FILE_ACCESS_DEFAULT;
    auto               original = H5Pget_driver(p);
    H5F_close_degree_t before, after;
    CHECK(original >= 0 && H5Pget_fclose_degree(p, &before) >= 0);
    CHECK(H5Pset_fapl_objstore(H5P_DEFAULT, t) < 0 && H5Pset_fapl_objstore(p, t) < 0);
    CHECK(!info(t).borrows && !count("fapl_copy") && H5Pget_driver(p) == original);
    CHECK(H5Pget_fclose_degree(p, &after) >= 0 && after == before);
    open_file(t);
    CHECK(os_close(t) == OS_OK);
    cleanup(t);
}

void
reinit(const fixture_t &s)
{
    auto exercise = [&](bool control) {
        trace().dichotomy = control;
        auto t            = s.begin(OS_BRANCH);
        open_file(t);
        auto f = nt::callbacks(t).file;
        CHECK(f && f->cls && f->cls->value == (control ? 515 : 514));
        auto cls = *f->cls;
        CHECK(os_close(t) == OS_OK);
        cleanup(t);
        return cls;
    };
    auto other = exercise(false);
    exercise(true);
    CHECK(H5close() >= 0 && H5open() >= 0 && H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr) >= 0);
    // Occupy the old registration slots with valid but unrelated classes.
    other.terminate = nullptr;
    other.value     = 516;
    other.name      = "reinit_first";
    auto first      = H5FDregister(&other);
    other.value     = 517;
    other.name      = "reinit_second";
    auto second     = H5FDregister(&other);
    CHECK(first >= 0 && second >= 0);
    exercise(false);
    exercise(true);
    CHECK(H5FDunregister(first) >= 0 && H5FDunregister(second) >= 0);
}

void
admission(const fixture_t &s)
{
    auto t = s.begin();
    auto p = fapl(t);
    for (auto flags : {H5F_ACC_EXCL, H5F_ACC_TRUNC}) {
        auto start = trace().events.size();
        CHECK(H5Fcreate("logical.h5", flags, H5P_DEFAULT, p) < 0);
        bool stripped = false, full = false;
        for (size_t j = start; j < trace().events.size(); ++j) {
            const auto &e = trace().events[j];
            if (e.op != "open")
                continue;
            CHECK(e.serial == info(t).serial && e.result < 0 && !e.after.attachments);
            stripped |= e.flags == H5F_ACC_RDWR;
            full |= e.flags == (H5F_ACC_RDWR | H5F_ACC_CREAT | flags);
        }
        CHECK(stripped && full);
    }
    for (auto flags : {H5F_ACC_RDONLY, H5F_ACC_RDWR, H5F_ACC_SWMR_READ, H5F_ACC_RDWR | H5F_ACC_SWMR_WRITE}) {
        auto calls = count("open");
        CHECK(H5Fopen("logical.h5", flags, p) < 0 && count("open") > calls);
        CHECK(last("open").flags == flags && last("open").result < 0);
    }
    CHECK(H5Fopen("other.h5", H5F_ACC_RDWR, p) < 0 && last("open").name == "other.h5");
    CHECK(!H5FDopen("logical.h5", H5F_ACC_RDWR, p, 1024));
    CHECK(info(t).state == OS_READY && !info(t).veto && !info(t).attachments && info(t).pin == s.pin);
    CHECK(!count("write") && !count("set_eoa") && traffic() == traffic_t{});
    hid_t f, second;
    CHECK(os_open(t, p, &f) == OS_OK && os_open(t, p, &second) == OS_INVALID);
    CHECK(second == H5I_INVALID_HID && H5Fopen("logical.h5", H5F_ACC_RDWR, p) < 0);
    auto [c, file] = nt::callbacks(t);
    CHECK(file && !c->open("logical.h5", 0x80000000u, p, c->maxaddr));
    CHECK(info(t).attachments == 1 && H5Pclose(p) >= 0 && os_close(t) == OS_OK);
    CHECK(os_decide(t, 1) == OS_OK && info(t).state == OS_ELIGIBLE);
    cleanup(t);
}

void
blocked(const fixture_t &s, string_view test)
{
    auto  t     = s.begin();
    auto  f     = open_file(t);
    bool  group = test == "n6_group", reopen = test == "n6_reopen";
    hid_t extra = f;
    if (group)
        extra = H5Gopen2(f, "/", H5P_DEFAULT);
    else if (reopen)
        extra = H5Freopen(f);
    else if (test == "n6_ref")
        CHECK(H5Iinc_ref(f) == 2);
    else {
        CHECK(test == "n6_file_id");
        extra = H5Iget_file_id(f);
        CHECK(extra == f);
    }
    CHECK(extra >= 0 && H5Iget_ref(f) == (group || reopen ? 1 : 2));
    CHECK(H5Fget_obj_count(f, H5F_OBJ_FILE) == (reopen ? 2 : 1));
    CHECK(H5Fget_obj_count(f, H5F_OBJ_ALL) == (group || reopen ? 2 : 1));
    CHECK(os_close(t) == OS_BUSY && info(t).state == OS_FAILED && info(t).veto);
    CHECK(info(t).owns_file && info(t).attachments == 1 && H5Iis_valid(f) > 0);
    barred(t);
    CHECK(os_abort(t) == OS_BUSY && os_release(t) == OS_BUSY && !count("close"));
    CHECK(count("H5Fclose") == size_t(group));
    if (group) {
        CHECK(last("H5Fclose").result < 0 && H5Gclose(extra) >= 0);
    }
    else if (reopen)
        CHECK(H5Fclose(extra) >= 0);
    else
        CHECK(H5Idec_ref(extra) == 1);
    CHECK(info(t).attachments == 1 && !count("close") && os_close(t) == OS_INVALID);
    barred(t);
    cleanup(t);
    CHECK(count("H5Fclose") == 1 + size_t(group) && last("H5Fclose").result >= 0 && count("close") == 1);
}

void
intent(const fixture_t &s, string_view test)
{
    auto t = s.begin();
    if (test == "n6_intent_open") {
        trace().fault = fault_t::intent;
        failed_open(t, fapl(t), OS_ERROR);
        CHECK(last("H5Fopen").result == 0 && last("H5Fget_intent").result < 0);
    }
    else {
        auto     f = open_file(t);
        unsigned flags;
        CHECK(H5Fget_intent(f, &flags) >= 0 && flags == H5F_ACC_RDWR);
        if (test == "n6_swmr") {
            CHECK(H5Fget_obj_count(f, H5F_OBJ_ALL) == 1 && H5Fstart_swmr_write(f) >= 0);
            CHECK(H5Fget_intent(f, &flags) >= 0 && flags == (H5F_ACC_RDWR | H5F_ACC_SWMR_WRITE));
        }
        else
            trace().fault = fault_t::intent;
        CHECK(os_close(t) == OS_ERROR && count("H5Fget_intent") == 2);
        const auto &e = last("H5Fget_intent");
        CHECK(test == "n6_swmr" ? e.result >= 0 && e.flags == flags : e.result < 0);
    }
    auto i = info(t);
    CHECK(i.state == OS_FAILED && i.veto && !i.first_failure && i.owns_file && i.attachments == 1);
    CHECK(!count("H5Fclose") && !count("close"));
    barred(t);
    cleanup(t);
    CHECK(count("H5Fclose") == 1 && last("H5Fclose").result >= 0 && count("close") == 1);
}
} // namespace

void
lifetime(const fixture_t &s, string_view test)
{
    if (test == "n5_reader" || test == "n5_bounds")
        bounds(s, test == "n5_reader");
    else if (test.starts_with("n5_short") || test.starts_with("n6_zero"))
        invalid_image(s, test);
    else if (test == "n6_fapl")
        lists(s);
    else if (test == "n6_admission")
        admission(s);
    else if (test == "n6_defaults")
        defaults(s);
    else if (test == "n6_reinit")
        reinit(s);
    else if (test == "n6_alignment") {
        for (auto property : {"align", "threshold"}) {
            auto t = s.begin();
            auto p = fapl(t);
            CHECK(H5Premove(p, property) >= 0);
            failed_open(t, p, OS_INVALID);
            CHECK(!count("H5Fopen") && !count("open") && !info(t).attachments && !info(t).borrows);
            cleanup(t);
        }
    }
    else if (test.starts_with("n6_armed_")) {
        auto t        = s.begin();
        bool name     = test.ends_with("name");
        trace().fault = name ? fault_t::wrong_name : fault_t::wrong_mode;
        failed_open(t, fapl(t), OS_ERROR);
        const auto &e = last("open");
        CHECK(e.before.state == OS_OPENING && e.result < 0 && !e.after.attachments && !count("close"));
        CHECK(e.name == (name ? "other.h5" : "logical.h5") &&
              e.flags == (name ? H5F_ACC_RDWR : H5F_ACC_RDONLY));
        CHECK(!count("read") && !count("write") && !info(t).owns_file);
        cleanup(t);
    }
    else if (test == "n6_degree") {
        for (auto degree : {H5F_CLOSE_WEAK, H5F_CLOSE_STRONG, H5F_CLOSE_DEFAULT}) {
            auto t = s.begin();
            auto p = fapl(t);
            CHECK(H5Pset_fclose_degree(p, degree) >= 0);
            failed_open(t, p, OS_INVALID);
            cleanup(t);
        }
        CHECK(!count("H5Fopen") && !count("open"));
    }
    else if (test == "n6_binding") {
        auto a = s.begin(), b = s.begin();
        failed_open(a, fapl(b), OS_INVALID);
        cleanup(a);
        auto p = H5Pcreate(H5P_FILE_ACCESS);
        CHECK(H5Pset_fapl_sec2(p) >= 0);
        failed_open(b, p, OS_INVALID);
        cleanup(b);
        CHECK(!count("H5Fopen"));
    }
    else if (test == "n6_swmr" || test.starts_with("n6_intent"))
        intent(s, test);
    else if (test.ends_with("veto")) {
        auto t = s.begin(test == "n6_veto" ? OS_UPDATE : OS_FORK);
        if (test == "n6_veto") {
            open_file(t);
            CHECK(os_close(t) == OS_OK);
        }
        CHECK(os_decide(t, 1) == OS_OK && info(t).state == OS_ELIGIBLE);
        CHECK(os_decide(t, 0) == OS_OK && info(t).state == OS_FAILED && info(t).veto);
        barred(t);
        cleanup(t);
    }
    else
        blocked(s, test);
}
} // namespace gates
