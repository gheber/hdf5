#pragma once

// M8.6: end-to-end native VFD update and reader isolation over os_store_open_s3_slots on loopback.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "objstore_vfd.h"
#include "s3_publish_fixture.hpp"
#include "s3_ref_emulator.hpp"
#include "s3_slot_restart.hpp"

namespace slot_native {
using namespace objstore;
using namespace objstore_test;
using server_t = s3_ref_emulator_t;
using run_t    = m7_s3::live_write_config_t;

struct quiet_hdf5_t {
    H5E_auto2_t handler = nullptr;
    void       *client  = nullptr;

    quiet_hdf5_t()
    {
        CHECK(H5Eget_auto2(H5E_DEFAULT, &handler, &client) >= 0);
        CHECK(H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr) >= 0);
    }
    quiet_hdf5_t(const quiet_hdf5_t &)            = delete;
    quiet_hdf5_t &operator=(const quiet_hdf5_t &) = delete;
    ~quiet_hdf5_t()
    {
        (void)H5Eset_auto2(H5E_DEFAULT, handler, client);
    }
};

inline os_s3_slot_config_t
make_config(const run_t &run, const char *lineage_id, const char *journal_dir)
{
    os_s3_slot_config_t cfg{};
    cfg.bucket        = run.bucket.c_str();
    cfg.region        = run.region.c_str();
    cfg.prefix        = run.prefix.c_str();
    cfg.lineage_id    = lineage_id;
    cfg.journal_dir   = journal_dir;
    cfg.loopback_port = run.loopback_port;
    cfg.max_requests  = run.max_requests;
    cfg.max_retries   = run.max_retries;
    cfg.timeout_ms    = run.timeout_ms;
    return cfg;
}

inline std::size_t
log_cursor(server_t &server)
{
    std::lock_guard lock(server.mu);
    return server.log.size();
}

inline std::vector<server_t::observed_t>
slice_log(server_t &server, std::size_t from)
{
    std::lock_guard lock(server.mu);
    CHECK(from <= server.log.size());
    return {server.log.begin() + static_cast<std::ptrdiff_t>(from), server.log.end()};
}

inline bool
has_object(server_t &server, const std::string &key)
{
    std::lock_guard lock(server.mu);
    return server.objects.contains(key);
}

inline std::size_t
count_puts(const std::vector<server_t::observed_t> &entries, std::string_view prefix = {})
{
    return static_cast<std::size_t>(std::ranges::count_if(entries, [&](const auto &r) {
        return r.method == "PUT" && (prefix.empty() || std::string_view(r.key).starts_with(prefix));
    }));
}

inline hid_t
open_native_file(os_txn_t *txn)
{
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    hid_t file = H5I_INVALID_HID;
    CHECK(fapl >= 0 && H5Pset_fapl_objstore(fapl, txn) >= 0);
    CHECK(os_open(txn, fapl, &file) == OS_OK && file >= 0);
    CHECK(H5Pclose(fapl) >= 0);
    return file;
}

inline void
write_hyperslab(hid_t file, int replacement)
{
    values_t values{};
    values.fill(replacement);
    hid_t dset  = H5Dopen2(file, "values", H5P_DEFAULT);
    hid_t space = H5Screate_simple(1, &count, nullptr);
    hid_t mem   = H5Screate_simple(1, &changed, nullptr);
    CHECK(dset >= 0 && space >= 0 && mem >= 0);
    CHECK(H5Sselect_hyperslab(space, H5S_SELECT_SET, &first, nullptr, &changed, nullptr) >= 0);
    CHECK(H5Dwrite(dset, H5T_NATIVE_INT, mem, space, H5P_DEFAULT, values.data()) >= 0);
    CHECK(H5Sclose(mem) >= 0 && H5Sclose(space) >= 0 && H5Dclose(dset) >= 0);
}

