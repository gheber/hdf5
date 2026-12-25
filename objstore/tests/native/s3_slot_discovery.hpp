#pragma once

// M8.5 offline loopback discovery comparison: s3_slot_store_t::get_ref vs get_ref_fast.
#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "s3_ref_emulator.hpp"
#include "s3_slot_store.hpp"

namespace slot_discovery {
using namespace objstore;
using namespace objstore_test;
using server_t = s3_ref_emulator_t;
using access_t = m7_s3::slot_access_t;
using run_t    = m7_s3::live_write_config_t;

inline std::array<std::byte, k_ref_encoded_size>
slot_body(std::uint64_t slot)
{
    ref_head_t head{};
    head.incarnation.fill(0x5a);
    head.generation[8]    = 1;
    head.tip_commit_id[8] = 1;
    for (std::size_t b = 0; b < 8; ++b) {
        const auto byte       = static_cast<std::uint8_t>((slot >> (8 * b)) & 0xffu);
        head.generation[b]    = byte;
        head.tip_commit_id[b] = byte;
    }
    return encode_ref(head).value();
}

inline void
seed_slots(server_t &server, std::string_view branch, std::uint64_t count)
{
    const auto      prefix = server.run_prefix + "lineage/slots/" + std::string(branch) + "/";
    std::lock_guard lock(server.mu);
    for (std::uint64_t i = 1; i <= count; ++i) {
        const auto bytes                           = slot_body(i);
        server.objects[prefix + std::to_string(i)] = {
            std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
            "\"seed-" + std::string(branch) + "-" + std::to_string(i) + "\""};
    }
}

inline std::size_t
log_cursor(server_t &server)
{
    std::lock_guard lock(server.mu);
    return server.log.size();
}

inline std::size_t
count_slot_gets(server_t &server, std::size_t from, std::string_view expected_prefix = {})
{
    std::vector<server_t::observed_t> slice;
    {
        std::lock_guard lock(server.mu);
        CHECK(from <= server.log.size());
        slice.assign(server.log.begin() + static_cast<std::ptrdiff_t>(from), server.log.end());
    }
    for (const auto &r : slice) {
        CHECK(r.method == "GET");
        if (!expected_prefix.empty())
            CHECK(r.key.starts_with(expected_prefix));
    }
    return slice.size();
}

struct measured_t {
    result_t<ref_object_t> res;
    std::size_t            gets = 0;
};

template <class Fn>
inline measured_t
measure_fresh(server_t &server, const run_t &cfg, const std::string &identity, std::string_view branch,
              Fn &&fn, bool check_prefix = true)
{
    // Attach before taking the log cursor so setup and admission traffic are excluded.
    auto reader = s3_slot_store_t::loopback(cfg, access_t::attach, identity);
    CHECK(reader);
    const auto mark = log_cursor(server);
    auto       res  = fn(*reader);
    const auto prefix =
        check_prefix ? (server.run_prefix + "lineage/slots/" + std::string(branch) + "/") : std::string{};
    return {std::move(res), count_slot_gets(server, mark, prefix)};
}

inline void
check_same_outcome(const result_t<ref_object_t> &expected, const result_t<ref_object_t> &actual)
{
    CHECK(expected.has_value() == actual.has_value());
    if (expected) {
        CHECK(actual->version_token == expected->version_token);
        CHECK(std::ranges::equal(actual->body, expected->body));
    }
    else {
        CHECK(actual.error().code == expected.error().code);
    }
}

inline void
exercise(server_t &server, const run_t &run)
{
    const auto identity = format_hex32(mint_id128().value());
    const auto ns       = slot_namespace(run);
    {
        auto provisioned = s3_slot_store_t::loopback(run, access_t::provision, identity);
        CHECK(provisioned);
    }

    // 1. Short and long valid histories (empty, powers of two, and non-power-of-two boundaries).
    struct history_case_t {
        const char   *branch;
        std::uint64_t slots;
    };
    constexpr std::array<history_case_t, 10> histories{{
        {"h0", 0},
        {"h1", 1},
        {"h2", 2},
        {"h3", 3},
        {"h7", 7},
        {"h16", 16},
        {"h64", 64},
        {"h65", 65},
        {"h199", 199},
        {"h512", 512},
    }};
    for (const auto &h : histories)
        seed_slots(server, h.branch, h.slots);

    measured_t  ref_h0{}, ref_h1{}, ref_h16{}, ref_h64{}, ref_h65{}, ref_h199{}, ref_h512{};
    std::size_t fast_64 = 0, fast_65 = 0, fast_199 = 0, fast_512 = 0;

    for (const auto &h : histories) {
        const auto linear =
            measure_fresh(server, run, identity, h.branch, [&](auto &s) { return s.get_ref(h.branch); });
        const auto fast =
            measure_fresh(server, run, identity, h.branch, [&](auto &s) { return s.get_ref_fast(h.branch); });

        CHECK(linear.gets == h.slots + 1);
        if (h.slots == 0) {
            CHECK(!linear.res && linear.res.error().code == errc_t::not_found);
            CHECK(fast.gets == 1);
        }
        else {
            const auto want_body  = slot_body(h.slots);
            const auto want_token = ns + "/lineage/slots/" + h.branch + "/" + std::to_string(h.slots);
            CHECK(linear.res && linear.res->version_token == want_token);
            CHECK(std::ranges::equal(linear.res->body, want_body));
            CHECK(fast.gets >= 2);
        }
        check_same_outcome(linear.res, fast.res);

        if (h.slots == 0 || h.slots == 1 || h.slots == 64 || h.slots == 512) {
            const auto explicit_zero = measure_fresh(server, run, identity, h.branch,
                                                     [&](auto &s) { return s.get_ref_fast(h.branch, 0); });
            check_same_outcome(linear.res, explicit_zero.res);
            CHECK(explicit_zero.gets == fast.gets);
        }

        std::printf("M8.5 history branch=%s slots=%" PRIu64 " get_ref_gets=%zu get_ref_fast_gets=%zu\n",
                    h.branch, h.slots, linear.gets, fast.gets);

        if (h.slots == 0)
            ref_h0 = linear;
        else if (h.slots == 1)
            ref_h1 = linear;
        else if (h.slots == 16)
            ref_h16 = linear;
        else if (h.slots == 64) {
            ref_h64 = linear;
            fast_64 = fast.gets;
        }
        else if (h.slots == 65) {
            ref_h65 = linear;
            fast_65 = fast.gets;
        }
        else if (h.slots == 199) {
            ref_h199 = linear;
            fast_199 = fast.gets;
        }
        else if (h.slots == 512) {
            ref_h512 = linear;
            fast_512 = fast.gets;
        }
    }

    // Sublinear traffic assertions across growing histories.
    CHECK(fast_64 < 32 && fast_64 * 2 < ref_h64.gets);
    CHECK(fast_65 < 32 && fast_65 * 2 < ref_h65.gets);
    CHECK(fast_199 < 38 && fast_199 * 5 < ref_h199.gets);
    CHECK(fast_512 < 45 && fast_512 * 15 < ref_h512.gets);
    CHECK(ref_h512.gets - ref_h64.gets == 448 && fast_512 <= fast_64 + 16);

    // 2. Stale, current, and ahead hints across empty, short, medium, and long histories.
    struct hint_case_t {
        const char       *branch;
        std::uint64_t     slots;
        const char       *kind;
        std::uint64_t     hint;
        const measured_t *baseline;
        std::size_t       max_gets;
    };
    const std::array<hint_case_t, 16> hints{{
        {"h0", 0, "ahead", 1, &ref_h0, 4},
        {"h0", 0, "ahead_far", 64, &ref_h0, 20},
        {"h1", 1, "current", 1, &ref_h1, 4},
        {"h1", 1, "ahead_far", 32, &ref_h1, 18},
        {"h16", 16, "stale", 3, &ref_h16, 16},
        {"h16", 16, "current", 16, &ref_h16, 10},
        {"h16", 16, "ahead", 17, &ref_h16, 12},
        {"h16", 16, "ahead_far", 256, &ref_h16, 28},
        {"h512", 512, "stale_min", 1, &ref_h512, 45},
        {"h512", 512, "stale_early", 37, &ref_h512, 45},
        {"h512", 512, "stale_half", 256, &ref_h512, 45},
        {"h512", 512, "stale_near", 505, &ref_h512, 9},
        {"h512", 512, "stale_prev", 511, &ref_h512, 5},
        {"h512", 512, "current", 512, &ref_h512, 3},
        {"h512", 512, "ahead_next", 513, &ref_h512, 5},
        {"h512", 512, "ahead_far", 4096, &ref_h512, 45},
    }};
    for (const auto &c : hints) {
        const auto fast = measure_fresh(server, run, identity, c.branch,
                                        [&](auto &s) { return s.get_ref_fast(c.branch, c.hint); });
        check_same_outcome(c.baseline->res, fast.res);
        CHECK(fast.gets >= (c.slots == 0 ? 1u : 2u) && fast.gets <= c.max_gets);
        if (c.slots == 512) {
            CHECK(fast.gets * 10 < c.baseline->gets);
            const std::string_view kind(c.kind);
            if (kind == "current")
                CHECK(fast.gets == 3 && fast.gets * 4 < fast_512);
            else if (kind == "stale_near")
                CHECK(fast.gets == 9 && fast.gets * 2 < fast_512);
            else if (kind == "stale_prev" || kind == "ahead_next")
                CHECK(fast.gets * 2 < fast_512);
        }
        std::printf("M8.5 hint branch=%s slots=%" PRIu64 " kind=%s hint=%" PRIu64
                    " get_ref_gets=%zu get_ref_fast_gets=%zu\n",
                    c.branch, c.slots, c.kind, c.hint, c.baseline->gets, fast.gets);
    }

    // Stateful reader progression as new slots appear on the same branch.
    {
        auto live_reader = s3_slot_store_t::loopback(run, access_t::attach, identity);
        CHECK(live_reader);
        const auto prefix = server.run_prefix + "lineage/slots/grow/";

        auto mark       = log_cursor(server);
        auto fast_empty = live_reader->get_ref_fast("grow");
        auto gets_empty = count_slot_gets(server, mark, prefix);
        auto ref_empty =
            measure_fresh(server, run, identity, "grow", [](auto &s) { return s.get_ref("grow"); });
        check_same_outcome(ref_empty.res, fast_empty);

        seed_slots(server, "grow", 1);
        mark          = log_cursor(server);
        auto fast_one = live_reader->get_ref_fast("grow", 0);
        auto gets_one = count_slot_gets(server, mark, prefix);
        auto ref_one =
            measure_fresh(server, run, identity, "grow", [](auto &s) { return s.get_ref("grow"); });
        check_same_outcome(ref_one.res, fast_one);

        seed_slots(server, "grow", 80);
        mark           = log_cursor(server);
        auto fast_grow = live_reader->get_ref_fast("grow", 1);
        auto gets_grow = count_slot_gets(server, mark, prefix);
        auto ref_grow =
            measure_fresh(server, run, identity, "grow", [](auto &s) { return s.get_ref("grow"); });
        check_same_outcome(ref_grow.res, fast_grow);
        CHECK(gets_grow < 32 && gets_grow * 2 < ref_grow.gets);

        mark                 = log_cursor(server);
        auto warm_stale      = live_reader->get_ref_fast("grow", 1);
        auto gets_warm_stale = count_slot_gets(server, mark, prefix);
        check_same_outcome(ref_grow.res, warm_stale);
        CHECK(gets_warm_stale == 3 && gets_warm_stale < gets_grow);

        mark                = log_cursor(server);
        auto warm_none      = live_reader->get_ref_fast("grow", 0);
        auto gets_warm_none = count_slot_gets(server, mark, prefix);
        check_same_outcome(ref_grow.res, warm_none);
        CHECK(gets_warm_none == 3 && gets_warm_none < gets_grow);

        std::printf("M8.5 stateful branch=grow empty_gets=%zu one_gets=%zu advance80_ref_gets=%zu "
                    "advance80_fast_gets=%zu warm80_stale_gets=%zu warm80_none_gets=%zu\n",
                    gets_empty, gets_one, ref_grow.gets, gets_grow, gets_warm_stale, gets_warm_none);

        // Missing previously observed slots on a warm reader must fail closed.
        {
            std::lock_guard lock(server.mu);
            CHECK(server.objects.erase(prefix + "79") == 1);
        }
        auto gap_ref = live_reader->get_ref("grow");
        CHECK(!gap_ref && gap_ref.error().code == errc_t::corrupt);
        for (std::uint64_t hint :
             {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{80}, std::uint64_t{128}}) {
            auto gap_fast = live_reader->get_ref_fast("grow", hint);
            check_same_outcome(gap_ref, gap_fast);
        }

        {
            std::lock_guard lock(server.mu);
            CHECK(server.objects.erase(prefix + "80") == 1);
        }
        auto regressed_ref = live_reader->get_ref("grow");
        CHECK(!regressed_ref && regressed_ref.error().code == errc_t::corrupt);
        for (std::uint64_t hint :
             {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{80}, std::uint64_t{128}}) {
            mark          = log_cursor(server);
            auto reg_fast = live_reader->get_ref_fast("grow", hint);
            auto reg_gets = count_slot_gets(server, mark, prefix);
            check_same_outcome(regressed_ref, reg_fast);
            CHECK(hint > 80 ? reg_gets >= 1 : reg_gets == 1);
        }
    }

    // 3. Malformed absence: non-NoSuchKey 404s, truncated 404s, and 403s must never look absent.
    seed_slots(server, "m5", 5);
    auto set_missing = [&](server_t::missing_t mode) {
        std::lock_guard lock(server.mu);
        server.missing = mode;
    };
    set_missing(server_t::missing_t::aws);
    for (const auto *branch : {"h0", "h1"}) {
        const auto &baseline = std::string_view(branch) == "h0" ? ref_h0 : ref_h1;
        const auto  linear =
            measure_fresh(server, run, identity, branch, [&](auto &s) { return s.get_ref(branch); });
        const auto fast =
            measure_fresh(server, run, identity, branch, [&](auto &s) { return s.get_ref_fast(branch); });
        check_same_outcome(baseline.res, linear.res);
        check_same_outcome(baseline.res, fast.res);
        CHECK(linear.gets == baseline.gets && fast.gets == baseline.gets);
    }
    struct missing_case_t {
        server_t::missing_t mode;
        const char         *name;
    };
    for (const auto &mc : std::array<missing_case_t, 14>{{
             {server_t::missing_t::wrong_prefix, "wrong_prefix"},
             {server_t::missing_t::wrong_key, "wrong_key"},
             {server_t::missing_t::duplicate_code, "duplicate_code"},
             {server_t::missing_t::duplicate_key, "duplicate_key"},
             {server_t::missing_t::mismatched, "mismatched_tag"},
             {server_t::missing_t::bad_text, "invalid_entity"},
             {server_t::missing_t::trailing, "second_error"},
             {server_t::missing_t::delete_marker, "delete_marker"},
             {server_t::missing_t::versioned, "version_id"},
             {server_t::missing_t::tagged, "etag"},
             {server_t::missing_t::malformed, "malformed"},
             {server_t::missing_t::truncated, "truncated"},
             {server_t::missing_t::other, "other_code"},
             {server_t::missing_t::denied, "denied"},
         }}) {
        set_missing(mc.mode);

        const auto empty_ref =
            measure_fresh(server, run, identity, "h0", [](auto &s) { return s.get_ref("h0"); });
        const auto empty_fast =
            measure_fresh(server, run, identity, "h0", [](auto &s) { return s.get_ref_fast("h0", 0); });
        const auto empty_ahd =
            measure_fresh(server, run, identity, "h0", [](auto &s) { return s.get_ref_fast("h0", 8); });
        CHECK(!empty_ref.res && empty_ref.res.error().code == errc_t::io_error);
        check_same_outcome(empty_ref.res, empty_fast.res);
        check_same_outcome(empty_ref.res, empty_ahd.res);
        CHECK(empty_ref.gets >= 1 && empty_fast.gets >= 1 && empty_ahd.gets >= 1);

        const auto pop_ref =
            measure_fresh(server, run, identity, "m5", [](auto &s) { return s.get_ref("m5"); });
        const auto pop_cold =
            measure_fresh(server, run, identity, "m5", [](auto &s) { return s.get_ref_fast("m5", 0); });
        const auto pop_cur =
            measure_fresh(server, run, identity, "m5", [](auto &s) { return s.get_ref_fast("m5", 5); });
        const auto pop_ahead =
            measure_fresh(server, run, identity, "m5", [](auto &s) { return s.get_ref_fast("m5", 16); });
        CHECK(!pop_ref.res && pop_ref.res.error().code == errc_t::io_error);
        check_same_outcome(pop_ref.res, pop_cold.res);
        check_same_outcome(pop_ref.res, pop_cur.res);
        check_same_outcome(pop_ref.res, pop_ahead.res);

        std::printf("M8.5 malformed_absence mode=%s empty_ref_gets=%zu empty_fast_gets=%zu "
                    "pop_ref_gets=%zu pop_fast_cold_gets=%zu pop_fast_cur_gets=%zu pop_fast_ahead_gets=%zu\n",
                    mc.name, empty_ref.gets, empty_fast.gets, pop_ref.gets, pop_cold.gets, pop_cur.gets,
                    pop_ahead.gets);
    }
    set_missing(server_t::missing_t::normal);

    // 4. Invalid probe: bad branch names, corrupt/truncated slot payloads, and persistent 503 probe failures.
    for (std::string_view bad_branch : {"", "../bad", "nested/branch"}) {
        const auto bad_ref = measure_fresh(
            server, run, identity, bad_branch, [&](auto &s) { return s.get_ref(bad_branch); }, false);
        const auto bad_fast0 = measure_fresh(
            server, run, identity, bad_branch, [&](auto &s) { return s.get_ref_fast(bad_branch); }, false);
        const auto bad_fast4 = measure_fresh(
            server, run, identity, bad_branch, [&](auto &s) { return s.get_ref_fast(bad_branch, 4); }, false);
        CHECK(!bad_ref.res && bad_ref.res.error().code == errc_t::invalid_argument);
        check_same_outcome(bad_ref.res, bad_fast0.res);
        check_same_outcome(bad_ref.res, bad_fast4.res);
        CHECK(bad_ref.gets == 0 && bad_fast0.gets == 0 && bad_fast4.gets == 0);
    }

    seed_slots(server, "bad1", 1);
    seed_slots(server, "bad7", 7);
    seed_slots(server, "badlen", 4);
    seed_slots(server, "badall", 8);
    seed_slots(server, "badpred", 8);
    {
        std::lock_guard lock(server.mu);
        server.objects.at(server.run_prefix + "lineage/slots/bad1/1").body.front() ^= 1;
        server.objects.at(server.run_prefix + "lineage/slots/bad7/7").body.back() ^= 1;
        server.objects.at(server.run_prefix + "lineage/slots/badlen/4").body = "short-ref";
        for (std::uint64_t i = 1; i <= 8; ++i)
            server.objects.at(server.run_prefix + "lineage/slots/badall/" + std::to_string(i)).body.front() ^=
                1;
        server.objects.at(server.run_prefix + "lineage/slots/badpred/7").body.back() ^= 1;
    }
    for (const auto &[branch, hint_cur, hint_ahead] :
         std::array<std::tuple<const char *, std::uint64_t, std::uint64_t>, 5>{{
             {"bad1", 1, 8},
             {"bad7", 7, 32},
             {"badlen", 4, 16},
             {"badall", 4, 16},
             {"badpred", 8, 32},
         }}) {
        const auto ref_bad =
            measure_fresh(server, run, identity, branch, [&](auto &s) { return s.get_ref(branch); });
        const auto fast_0 =
            measure_fresh(server, run, identity, branch, [&](auto &s) { return s.get_ref_fast(branch, 0); });
        const auto fast_cur = measure_fresh(server, run, identity, branch,
                                            [&](auto &s) { return s.get_ref_fast(branch, hint_cur); });
        const auto fast_ahd = measure_fresh(server, run, identity, branch,
                                            [&](auto &s) { return s.get_ref_fast(branch, hint_ahead); });
        CHECK(!ref_bad.res && ref_bad.res.error().code == errc_t::corrupt);
        check_same_outcome(ref_bad.res, fast_0.res);
        check_same_outcome(ref_bad.res, fast_cur.res);
        check_same_outcome(ref_bad.res, fast_ahd.res);
        std::printf("M8.5 invalid_probe branch=%s kind=corrupt_body get_ref_gets=%zu "
                    "fast_cold_gets=%zu fast_hint_gets=%zu fast_ahead_gets=%zu\n",
                    branch, ref_bad.gets, fast_0.gets, fast_cur.gets, fast_ahd.gets);
    }

    // Missing or lineage-inconsistent immediate predecessor of an occupied tip must fail closed.
    seed_slots(server, "badgap", 8);
    seed_slots(server, "badgen", 8);
    seed_slots(server, "badinc", 8);
    {
        auto wrong_inc_head = decode_ref(slot_body(7)).value();
        wrong_inc_head.incarnation.fill(0x5b);
        const auto wrong_inc = encode_ref(wrong_inc_head).value();
        const auto dup_gen   = slot_body(8);

        std::lock_guard lock(server.mu);
        CHECK(server.objects.erase(server.run_prefix + "lineage/slots/badgap/7") == 1);
        server.objects.at(server.run_prefix + "lineage/slots/badgen/7")
            .body.assign(reinterpret_cast<const char *>(dup_gen.data()), dup_gen.size());
        server.objects.at(server.run_prefix + "lineage/slots/badinc/7")
            .body.assign(reinterpret_cast<const char *>(wrong_inc.data()), wrong_inc.size());
    }
    for (std::uint64_t hint : {std::uint64_t{0}, std::uint64_t{8}, std::uint64_t{9}}) {
        const auto gap_fast = measure_fresh(server, run, identity, "badgap",
                                            [&](auto &s) { return s.get_ref_fast("badgap", hint); });
        CHECK(!gap_fast.res && gap_fast.res.error().code == errc_t::corrupt);
    }
    for (const char *branch : {"badgen", "badinc"}) {
        for (std::uint64_t hint : {std::uint64_t{0}, std::uint64_t{8}, std::uint64_t{9}, std::uint64_t{32}}) {
            const auto bad_prev = measure_fresh(server, run, identity, branch,
                                                [&](auto &s) { return s.get_ref_fast(branch, hint); });
            CHECK(!bad_prev.res && bad_prev.res.error().code == errc_t::corrupt);
        }
    }

    for (const auto &[label, target_slot] : std::array<std::pair<const char *, const char *>, 2>{{
             {"503_occupied_tip", "7"},
             {"503_absent_probe", "8"},
         }}) {
        const auto key = server.run_prefix + "lineage/slots/h7/" + target_slot;
        server.fault_get_503(30, key);
        const auto ref_503 =
            measure_fresh(server, run, identity, "h7", [](auto &s) { return s.get_ref("h7"); });
        server.fault_get_503(30, key);
        const auto fast_0 =
            measure_fresh(server, run, identity, "h7", [](auto &s) { return s.get_ref_fast("h7", 0); });
        server.fault_get_503(30, key);
        const auto fast_7 =
            measure_fresh(server, run, identity, "h7", [](auto &s) { return s.get_ref_fast("h7", 7); });
        server.fault_get_503(0);
        CHECK(!ref_503.res && ref_503.res.error().code == errc_t::io_error);
        check_same_outcome(ref_503.res, fast_0.res);
        check_same_outcome(ref_503.res, fast_7.res);
        std::printf("M8.5 invalid_probe branch=h7 kind=%s get_ref_gets=%zu fast_cold_gets=%zu "
                    "fast_cur_gets=%zu\n",
                    label, ref_503.gets, fast_0.gets, fast_7.gets);
    }

    // 5. Exhausted request budget: attach uses 2 GETs (_contract + _reserved); remaining budget gates slots.
    {
        // Zero slot budget after attach: fails locally with 0 slot GETs and never reports not_found.
        auto cfg_zero         = run;
        cfg_zero.max_requests = 2;
        const auto z_empty_r =
            measure_fresh(server, cfg_zero, identity, "h0", [](auto &s) { return s.get_ref("h0"); });
        const auto z_empty_f =
            measure_fresh(server, cfg_zero, identity, "h0", [](auto &s) { return s.get_ref_fast("h0", 0); });
        const auto z_pop_r =
            measure_fresh(server, cfg_zero, identity, "h64", [](auto &s) { return s.get_ref("h64"); });
        const auto z_pop_f = measure_fresh(server, cfg_zero, identity, "h64",
                                           [](auto &s) { return s.get_ref_fast("h64", 64); });
        CHECK(!z_empty_r.res && z_empty_r.res.error().code == errc_t::io_error);
        check_same_outcome(z_empty_r.res, z_empty_f.res);
        check_same_outcome(z_empty_r.res, z_pop_r.res);
        check_same_outcome(z_empty_r.res, z_pop_f.res);
        CHECK(z_empty_r.gets == 0 && z_empty_f.gets == 0 && z_pop_r.gets == 0 && z_pop_f.gets == 0);

        // One slot GET after attach: cannot confirm terminal absence even with exact current hint, nor
        // not_found on ahead hint.
        auto cfg_one         = run;
        cfg_one.max_requests = 3;
        const auto o_ref =
            measure_fresh(server, cfg_one, identity, "h64", [](auto &s) { return s.get_ref("h64"); });
        const auto o_cold =
            measure_fresh(server, cfg_one, identity, "h64", [](auto &s) { return s.get_ref_fast("h64", 0); });
        const auto o_cur   = measure_fresh(server, cfg_one, identity, "h64",
                                           [](auto &s) { return s.get_ref_fast("h64", 64); });
        const auto o_ahead = measure_fresh(server, cfg_one, identity, "h64",
                                           [](auto &s) { return s.get_ref_fast("h64", 128); });
        CHECK(!o_ref.res && o_ref.res.error().code == errc_t::io_error);
        check_same_outcome(o_ref.res, o_cold.res);
        check_same_outcome(o_ref.res, o_cur.res);
        check_same_outcome(o_ref.res, o_ahead.res);
        CHECK(o_ref.gets == 1 && o_cold.gets == 1 && o_cur.gets == 1 && o_ahead.gets == 1);

        // One request short of get_ref_fast("h64", 0): cuts on the final discovery probe.
        auto cfg_short         = run;
        cfg_short.max_requests = static_cast<unsigned>(2 + fast_64 - 1);
        const auto s_ref =
            measure_fresh(server, cfg_short, identity, "h64", [](auto &s) { return s.get_ref("h64"); });
        const auto s_fast = measure_fresh(server, cfg_short, identity, "h64",
                                          [](auto &s) { return s.get_ref_fast("h64", 0); });
        CHECK(!s_ref.res && s_ref.res.error().code == errc_t::io_error);
        check_same_outcome(s_ref.res, s_fast.res);
        CHECK(s_ref.gets == fast_64 - 1 && s_fast.gets == fast_64 - 1);

        // Exact sublinear budget for get_ref_fast("h64", 0): get_ref exhausts budget, get_ref_fast succeeds
        // once.
        auto cfg_exact         = run;
        cfg_exact.max_requests = static_cast<unsigned>(2 + fast_64);
        const auto e_ref =
            measure_fresh(server, cfg_exact, identity, "h64", [](auto &s) { return s.get_ref("h64"); });
        CHECK(!e_ref.res && e_ref.res.error().code == errc_t::io_error && e_ref.gets == fast_64);

        auto exact_store = s3_slot_store_t::loopback(cfg_exact, access_t::attach, identity);
        CHECK(exact_store);
        const auto h64_prefix = server.run_prefix + "lineage/slots/h64/";
        auto       mark       = log_cursor(server);
        const auto e_fast     = exact_store->get_ref_fast("h64", 0);
        const auto e_gets     = count_slot_gets(server, mark, h64_prefix);
        check_same_outcome(ref_h64.res, e_fast);
        CHECK(e_gets == fast_64);

        mark                   = log_cursor(server);
        const auto after_spent = exact_store->get_ref_fast("h64", 64);
        const auto spent_gets  = count_slot_gets(server, mark, h64_prefix);
        CHECK(!after_spent && after_spent.error().code == errc_t::io_error && spent_gets == 0);

        std::printf("M8.5 budget branch=h64 zero_gets=%zu one_gets=%zu short_ref_gets=%zu "
                    "short_fast_gets=%zu exact_ref_gets=%zu exact_fast_gets=%zu spent_gets=%zu\n",
                    z_pop_f.gets, o_cur.gets, s_ref.gets, s_fast.gets, e_ref.gets, e_gets, spent_gets);
    }

    server.stop();
}

} // namespace slot_discovery
