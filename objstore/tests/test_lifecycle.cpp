#include "common.hpp"

int
main()
{
    H5Eset_auto2(H5E_DEFAULT, nullptr, nullptr);
    auto  path = tmp_path("lifecycle");
    auto *txn  = objstore_probe_txn_create();
    hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore_probe(fapl, txn) >= 0);

    objstore_probe_trace_clear();
    CHECK(write_basic_file(path.c_str(), fapl) == 0);
    auto t = trace();
    std::fprintf(stderr, "--- create/write/close trace ---\n");
    dump_trace();

    int i_open = find_cb(t, "open"), i_setoea = find_cb(t, "set_eoa"), i_write = find_cb(t, "write");
    int i_flush = find_last_cb(t, "flush"), i_trunc = find_last_cb(t, "truncate"),
        i_close = find_last_cb(t, "close");
    CHECK(i_open >= 0 && i_setoea > i_open && i_write > i_setoea);
    CHECK(i_flush > i_write && i_trunc > i_flush && i_close > i_trunc);
    CHECK(t[i_trunc].closing == 1);

    // OBSERVATION, not a design choice: metadata reaches write() as H5FD_MEM_DEFAULT (the
    // metadata accumulator flushes untyped); only raw data keeps H5FD_MEM_DRAW.
    bool saw_meta = false, saw_draw = false, saw_typed_meta = false;
    for (auto &r : t)
        if (std::string(r.callback) == "write") {
            saw_meta |= r.mem_type == H5FD_MEM_DEFAULT;
            saw_draw |= r.mem_type == H5FD_MEM_DRAW;
            saw_typed_meta |= r.mem_type != H5FD_MEM_DEFAULT && r.mem_type != H5FD_MEM_DRAW;
        }
    CHECK(saw_meta && saw_draw);
    std::fprintf(stderr, "OBSERVATION: write() saw a metadata type other than DEFAULT: %d\n",
                 (int)saw_typed_meta);

    // get_eof must never report EOA: with allocation ahead of writes they differ somewhere.
    bool eof_lt_eoa = false;
    for (auto &r : t) {
        if (std::string(r.callback) != "get_eof")
            continue;
        CHECK(r.addr == r.eof_before); // returned value is the logical EOF field
        eof_lt_eoa |= r.eof_before != r.eoa_before;
    }
    std::fprintf(stderr, "OBSERVATION: get_eof returned a value different from EOA at least once: %d\n",
                 (int)eof_lt_eoa);

    // After the closing truncate the logical EOF equals EOA.
    CHECK(t[i_trunc].eof_after == t[i_trunc].eoa_after);

    objstore_probe_trace_clear();
    CHECK(verify_basic_file(path.c_str(), fapl));
    t = trace();
    CHECK(find_cb(t, "open") >= 0 && count_cb(t, "write") == 0 && count_cb(t, "close") == 1);

    CHECK(objstore_probe_trace_write_jsonl((path + ".jsonl").c_str()) == 0);
    CHECK(::access((path + ".jsonl").c_str(), R_OK) == 0);

    H5Pclose(fapl);
    CHECK(objstore_probe_txn_free(txn) == OBJSTORE_PROBE_OK);
    ::unlink(path.c_str());
    ::unlink((path + ".jsonl").c_str());
    return 0;
}