inline void
write_metadata_and_dataset(hid_t file, const std::array<int, 4> &tag_values)
{
    constexpr hsize_t tag_len = 4;
    hid_t             grp     = H5Gcreate2(file, "/m86", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    hid_t             space   = H5Screate_simple(1, &tag_len, nullptr);
    CHECK(grp >= 0 && space >= 0);
    hid_t dset = H5Dcreate2(grp, "tag", H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    CHECK(dset >= 0);
    CHECK(H5Dwrite(dset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, tag_values.data()) >= 0);
    CHECK(H5Dclose(dset) >= 0 && H5Sclose(space) >= 0 && H5Gclose(grp) >= 0);
}

inline void
verify_snapshot(hid_t file, bool updated, int visible_replacement, const std::array<int, 4> &expected_tag)
{
    values_t values{};
    hid_t    dset  = H5Dopen2(file, "values", H5P_DEFAULT);
    hid_t    space = H5Screate_simple(1, &count, nullptr);
    CHECK(dset >= 0 && space >= 0);
    CHECK(H5Dread(dset, H5T_NATIVE_INT, space, H5S_ALL, H5P_DEFAULT, values.data()) >= 0);
    CHECK(H5Sclose(space) >= 0 && H5Dclose(dset) >= 0);
    for (std::size_t i = 0; i < count; ++i) {
        const int want = (updated && i >= first && i < first + changed) ? visible_replacement : int(i) + 1;
        CHECK(values[i] == want);
    }
    const htri_t has_group = H5Lexists(file, "/m86", H5P_DEFAULT);
    CHECK(updated ? has_group > 0 : has_group == 0);
    if (updated) {
        std::array<int, 4> actual_tag{};
        hid_t              tag = H5Dopen2(file, "/m86/tag", H5P_DEFAULT);
        CHECK(tag >= 0);
        CHECK(H5Dread(tag, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, actual_tag.data()) >= 0);
        CHECK(H5Dclose(tag) >= 0 && actual_tag == expected_tag);
    }
}

inline void
commit_budget(server_t &server, os_s3_slot_config_t cfg, const std::string &base)
{
    const auto key = server.run_prefix + "lineage/commits/" + base;
    // Two admission GETs leave room for the commit HEAD alone, or for HEAD and GET.
    for (unsigned budget : {3u, 4u}) {
        const auto  mark  = log_cursor(server);
        os_store_t *store = nullptr;
        cfg.max_requests  = budget;
        CHECK(os_store_open_s3_slots(&cfg, &store) == OS_OK && store);
        os_txn_t  *txn = nullptr;
        const auto rc  = os_begin(store, OS_COMMIT, base.c_str(), nullptr, "native.h5", 1, &txn);
        if (budget == 3)
            CHECK(rc == OS_ERROR && !txn);
        else {
            CHECK(rc == OS_OK && txn);
            CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK);
        }
        // No budget remains even for a slot probe on this handle.
        CHECK(os_begin(store, OS_BRANCH, "main", nullptr, "native.h5", 1, &txn) == OS_ERROR && !txn);
        const auto tr = slice_log(server, mark);
        CHECK(tr.size() == budget);
        CHECK(tr[0].method == "GET" && tr[0].key == server.run_prefix + "_contract");
        CHECK(tr[1].method == "GET" && tr[1].key == server.run_prefix + "_reserved");
        CHECK(tr[2].method == "HEAD" && tr[2].key == key && tr[2].status == 200);
        if (budget == 4)
            CHECK(tr[3].method == "GET" && tr[3].key == key && tr[3].status == 200);
        CHECK(os_store_free(&store) == OS_OK);
    }
}

inline void
damaged_recovery(server_t &server, os_store_t &store, const std::string &slot)
{
    auto *txn = closed_file(store, "main", true, true, -87);
    CHECK(os_decide(txn, 1) == OS_OK);
    server.fault_next(server_t::fault_t::drop_before_apply, slot);
    const auto mark = log_cursor(server);
    CHECK(os_publish(txn) == OS_UNKNOWN && !has_object(server, slot));
    const auto sent = slice_log(server, mark);
    CHECK(count_puts(sent, slot) == 1 && sent.back().key == slot && sent.back().method == "PUT" &&
          !sent.back().applied && sent.back().status == 0);

    // Keep the predecessor and target commit valid. Damage only a journaled pack, not its size.
    os_info_t info{};
    CHECK(os_info(txn, &info) == OS_OK && info.state == OS_UNRESOLVED);
    const auto intent = store.journal->load(parse_hex32(info.operation).value()).value();
    const auto pack   = std::ranges::find_if(intent.staged, [](const auto &obj) {
        return obj.kind == immutable_kind_t::pack;
    });
    CHECK(pack != intent.staged.end());
    const auto key = server.run_prefix + "lineage/packs/" + format_hex64(pack->id);
    auto flip_byte = [&] {
        std::lock_guard lock(server.mu);
        auto           &body = server.objects.at(key).body;
        CHECK(!body.empty());
        body.back() ^= 1;
    };
    flip_byte();
    const auto    recovery_mark = log_cursor(server);
    os_recovery_t proof{};
    CHECK(os_reconcile(txn, 8, &proof) == OS_UNKNOWN && proof.outcome == OS_PROOF_UNKNOWN &&
          !proof.retryable && !proof.attempted);
    CHECK(os_retry_exact(txn, &proof) == OS_UNKNOWN && proof.outcome == OS_PROOF_UNKNOWN &&
          !proof.attempted);
    CHECK(os_info(txn, &info) == OS_OK && info.state == OS_UNRESOLVED);
    const auto refused = slice_log(server, recovery_mark);
    CHECK(count_puts(refused) == 0 && !has_object(server, slot));
    CHECK(std::ranges::any_of(refused, [&](const auto &r) { return r.key == key && r.method == "GET"; }));

    // Restore the emulator bytes: the very same intent can now be retried.
    flip_byte();
    CHECK(os_reconcile(txn, 8, &proof) == OS_UNKNOWN && proof.retryable);
    CHECK(os_retry_exact(txn, &proof) == OS_OK && proof.attempted && proof.outcome == OS_PROOF_OK);
    const auto retry = slice_log(server, recovery_mark);
    CHECK(count_puts(retry) == 1 && retry.back().key == slot && retry.back().applied &&
          retry.back().body == sent.back().body);
    CHECK(os_free(&txn) == OS_OK);
}

inline void
exercise(server_t &server, const run_t &run)
{
    namespace fs              = std::filesystem;
    const auto identity       = format_hex32(mint_id128().value());
    const auto other_identity = format_hex32(mint_id128().value());
    CHECK(identity != other_identity);

    const auto refusal_jdir = slot_restart::journal_dir();
    const auto root         = server.run_prefix;
    const auto slots_prefix = root + "lineage/slots/";
    const auto slots_main   = slots_prefix + "main/";

    // 1. Pre-wire refusals: null pointers, port 0 (dummy config, never live S3), out-of-range port,
    //    zero budgets, and missing fields must fail without touching the server.
    {
        os_store_t *out = nullptr;
        CHECK(os_store_open_s3_slots(nullptr, &out) == OS_INVALID && !out);

        os_s3_slot_config_t dummy_zero_port{};
        dummy_zero_port.bucket        = "dummy-offline-bucket";
        dummy_zero_port.region        = "us-east-1";
        dummy_zero_port.prefix        = run.prefix.c_str();
        dummy_zero_port.lineage_id    = identity.c_str();
        dummy_zero_port.journal_dir   = refusal_jdir.c_str();
        dummy_zero_port.loopback_port = 0;
        dummy_zero_port.max_requests  = run.max_requests;
        dummy_zero_port.max_retries   = run.max_retries;
        dummy_zero_port.timeout_ms    = run.timeout_ms;
        CHECK(os_store_open_s3_slots(&dummy_zero_port, nullptr) == OS_INVALID);
        CHECK(os_store_open_s3_slots(&dummy_zero_port, &out) != OS_OK && !out);

        auto port_high          = make_config(run, identity.c_str(), refusal_jdir.c_str());
        port_high.loopback_port = 65536;
        CHECK(os_store_open_s3_slots(&port_high, &out) != OS_OK && !out);

        auto zero_req         = make_config(run, identity.c_str(), refusal_jdir.c_str());
        zero_req.max_requests = 0;
        CHECK(os_store_open_s3_slots(&zero_req, &out) != OS_OK && !out);

        auto zero_ms       = make_config(run, identity.c_str(), refusal_jdir.c_str());
        zero_ms.timeout_ms = 0;
        CHECK(os_store_open_s3_slots(&zero_ms, &out) != OS_OK && !out);

        for (const char *bad_str : {static_cast<const char *>(nullptr), ""}) {
            auto bad_bucket   = make_config(run, identity.c_str(), refusal_jdir.c_str());
            bad_bucket.bucket = bad_str;
            CHECK(os_store_open_s3_slots(&bad_bucket, &out) != OS_OK && !out);

            auto bad_region   = make_config(run, identity.c_str(), refusal_jdir.c_str());
            bad_region.region = bad_str;
            CHECK(os_store_open_s3_slots(&bad_region, &out) != OS_OK && !out);

            auto bad_prefix   = make_config(run, identity.c_str(), refusal_jdir.c_str());
            bad_prefix.prefix = bad_str;
            CHECK(os_store_open_s3_slots(&bad_prefix, &out) != OS_OK && !out);

            auto bad_id       = make_config(run, bad_str, refusal_jdir.c_str());
            CHECK(os_store_open_s3_slots(&bad_id, &out) != OS_OK && !out);

            auto bad_jdir     = make_config(run, identity.c_str(), bad_str);
            CHECK(os_store_open_s3_slots(&bad_jdir, &out) != OS_OK && !out);
        }

        CHECK(log_cursor(server) == 0);
    }

    // 2. Attach-only enforcement: an unprovisioned prefix must be refused without creating _reserved.
    {
        os_store_t *out     = nullptr;
        const auto  mark    = log_cursor(server);
        auto        unprov  = make_config(run, identity.c_str(), refusal_jdir.c_str());
        CHECK(os_store_open_s3_slots(&unprov, &out) != OS_OK && !out);
        const auto tr = slice_log(server, mark);
        CHECK(count_puts(tr) == 0 && !has_object(server, root + "_reserved"));
    }

    // Seed the existing branch "main" using the existing provision helper (slot 1: genesis, slot 2: base).
    std::string base;
    {
        const auto setup_dir = slot_restart::journal_dir();
        base                 = slot_restart::provision(run, identity, setup_dir.c_str());
        CHECK(::rmdir(setup_dir.c_str()) == 0);
    }
    CHECK(has_object(server, slots_main + "1") && has_object(server, slots_main + "2") &&
          !has_object(server, slots_main + "3"));

    // 3. Post-provision refusals: wrong identity, invalid contract, and invalid or locked journal.
    {
        os_store_t *out = nullptr;
        for (const char *bad_hex :
             {"00000000000000000000000000000000", "abcd", "not-a-32-digit-hex-lineage-ident"}) {
            auto bad_id = make_config(run, bad_hex, refusal_jdir.c_str());
            CHECK(os_store_open_s3_slots(&bad_id, &out) != OS_OK && !out);
        }
        const auto mark_id  = log_cursor(server);
        auto       wrong_id = make_config(run, other_identity.c_str(), refusal_jdir.c_str());
        CHECK(os_store_open_s3_slots(&wrong_id, &out) != OS_OK && !out);
        CHECK(count_puts(slice_log(server, mark_id)) == 0);

        const auto valid_contract = server.slot_contract;
        for (const auto &bad_contract :
             {std::string{}, std::string("unknown"),
              std::string(valid_contract).replace(valid_contract.find("retained"), 8, "erasable"),
              std::string(valid_contract).replace(valid_contract.find("no-lifecycle"), 12, "on-lifecycle"),
              std::string(valid_contract).replace(valid_contract.find("us-east-1"), 9, "us-west-2")}) {
            {
                std::lock_guard lock(server.mu);
                server.slot_contract = bad_contract;
            }
            const auto mark_c = log_cursor(server);
            auto       cfg_c  = make_config(run, identity.c_str(), refusal_jdir.c_str());
            CHECK(os_store_open_s3_slots(&cfg_c, &out) != OS_OK && !out);
            {
                std::lock_guard lock(server.mu);
                server.slot_contract = valid_contract;
            }
            const auto tr_c = slice_log(server, mark_c);
            CHECK(tr_c.size() == 1 && tr_c.front().method == "GET" &&
                  tr_c.front().key == root + "_contract");
        }

        auto wrong_region   = make_config(run, identity.c_str(), refusal_jdir.c_str());
        wrong_region.region = "us-west-2";
        CHECK(os_store_open_s3_slots(&wrong_region, &out) != OS_OK && !out);

        // Missing journal directory, regular file, and group/world-accessible journal directory.
        const auto missing_jdir = (fs::path(refusal_jdir) / "absent").string();
        auto       cfg_missing  = make_config(run, identity.c_str(), missing_jdir.c_str());
        CHECK(os_store_open_s3_slots(&cfg_missing, &out) != OS_OK && !out);

        const auto file_jpath = (fs::path(refusal_jdir) / "not_a_dir").string();
        {
            FILE *fp = std::fopen(file_jpath.c_str(), "wb");
            CHECK(fp && std::fclose(fp) == 0);
        }
        auto cfg_file = make_config(run, identity.c_str(), file_jpath.c_str());
        CHECK(os_store_open_s3_slots(&cfg_file, &out) != OS_OK && !out);
        CHECK(fs::remove(file_jpath));

        const auto shared_jdir = slot_restart::journal_dir();
        CHECK(::chmod(shared_jdir.c_str(), 0755) == 0);
        auto cfg_shared = make_config(run, identity.c_str(), shared_jdir.c_str());
        CHECK(os_store_open_s3_slots(&cfg_shared, &out) != OS_OK && !out);
        CHECK(::chmod(shared_jdir.c_str(), 0700) == 0 && ::rmdir(shared_jdir.c_str()) == 0);

        // Auto-bound journal holds the exclusive directory lock until os_store_free and rejects re-binding.
        os_store_t *held     = nullptr;
        auto        cfg_held = make_config(run, identity.c_str(), refusal_jdir.c_str());
        CHECK(os_store_open_s3_slots(&cfg_held, &held) == OS_OK && held);
        const auto extra_jdir = slot_restart::journal_dir();
        CHECK(os_store_bind_journal(held, extra_jdir.c_str(), "ns", identity.c_str()) != OS_OK);
        CHECK(::rmdir(extra_jdir.c_str()) == 0);
        CHECK(os_store_open_s3_slots(&cfg_held, &out) != OS_OK && !out);
        CHECK(os_store_free(&held) == OS_OK && !held);
    }

    commit_budget(server, make_config(run, identity.c_str(), refusal_jdir.c_str()), base);

    // 4. Checked close with an outstanding HDF5 child handle vetoes the transaction and prevents publication.
    {
        os_store_t *store = nullptr;
        auto        cfg   = make_config(run, identity.c_str(), refusal_jdir.c_str());
        CHECK(os_store_open_s3_slots(&cfg, &store) == OS_OK && store);

        os_txn_t *txn = nullptr;
        CHECK(os_begin(store, OS_UPDATE, "main", nullptr, "native.h5", 1, &txn) == OS_OK && txn);
        hid_t file  = open_native_file(txn);
        hid_t child = H5Dopen2(file, "values", H5P_DEFAULT);
        CHECK(child >= 0);

        const auto mark = log_cursor(server);
        {
            quiet_hdf5_t quiet;
            CHECK(os_close(txn) == OS_BUSY);
        }
        os_info_t info{};
        CHECK(os_info(txn, &info) == OS_OK && info.state == OS_FAILED && info.veto == 1 && info.owns_file &&
              info.attachments == 1 && H5Iis_valid(file) > 0);
        CHECK(os_decide(txn, 1) == OS_INVALID && os_publish(txn) == OS_REFUSED);
        CHECK(os_abort(txn) == OS_BUSY && os_release(txn) == OS_BUSY && os_free(&txn) == OS_BUSY);

        CHECK(H5Dclose(child) >= 0);
        CHECK(os_close(txn) == OS_INVALID && os_decide(txn, 1) == OS_INVALID &&
              os_publish(txn) == OS_REFUSED);
        CHECK(os_release(txn) == OS_OK);
        CHECK(os_info(txn, &info) == OS_OK && info.state == OS_RELEASED && !info.attachments &&
              !info.owns_file);
        CHECK(os_abort(txn) == OS_OK && os_free(&txn) == OS_OK && !txn);
        CHECK(os_store_free(&store) == OS_OK && !store);
        CHECK(count_puts(slice_log(server, mark)) == 0 && !has_object(server, slots_main + "3") &&
              fs::is_empty(refusal_jdir));
    }

    // 5. Sticky VFD error during HDF5 flush stays latched across later flushes and prevents publication.
    {
        os_store_t *store = nullptr;
        auto        cfg   = make_config(run, identity.c_str(), refusal_jdir.c_str());
        CHECK(os_store_open_s3_slots(&cfg, &store) == OS_OK && store);

        os_txn_t *txn = nullptr;
        CHECK(os_begin(store, OS_UPDATE, "main", nullptr, "native.h5", 1, &txn) == OS_OK && txn);
        hid_t file = open_native_file(txn);
        write_hyperslab(file, -55);

        const auto mark = log_cursor(server);
        server.fault_next(server_t::fault_t::status_503);
        {
            quiet_hdf5_t quiet;
            CHECK(H5Fflush(file, H5F_SCOPE_GLOBAL) < 0);
        }
        os_info_t failed_info{};
        CHECK(os_info(txn, &failed_info) == OS_OK && failed_info.veto == 1 &&
              failed_info.first_failure != 0 && std::string_view(failed_info.callback) == "flush");

        // A subsequent flush on the healthy server cannot clear the sticky failure or qualify publication.
        CHECK(H5Fflush(file, H5F_SCOPE_GLOBAL) >= 0);
        CHECK(os_close(txn) == OS_ERROR);
        os_info_t closed_info{};
        CHECK(os_info(txn, &closed_info) == OS_OK && closed_info.state == OS_FAILED &&
              closed_info.veto == 1 && closed_info.first_failure == failed_info.first_failure &&
              std::string_view(closed_info.callback) == "flush" && !closed_info.attachments &&
              !closed_info.owns_file);
        CHECK(os_decide(txn, 1) == OS_INVALID && os_publish(txn) == OS_REFUSED);
        CHECK(os_release(txn) == OS_OK && os_abort(txn) == OS_OK && os_free(&txn) == OS_OK && !txn);
        CHECK(os_store_free(&store) == OS_OK && !store);

        const auto tr = slice_log(server, mark);
        CHECK(count_puts(tr, slots_prefix) == 0 && !has_object(server, slots_main + "3") &&
              fs::is_empty(refusal_jdir));
    }

    // 6. Native update, pinned old readers, explicit os_publish, server.log dependency verification,
    //    and fresh reader visibility.
    constexpr int                  replacement = -86;
    constexpr std::array<int, 4>   tag_values{8, 6, 2026, -1};
    const auto                     pinned_jdir = slot_restart::journal_dir();
    const auto                     writer_jdir = slot_restart::journal_dir();
    const auto                     fresh_jdir  = slot_restart::journal_dir();

    os_store_t *pinned_store = nullptr;
    auto        pinned_cfg   = make_config(run, identity.c_str(), pinned_jdir.c_str());
    CHECK(os_store_open_s3_slots(&pinned_cfg, &pinned_store) == OS_OK && pinned_store);

    // Pinned reader 1 opens HDF5 and reads before the update; pinned reader 2 pins "main" before
    // the update and opens HDF5 cold only after publication.
    os_txn_t *old_live = nullptr;
    os_txn_t *old_cold = nullptr;
    CHECK(os_begin(pinned_store, OS_BRANCH, "main", nullptr, "native.h5", 1, &old_live) == OS_OK && old_live);
    CHECK(os_begin(pinned_store, OS_BRANCH, "main", nullptr, "native.h5", 1, &old_cold) == OS_OK && old_cold);
    os_info_t old_live_info{}, old_cold_info{};
    CHECK(os_info(old_live, &old_live_info) == OS_OK && std::string_view(old_live_info.pin) == base);
    CHECK(os_info(old_cold, &old_cold_info) == OS_OK && std::string_view(old_cold_info.pin) == base);
    hid_t old_live_file = open_native_file(old_live);
    verify_snapshot(old_live_file, false, 0, tag_values);

    os_store_t *writer_store = nullptr;
    auto        writer_cfg   = make_config(run, identity.c_str(), writer_jdir.c_str());
    CHECK(os_store_open_s3_slots(&writer_cfg, &writer_store) == OS_OK && writer_store);

    os_txn_t *writer = nullptr;
    CHECK(os_begin(writer_store, OS_UPDATE, "main", nullptr, "native.h5", 1, &writer) == OS_OK && writer);
    os_info_t writer_info{};
    CHECK(os_info(writer, &writer_info) == OS_OK && std::string_view(writer_info.pin) == base &&
          writer_info.state == OS_READY);

    const auto update_mark = log_cursor(server);
    hid_t      writer_file = open_native_file(writer);
    write_hyperslab(writer_file, replacement);
    write_metadata_and_dataset(writer_file, tag_values);

    // Flush stages packs only; it must never publish a slot or commit/node objects.
    CHECK(H5Fflush(writer_file, H5F_SCOPE_GLOBAL) >= 0);
    const auto after_flush_mark = log_cursor(server);
    const auto flush_tr         = slice_log(server, update_mark);
    CHECK(count_puts(flush_tr, slots_prefix) == 0 &&
          count_puts(flush_tr, root + "lineage/commits/") == 0 &&
          count_puts(flush_tr, root + "lineage/nodes/") == 0 && !has_object(server, slots_main + "3"));

    // Checked close must never publish a slot either.
    CHECK(os_close(writer) == OS_OK);
    const auto close_tr = slice_log(server, after_flush_mark);
    CHECK(os_info(writer, &writer_info) == OS_OK && writer_info.state == OS_CLOSED && !writer_info.veto &&
          !writer_info.first_failure && !writer_info.attachments && !writer_info.owns_file &&
          writer_info.eoa == writer_info.eof);
    CHECK(count_puts(close_tr, slots_prefix) == 0 &&
          count_puts(close_tr, root + "lineage/commits/") == 0 &&
          count_puts(close_tr, root + "lineage/nodes/") == 0 && !has_object(server, slots_main + "3"));
    CHECK(os_publish(writer) == OS_REFUSED);
    CHECK(os_info(writer, &writer_info) == OS_OK && writer_info.state == OS_CLOSED);

    // A branch reader opened after checked close (before os_publish) still resolves to base.
    {
        os_txn_t *pre_pub_reader = nullptr;
        os_info_t pre_pub_info{};
        CHECK(os_begin(writer_store, OS_BRANCH, "main", nullptr, "native.h5", 1, &pre_pub_reader) == OS_OK &&
              pre_pub_reader);
        CHECK(os_info(pre_pub_reader, &pre_pub_info) == OS_OK && std::string_view(pre_pub_info.pin) == base);
        CHECK(os_abort(pre_pub_reader) == OS_OK && os_free(&pre_pub_reader) == OS_OK && !pre_pub_reader);
    }

    const auto before_decide_mark = log_cursor(server);
    CHECK(os_decide(writer, 1) == OS_OK);
    CHECK(os_info(writer, &writer_info) == OS_OK && writer_info.state == OS_ELIGIBLE);
    CHECK(log_cursor(server) == before_decide_mark && !has_object(server, slots_main + "3"));

    // Explicit os_publish uploads and verifies remaining immutable dependencies, then creates main/3.
    const auto before_publish_mark = log_cursor(server);
    CHECK(os_publish(writer) == OS_OK);
    CHECK(os_info(writer, &writer_info) == OS_OK && writer_info.state == OS_PUBLISHED);
    const std::string published_commit = writer_info.attempted;
    CHECK(published_commit.size() == 64 && published_commit != base &&
          std::string_view(writer_info.operation).size() == 32);
    CHECK(os_publish(writer) == OS_REFUSED);
    CHECK(os_free(&writer) == OS_OK && !writer);
    CHECK(has_object(server, slots_main + "3") && !has_object(server, slots_main + "4"));

    // Inspect server.log across the entire update + publish window:
    // every pack, node, and commit PUT must complete and be verified before the single conditional slot PUT.
    {
        const auto all_tr        = slice_log(server, update_mark);
        const auto publish_offset = before_publish_mark - update_mark;
        const auto packs_prefix   = root + "lineage/packs/";
        const auto nodes_prefix   = root + "lineage/nodes/";
        const auto commits_prefix = root + "lineage/commits/";
        const auto expected_commit_key = commits_prefix + published_commit;
        const auto expected_slot_key   = slots_main + "3";

        std::size_t                           slot_puts    = 0;
        std::size_t                           slot_put_idx = all_tr.size();
        std::map<std::string, std::size_t>    immutable_put_idx;
        std::map<std::string, std::size_t>    immutable_put_bytes;
        std::size_t                           pack_puts = 0, node_puts = 0, commit_puts = 0;

        for (std::size_t i = 0; i < all_tr.size(); ++i) {
            const auto &r = all_tr[i];
            if (r.method != "PUT")
                continue;
            CHECK(r.if_none_match == "*" && r.if_match.empty());
            if (r.key.starts_with(slots_prefix)) {
                ++slot_puts;
                slot_put_idx = i;
                CHECK(r.applied && r.status == 200);
                CHECK(i >= publish_offset && r.key == expected_slot_key &&
                      r.body_bytes == k_ref_encoded_size);
                const auto head = decode_ref(std::as_bytes(std::span(r.body)));
                CHECK(head && format_hex64(head->tip_commit_id) == published_commit);
            }
            else {
                CHECK((r.status == 200 && r.applied) || (r.status == 412 && !r.applied));
                if (r.key.starts_with(packs_prefix))
                    ++pack_puts;
                else if (r.key.starts_with(nodes_prefix))
                    ++node_puts;
                else if (r.key.starts_with(commits_prefix)) {
                    ++commit_puts;
                    CHECK(r.applied && r.status == 200);
                    CHECK(i >= publish_offset && r.key == expected_commit_key);
                }
                else
                    CHECK(false && "unexpected PUT key during native slot update");
                immutable_put_idx.try_emplace(r.key, i);
                immutable_put_bytes[r.key] = r.body_bytes;
            }
        }

        CHECK(slot_puts == 1 && slot_put_idx < all_tr.size());
        CHECK(pack_puts >= 1 && node_puts >= 1 && commit_puts == 1);
        CHECK(immutable_put_idx.contains(expected_commit_key));

        for (const auto &[imm_key, put_idx] : immutable_put_idx) {
            CHECK(put_idx < slot_put_idx);
            bool verified_before_slot = false;
            for (std::size_t j = put_idx + 1; j < slot_put_idx; ++j) {
                const auto &v = all_tr[j];
                if (v.key != imm_key || v.status != 200)
                    continue;
                if (v.method == "GET") {
                    CHECK(v.response_body_bytes == immutable_put_bytes.at(imm_key));
                    verified_before_slot = true;
                }
                else if (v.method == "HEAD") {
                    verified_before_slot = true;
                }
            }
            CHECK(verified_before_slot);
        }

        for (std::size_t j = slot_put_idx + 1; j < all_tr.size(); ++j)
            CHECK(all_tr[j].method != "PUT");
    }

    // Both pinned old readers (already-open file and cold post-publish open) still see the base snapshot.
    verify_snapshot(old_live_file, false, 0, tag_values);
    CHECK(os_close(old_live) == OS_OK && os_abort(old_live) == OS_OK && os_free(&old_live) == OS_OK &&
          !old_live);

    hid_t old_cold_file = open_native_file(old_cold);
    verify_snapshot(old_cold_file, false, 0, tag_values);
    CHECK(os_close(old_cold) == OS_OK && os_abort(old_cold) == OS_OK && os_free(&old_cold) == OS_OK &&
          !old_cold);
    CHECK(os_store_free(&pinned_store) == OS_OK && !pinned_store);

    // A fresh store and fresh OS_BRANCH reader see the newly published commit and data.
    os_store_t *fresh_store = nullptr;
    auto        fresh_cfg   = make_config(run, identity.c_str(), fresh_jdir.c_str());
    CHECK(os_store_open_s3_slots(&fresh_cfg, &fresh_store) == OS_OK && fresh_store);

    os_txn_t *fresh_reader = nullptr;
    os_info_t fresh_info{};
    CHECK(os_begin(fresh_store, OS_BRANCH, "main", nullptr, "native.h5", 1, &fresh_reader) == OS_OK &&
          fresh_reader);
    CHECK(os_info(fresh_reader, &fresh_info) == OS_OK &&
          std::string_view(fresh_info.pin) == published_commit);
    hid_t fresh_file = open_native_file(fresh_reader);
    verify_snapshot(fresh_file, true, replacement, tag_values);
    CHECK(os_close(fresh_reader) == OS_OK);
    CHECK(os_decide(fresh_reader, 1) == OS_INVALID && os_publish(fresh_reader) == OS_REFUSED);
    CHECK(os_abort(fresh_reader) == OS_OK && os_free(&fresh_reader) == OS_OK && !fresh_reader);

    // Exact historical OS_COMMIT read on the same slot store still reads the original base commit.
    os_txn_t *hist_reader = nullptr;
    CHECK(os_begin(fresh_store, OS_COMMIT, base.c_str(), nullptr, "native.h5", 1, &hist_reader) == OS_OK &&
          hist_reader);
    hid_t hist_file = open_native_file(hist_reader);
    verify_snapshot(hist_file, false, 0, tag_values);
    CHECK(os_close(hist_reader) == OS_OK && os_abort(hist_reader) == OS_OK &&
          os_free(&hist_reader) == OS_OK && !hist_reader);

    damaged_recovery(server, *fresh_store, slots_main + "4");
    CHECK(os_store_free(&fresh_store) == OS_OK && !fresh_store);
    CHECK(os_store_free(&writer_store) == OS_OK && !writer_store);

    server.stop();
    CHECK(fs::remove_all(refusal_jdir) >= 1 && fs::remove_all(pinned_jdir) >= 1 &&
          fs::remove_all(writer_jdir) >= 1 && fs::remove_all(fresh_jdir) >= 1);
    std::printf("M8.6 native base=%s published=%s\n", base.c_str(), published_commit.c_str());
}

} // namespace slot_native
