#include <array>
#include <fstream>
#include <iomanip>
#include <numeric>

#include "test_binding.hpp"
#include "objstore/local_store.hpp"
#include "restart.hpp"

namespace restart {
namespace fs = std::filesystem;
namespace {
using values_t = std::array<int32_t, elements>;
values_t
values(int32_t value)
{
    values_t data;
    std::iota(data.begin(), data.end(), 1);
    data[index] = value;
    return data;
}

hid_t
sec2()
{
    auto p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_fapl_sec2(p) >= 0);
    CHECK(H5Pset_libver_bounds(p, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    return p;
}

void
attribute(hid_t d, const char *name, int32_t value, bool create)
{
    if (create) {
        auto space = H5Screate(H5S_SCALAR);
        CHECK(space >= 0);
        auto a = H5Acreate2(d, name, H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT);
        CHECK(a >= 0 && H5Awrite(a, H5T_NATIVE_INT32, &value) >= 0);
        CHECK(H5Aclose(a) >= 0 && H5Sclose(space) >= 0);
    }
    else {
        auto a = H5Aopen(d, name, H5P_DEFAULT);
        CHECK(a >= 0);
        auto type = H5Aget_type(a), space = H5Aget_space(a);
        CHECK(type >= 0 && H5Tequal(type, H5T_STD_I32LE) > 0);
        CHECK(space >= 0 && H5Sget_simple_extent_type(space) == H5S_SCALAR);
        int32_t got;
        CHECK(H5Aread(a, H5T_NATIVE_INT32, &got) >= 0 && got == value);
        CHECK(H5Tclose(type) >= 0 && H5Sclose(space) >= 0 && H5Aclose(a) >= 0);
    }
}

uint64_t
create_base()
{
    auto p = sec2();
    CHECK(H5Pset_alignment(p, 1, page) >= 0);
    auto f = H5Fcreate(base_path, H5F_ACC_EXCL, H5P_DEFAULT, p);
    CHECK(f >= 0 && H5Pclose(p) >= 0);
    auto space = H5Screate_simple(1, &elements, &elements);
    auto dcpl  = H5Pcreate(H5P_DATASET_CREATE);
    CHECK(space >= 0 && dcpl >= 0 && H5Pset_chunk(dcpl, 1, &chunk) >= 0);
    CHECK(H5Pset_obj_track_times(dcpl, false) >= 0);
    auto d = H5Dcreate2(f, "data", H5T_STD_I32LE, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);
    CHECK(d >= 0 && H5Pclose(dcpl) >= 0 && H5Sclose(space) >= 0);
    CHECK(H5Dwrite(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, values(original).data()) >= 0);
    attribute(d, "scale", 17, true);
    attribute(d, "bias", -41, true);
    CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
    haddr_t           start;
    hsize_t           size;
    unsigned          mask;
    constexpr hsize_t offset = index / chunk * chunk;
    CHECK(H5Dget_chunk_info_by_coord(d, &offset, &mask, &start, &size) >= 0);
    CHECK(!mask && size == page && start != HADDR_UNDEF && start && start % page == 0);
    CHECK(H5Dclose(d) >= 0 && H5Fclose(f) >= 0);
    return start + (index - offset) * sizeof(int32_t);
}

void
transfer(hid_t d, int32_t &value, bool write)
{
    auto              file = H5Dget_space(d), mem = H5Screate(H5S_SCALAR);
    constexpr hsize_t one = 1;
    CHECK(file >= 0 && mem >= 0 &&
          H5Sselect_hyperslab(file, H5S_SELECT_SET, &index, nullptr, &one, nullptr) >= 0);
    if (write)
        CHECK(H5Dwrite(d, H5T_NATIVE_INT32, mem, file, H5P_DEFAULT, &value) >= 0);
    else
        CHECK(H5Dread(d, H5T_NATIVE_INT32, mem, file, H5P_DEFAULT, &value) >= 0);
    CHECK(H5Sclose(file) >= 0 && H5Sclose(mem) >= 0);
}
} // namespace

void
write_value(hid_t d, int32_t value)
{
    transfer(d, value, true);
}
int32_t
read_value(hid_t d)
{
    int32_t value{};
    transfer(d, value, false);
    return value;
}

void
verify_dataset(hid_t d, int32_t value)
{
    auto space = H5Dget_space(d), type = H5Dget_type(d), dcpl = H5Dget_create_plist(d);
    CHECK(space >= 0 && type >= 0 && dcpl >= 0);
    hsize_t extent, limit, block;
    CHECK(H5Sget_simple_extent_ndims(space) == 1);
    CHECK(H5Sget_simple_extent_dims(space, &extent, &limit) == 1 && extent == elements && limit == elements);
    CHECK(H5Tequal(type, H5T_STD_I32LE) > 0 && H5Pget_nfilters(dcpl) == 0);
    CHECK(H5Pget_layout(dcpl) == H5D_CHUNKED && H5Pget_chunk(dcpl, 1, &block) == 1 && block == chunk);
    CHECK(H5Sclose(space) >= 0 && H5Tclose(type) >= 0 && H5Pclose(dcpl) >= 0);
    values_t got{};
    CHECK(H5Dread(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, got.data()) >= 0);
    CHECK(got == values(value));
    H5O_info2_t info;
    CHECK(H5Oget_info3(d, &info, H5O_INFO_NUM_ATTRS) >= 0 && info.num_attrs == 2);
    attribute(d, "scale", 17, false);
    attribute(d, "bias", -41, false);
}

void
verify_sec2(const char *path, int32_t value)
{
    auto p = sec2();
    auto f = H5Fopen(path, H5F_ACC_RDONLY, p);
    CHECK(f >= 0 && H5Pclose(p) >= 0);
    auto d = H5Dopen2(f, "data", H5P_DEFAULT);
    CHECK(d >= 0);
    verify_dataset(d, value);
    CHECK(H5Dclose(d) >= 0 && H5Fclose(f) >= 0);
}

void
reference_edit(const char *branch, int32_t value, string_view test)
{
    auto path = std::string(branch) + "-reference.h5";
    CHECK(fs::copy_file(base_path, path));
    auto p = sec2();
    auto f = H5Fopen(path.c_str(), H5F_ACC_RDWR, p);
    CHECK(f >= 0 && H5Pclose(p) >= 0);
    auto d = H5Dopen2(f, "data", H5P_DEFAULT);
    CHECK(d >= 0);
    if (test != "n1_strict")
        write_value(d, interim);
    if (test == "n1_flush")
        CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
    write_value(d, value);
    if (test == "n3_staged") {
        CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
        CHECK(read_value(d) == value);
    }
    CHECK(H5Dclose(d) >= 0 && H5Fclose(f) >= 0);
    verify_sec2(path.c_str(), value);
}

nt::bytes_t
contents(const char *path)
{
    nt::bytes_t   bytes(fs::file_size(path));
    std::ifstream in(path, std::ios::binary);
    CHECK(in.read(reinterpret_cast<char *>(bytes.data()), bytes.size()));
    return bytes;
}

fixture_t
setup()
{
    const auto address = create_base();
    verify_sec2(base_path, original);
    auto bytes = contents(base_path);
    CHECK(address + page < bytes.size() && bytes.size() % page == 0);
    genesis_spec_t spec;
    spec.branch  = "main";
    spec.base    = commit_base_binding_t{"base.h5", {}, bytes.size(), sha256(bytes).value()};
    auto store   = local_store_t::open({fs::absolute("lineage"), fs::absolute("external")}).value();
    auto journal = objstore_test::native_journal(".");
    auto result  = create_genesis(*store, *journal, spec);
    CHECK(result.status == publish_status_t::published);
    fixture_t s{read_ref(*store, "main").value(), address, bytes.size()};
    CHECK(s.root.head == result.head && !s.root.version_token.empty());
    auto root = read_commit(*store, s.id()).value();
    CHECK(!root.parent_id && !root.height && is_all_zero(root.root_node_id) && root.page_log2 == 12);
    CHECK(root.eof == s.length && root.base_limit == s.length);
    std::ofstream out("genesis", std::ios::binary);
    const auto    body = encode_ref(s.root.head).value();
    out.write(reinterpret_cast<const char *>(body.data()), body.size());
    out << std::quoted(s.root.version_token) << ' ' << address << ' ' << s.length << '\n';
    out.close();
    CHECK(out);
    std::printf("root=%s base=%s length=%zu element=%zu\n", s.id().c_str(), sha256_hex(bytes).value().c_str(),
                bytes.size(), size_t(address));
    return s;
}

fixture_t
load()
{
    std::ifstream                             in("genesis", std::ios::binary);
    std::array<std::byte, k_ref_encoded_size> body;
    CHECK(in.read(reinterpret_cast<char *>(body.data()), body.size()));
    fixture_t s{};
    s.root.head = decode_ref(body).value();
    CHECK(in >> std::quoted(s.root.version_token) >> s.address >> s.length);
    return s;
}
} // namespace restart
