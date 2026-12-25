/* workload_child STORE PARENT_HEX JOURNAL
   Use a self-contained local store and a private journal directory outside it.
*/
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>

#include "objstore/local_store.hpp"
#include "objstore/store_io.hpp"
#include "objstore_vfd.h"

namespace {
void
require(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}

struct handle_t {
    hid_t id;
    herr_t (*close_id)(hid_t);
    void
    close()
    {
        require(id >= 0 && close_id(id) >= 0, "HDF5 close failed");
        id = H5I_INVALID_HID;
    }
    ~handle_t()
    {
        if (id >= 0)
            close_id(id);
    }
};

void
edit(os_txn_t *txn)
{
    handle_t fapl{H5Pcreate(H5P_FILE_ACCESS), H5Pclose};
    hid_t    file;
    require(fapl.id >= 0 && H5Pset_fapl_objstore(fapl.id, txn) >= 0 && os_open(txn, fapl.id, &file) == OS_OK,
            "cannot open update");
    fapl.close();
    handle_t data{H5Dopen2(file, "/gt1l/heights/h_ph", H5P_DEFAULT), H5Dclose};
    require(data.id >= 0, "cannot open h_ph");
    handle_t type{H5Dget_type(data.id), H5Tclose};
    handle_t space{H5Dget_space(data.id), H5Sclose};
    require((H5Tequal(type.id, H5T_IEEE_F32LE) > 0 || H5Tequal(type.id, H5T_IEEE_F32BE) > 0) &&
                H5Sget_simple_extent_ndims(space.id) == 1 && H5Sget_simple_extent_npoints(space.id) > 0,
            "expected a nonempty float32 vector");
    handle_t        scalar{H5Screate(H5S_SCALAR), H5Sclose};
    const hsize_t   index = 0;
    constexpr float value = -123.25f;
    float           old;
    require(scalar.id >= 0 && H5Sselect_elements(space.id, H5S_SELECT_SET, 1, &index) >= 0 &&
                H5Dread(data.id, H5T_NATIVE_FLOAT, scalar.id, space.id, H5P_DEFAULT, &old) >= 0,
            "cannot read h_ph[0]");
    require(old != value, "h_ph[0] already equals -123.25");
    require(H5Dwrite(data.id, H5T_NATIVE_FLOAT, scalar.id, space.id, H5P_DEFAULT, &value) >= 0,
            "cannot write h_ph[0]");
    scalar.close();
    space.close();
    type.close();
    data.close();
    require(os_close(txn) == OS_OK, "update close failed");
}

struct session_t {
    os_store_t *store = nullptr;
    os_txn_t   *txn   = nullptr;

    os_info_t
    publish()
    {
        os_info_t info{};
        require(os_decide(txn, 1) == OS_OK && os_publish(txn) == OS_OK && os_info(txn, &info) == OS_OK,
                "publication failed; retain journal");
        require(os_free(&txn) == OS_OK, "cannot free transaction");
        return info;
    }
    ~session_t()
    {
        os_info_t info{};
        if (txn && os_info(txn, &info) == OS_OK) {
            if (info.state == OS_UNRESOLVED)
                os_detach(txn);
            else if (info.state == OS_READY || info.state == OS_ACTIVE || info.state == OS_CLOSED ||
                     info.state == OS_FAILED || info.state == OS_ELIGIBLE) {
                // Release closes any retained file id, but only abort makes the transaction freeable.
                os_release(txn);
                os_abort(txn);
            }
            if (os_free(&txn) != OS_OK)
                std::fputs("workload_child: transaction cleanup incomplete; retain journal\n", stderr);
        }
        os_store_free(&store);
    }
};
} // namespace

int
main(int argc, char **argv)
try {
    require(argc == 4, "usage: workload_child STORE PARENT_HEX JOURNAL");
    const auto parent = objstore::parse_hex64(argv[2]);
    require(parent.has_value(), "invalid parent hex");
    const auto root   = std::filesystem::canonical(argv[1]).string();
    auto       reader = objstore::local_store_t::open_immutable_reader(root).value();
    const auto source = objstore::read_commit(*reader, argv[2]);
    require(source.has_value(), "cannot read parent commit");
    require(!source->base && !source->onion_v1, "parent has an external base or Onion binding");
    const auto lineage = objstore::sha256_hex(std::as_bytes(std::span(root))).value().substr(0, 32);
    const auto branch  = "workload-" + objstore::format_hex32(objstore::mint_id128().value());
    require(::mkdir(argv[3], 0700) == 0 || errno == EEXIST, "cannot create journal");
    session_t s;
    // The local API requires a disjoint external root even for a fully packed import.
    require(os_store_open(root.c_str(), argv[3], &s.store) == OS_OK, "cannot open local store");
    require(os_store_bind_journal(s.store, argv[3], root.c_str(), lineage.c_str()) == OS_OK,
            "cannot bind private journal");
    require(os_begin(s.store, OS_FORK, argv[2], branch.c_str(), nullptr, 1, &s.txn) == OS_OK,
            "cannot fork parent");
    s.publish();
    require(os_begin(s.store, OS_UPDATE, branch.c_str(), nullptr, "workload.h5", 1, &s.txn) == OS_OK,
            "cannot begin update");
    os_info_t info{};
    require(os_info(s.txn, &info) == OS_OK && std::string_view(info.pin) == argv[2], "wrong update pin");
    edit(s.txn);
    const auto result = s.publish();
    const auto child  = objstore::read_commit(*reader, result.attempted);
    require(child && child->parent_id == *parent, "cannot verify direct parent");
    std::puts(result.attempted);
    return 0;
}
catch (const std::exception &e) {
    std::fprintf(stderr, "workload_child: %s\n", e.what());
    return 1;
}
