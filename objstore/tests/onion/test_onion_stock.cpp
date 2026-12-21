#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <utility>

#include <hdf5.h>

#include "objstore/local_store.hpp"
#include "objstore/onion.hpp"
#include "onion_fixtures.hpp"
#include "store_test_common.hpp"

using namespace objstore;
using namespace objstore_test;
using namespace onion_fixtures;

namespace {
namespace fs = std::filesystem;

// Keep IDs owned on assertion failure as well as checking normal closes.
class handle_t {
  public:
    handle_t(hid_t id, herr_t (*close)(hid_t)) : id_(id), close_(close)
    {
        CHECK(id_ >= 0);
    }
    handle_t(const handle_t &)            = delete;
    handle_t &operator=(const handle_t &) = delete;
    ~handle_t()
    {
        if (id_ >= 0)
            close_(id_);
    }
    operator hid_t() const
    {
        return id_;
    }
    void
    close()
    {
        CHECK(close_(std::exchange(id_, H5I_INVALID_HID)) >= 0);
    }

  private:
    hid_t id_;
    herr_t (*close_)(hid_t);
};

bytes_t
read_file(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    bytes_t       bytes(fs::file_size(path));
    CHECK(in.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
    CHECK(in.peek() == std::char_traits<char>::eof());
    return bytes;
}

bytes_t
stock_stream(const fs::path &path, std::uint32_t page_size, unsigned revision, std::size_t expected_size)
{
    handle_t backing(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
    CHECK(H5Pset_fapl_sec2(backing) >= 0);
    handle_t               fapl(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
    H5FD_onion_fapl_info_t info{H5FD_ONION_FAPL_INFO_VERSION_CURR,
                                backing,
                                page_size,
                                H5FD_ONION_STORE_TARGET_ONION,
                                revision,
                                0,
                                0,
                                ""};
    CHECK(H5Pset_fapl_onion(fapl, &info) >= 0);
    std::unique_ptr<H5FD_t, decltype(&H5FDclose)> file(
        H5FDopen(path.c_str(), H5F_ACC_RDONLY, fapl, INT64_MAX), H5FDclose);
    CHECK(file);
    const auto eof = H5FDget_eof(file.get(), H5FD_MEM_DEFAULT);
    CHECK(eof != HADDR_UNDEF && eof == expected_size);
    CHECK(H5FDset_eoa(file.get(), H5FD_MEM_DEFAULT, eof) >= 0);
    bytes_t bytes(eof);
    for (std::size_t pos = 0; pos < bytes.size();) {
        const auto count = std::min<std::size_t>(4096, bytes.size() - pos);
        CHECK(H5FDread(file.get(), H5FD_MEM_DEFAULT, H5P_DEFAULT, pos, count, bytes.data() + pos) >= 0);
        pos += count;
    }
    CHECK(H5FDclose(file.release()) >= 0);
    fapl.close();
    backing.close();
    return bytes;
}

void
check_attributes(hid_t object, unsigned count)
{
    H5O_info2_t info{};
    CHECK(H5Oget_info3(object, &info, H5O_INFO_NUM_ATTRS) >= 0 && info.num_attrs == count);
}

void
check_dataset(hid_t root, const char *name, int first)
{
    handle_t dataset(H5Dopen2(root, name, H5P_DEFAULT), H5Dclose);
    check_attributes(dataset, 0);
    handle_t type(H5Dget_type(dataset), H5Tclose);
    CHECK(H5Tequal(type, H5T_STD_I32LE) > 0);
    handle_t space(H5Dget_space(dataset), H5Sclose);
    hsize_t  dims[2], maximum[2];
    CHECK(H5Sget_simple_extent_ndims(space) == 2);
    CHECK(H5Sget_simple_extent_dims(space, dims, maximum) == 2);
    CHECK(dims[0] == 4 && dims[1] == 4 && maximum[0] == H5S_UNLIMITED && maximum[1] == H5S_UNLIMITED);
    int values[4][4]{};
    CHECK(H5Dread(dataset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values) >= 0);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            CHECK(values[i][j] == (i == 0 && j == 0 ? first : i + j));
    space.close();
    type.close();
    dataset.close();
}

// gent_onion_create_delete_objects adds DS2, an attribute and a group on
// successive odd revisions and removes each on the following even revision.
void
check_contents(const fs::path &path, unsigned revision, bool generated)
{
    const bool ds2   = !generated && revision == 1;
    const bool attr  = !generated && revision == 3;
    const bool group = !generated && revision == 5;
    handle_t   fapl(H5Pcreate(H5P_FILE_ACCESS), H5Pclose);
    CHECK(H5Pset_fapl_sec2(fapl) >= 0);
    handle_t   file(H5Fopen(path.c_str(), H5F_ACC_RDONLY, fapl), H5Fclose);
    handle_t   root(H5Gopen2(file, "/", H5P_DEFAULT), H5Gclose);
    H5G_info_t info{};
    CHECK(H5Gget_info(root, &info) >= 0 && info.nlinks == 1u + ds2 + group);
    CHECK(H5Lexists(root, "DS2", H5P_DEFAULT) == ds2);
    CHECK(H5Lexists(root, "new_group", H5P_DEFAULT) == group);
    check_dataset(root, "DS1", generated && revision == 1 ? 42 : 0);
    if (ds2)
        check_dataset(root, "DS2", 0);
    check_attributes(root, attr);
    CHECK(H5Aexists(root, "file_attribute") == attr);
    if (attr) {
        handle_t a(H5Aopen(root, "file_attribute", H5P_DEFAULT), H5Aclose);
        handle_t type(H5Aget_type(a), H5Tclose);
        CHECK(H5Tequal(type, H5T_STD_I32LE) > 0);
        handle_t space(H5Aget_space(a), H5Sclose);
        hsize_t  dim, maximum;
        CHECK(H5Sget_simple_extent_ndims(space) == 1);
        CHECK(H5Sget_simple_extent_dims(space, &dim, &maximum) == 1 && dim == 4 && maximum == 4);
        std::array<int, 4> values{1, 1, 1, 1};
        CHECK(H5Aread(a, H5T_NATIVE_INT, values.data()) >= 0);
        CHECK(std::ranges::all_of(values, [](int v) { return v == 0; }));
        space.close();
        type.close();
        a.close();
    }
    if (group) {
        handle_t g(H5Gopen2(root, "new_group", H5P_DEFAULT), H5Gclose);
        CHECK(H5Gget_info(g, &info) >= 0 && info.nlinks == 0);
        check_attributes(g, 0);
        g.close();
    }
    root.close();
    file.close();
    fapl.close();
}

void
compare(const char *name, const fixture_t &f, unsigned revision, bool generated)
{
    std::cout << name << " revision " << revision << std::endl;
    scratch_dir_t dir("onion_stock");
    const auto    canonical = dir.external_root() / "source.h5";
    f.write_pair(canonical);
    const auto expected =
        revision == 0 ? f.base
                      : stock_stream(canonical, f.page_size, revision, generated ? f.expected.size() : 9016);
    if (generated && revision)
        CHECK(expected == f.expected);

    onion_import_spec_t spec{{"source.h5.onion", {}, f.sidecar.size(), {}}, {}, revision, "stock"};
    if (!f.base.empty())
        spec.base = commit_base_binding_t{"source.h5", {}, f.base.size(), {}};
    else {
        // Stock requires the marker. Neither import nor export may depend on it.
        CHECK(revision == 1 && fs::file_size(canonical) == 8 && fs::remove(canonical));
    }
    auto          store = local_store_t::open({dir.lineage_root(), dir.external_root()}).value();
    const auto    id    = import_onion(*store, spec).value();
    const auto    path  = dir.external_root().parent_path() / "export.h5";
    std::ofstream out(path, std::ios::binary);
    CHECK(export_commit(*store, id, {}, [&](std::span<const std::byte> part) -> result_t<void> {
        CHECK(out.write(reinterpret_cast<const char *>(part.data()), part.size()));
        return {};
    }));
    out.close();
    CHECK(out && fs::file_size(path) == expected.size());
    const auto actual   = read_file(path);
    const auto mismatch = std::ranges::mismatch(actual, expected);
    if (mismatch.in1 != actual.end())
        std::cerr << "First differing byte: " << mismatch.in1 - actual.begin() << '\n';
    CHECK(mismatch.in1 == actual.end());
    check_contents(path, revision, generated);
    std::cout << "  " << expected.size() << " bytes match " << (revision ? "stock Onion" : "canonical")
              << "; sec2 contents match\n";
}
} // namespace

int
main()
{
    return run_test_main([] {
        const auto      path = fs::path(ONION_FIXTURE_DIR) / "tst_onion_objs.h5";
        const fixture_t pinned{32, read_file(path), read_file(path.string() + ".onion"), {}};
        CHECK(sha256_hex(pinned.base).value() ==
              "fbdf0486bd68aceeddd29356a5efde8dd5ad6c3c6316521ee04404afeb770c4d");
        CHECK(sha256_hex(pinned.sidecar).value() ==
              "c9ca24b7fe57639d32667f4f465e976028b79246b4759ea60ef2e10877a0a957");
        for (unsigned revision = 0; revision <= 6; ++revision)
            compare("tst_onion_objs", pinned, revision, false);

        using enum layout_t;
        for (auto [layout, name] :
             std::array{std::pair{scratch, "scratch"}, std::pair{unaligned, "unaligned"},
                        std::pair{shortened, "shortened"}, std::pair{adjacent, "adjacent"},
                        std::pair{scattered, "scattered"}}) {
            const auto f      = make_hdf5(layout);
            const bool paired = layout == unaligned || layout == shortened;
            CHECK(paired == !f.base.empty());
            if (paired)
                compare(name, f, 0, true);
            compare(name, f, 1, true);
        }
        CHECK(H5close() >= 0);
    });
}
