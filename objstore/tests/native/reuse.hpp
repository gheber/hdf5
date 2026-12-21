#pragma once

#include <numeric>

#include "restart.hpp"
#include <H5VLnative.h>

namespace reuse {
using namespace objstore;
namespace nt = objstore::native_test;
using nt::trace;

constexpr hsize_t chunk       = 64;
constexpr int32_t replacement = -12345;
using values_t                = std::vector<int32_t>;

inline hid_t
access_list()
{
    auto p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_meta_block_size(p, 0) >= 0 && H5Pset_small_data_block_size(p, 0) >= 0);
    CHECK(H5Pset_cache(p, 0, 0, 0, 0.0) >= 0 && H5Pset_page_buffer_size(p, 0, 0, 0) >= 0);
    return p;
}

inline haddr_t
chunk_address(hid_t d, hsize_t coord)
{
    haddr_t  address;
    hsize_t  size;
    unsigned mask;
    CHECK(H5Dget_chunk_info_by_coord(d, &coord, &mask, &address, &size) >= 0);
    CHECK(address != HADDR_UNDEF && size == chunk * sizeof(int32_t) && !mask);
    return address;
}

inline haddr_t
group_address(hid_t g)
{
    H5O_info2_t info;
    haddr_t     address;
    CHECK(H5Oget_info3(g, &info, H5O_INFO_BASIC) >= 0);
    CHECK(info.type == H5O_TYPE_GROUP && H5VLnative_token_to_addr(g, info.token, &address) >= 0);
    CHECK(address != HADDR_UNDEF);
    return address;
}

struct locations_t {
    haddr_t freed{}, reused{}, element{};
    size_t  before_free{}, after_free{}; // Half-open interval in the native event stream.
};

// Run the same application operations on a private sec2 copy. Only the native
// run's addresses and event positions are used to establish reuse.
struct recipe_t {
    bool raw_first;
    const char *
    name() const
    {
        return raw_first ? "c" : "d";
    }
    int32_t
    initial() const
    {
        return raw_first ? 0 : 1000;
    }

    locations_t
    edit(hid_t f) const
    {
        locations_t loc;
        trace().phase = "before-free";
        if (!raw_first) {
            auto g = H5Gcreate2(f, "g1", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
            CHECK(g >= 0);
            loc.freed = group_address(g);
            CHECK(H5Gclose(g) >= 0 && H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
        }
        const hsize_t count = raw_first ? 128 : 36, limit = raw_first ? H5S_UNLIMITED : count;
        auto          space = H5Screate_simple(1, &count, &limit);
        auto          dcpl  = H5Pcreate(H5P_DATASET_CREATE);
        CHECK(space >= 0 && dcpl >= 0);
        if (raw_first)
            CHECK(H5Pset_chunk(dcpl, 1, &chunk) >= 0);
        else
            CHECK(H5Pset_alloc_time(dcpl, H5D_ALLOC_TIME_LATE) >= 0);
        auto d = H5Dcreate2(f, name(), H5T_STD_I32LE, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);
        CHECK(d >= 0 && H5Pclose(dcpl) >= 0 && H5Sclose(space) >= 0);
        values_t data(count);
        std::iota(data.begin(), data.end(), initial());
        auto write = [&] {
            CHECK(H5Dwrite(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, data.data()) >= 0);
        };
        if (raw_first) {
            write();
            CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
            loc.freed = chunk_address(d, chunk);
        }
        else
            CHECK(H5Dget_offset(d) == HADDR_UNDEF);

        // Keep the freed block away from EOA, so the allocator cannot just trim it.
        auto sentinel = H5Gcreate2(f, "sentinel", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
        CHECK(sentinel >= 0);
        trace().phase   = raw_first ? "shrink-c" : "delete-g1";
        loc.before_free = trace().events.size();
        if (raw_first)
            CHECK(H5Dset_extent(d, &chunk) >= 0);
        else
            CHECK(H5Ldelete(f, "g1", H5P_DEFAULT) >= 0);
        loc.after_free = trace().events.size();
        trace().phase  = "after-free";
        if (raw_first) {
            auto          g   = H5Gcreate2(f, "g", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
            const hsize_t one = 1;
            auto          s   = H5Screate_simple(1, &one, nullptr);
            CHECK(g >= 0 && s >= 0);
            auto          a     = H5Acreate2(g, "a", H5T_STD_I32LE, s, H5P_DEFAULT, H5P_DEFAULT);
            const int32_t value = 4711;
            CHECK(a >= 0 && H5Awrite(a, H5T_NATIVE_INT32, &value) >= 0);
            CHECK(H5Aclose(a) >= 0 && H5Sclose(s) >= 0);
            CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
            loc.reused  = group_address(g);
            loc.element = chunk_address(d, 0);
            CHECK(H5Gclose(g) >= 0);
        }
        else {
            write();
            CHECK(H5Fflush(f, H5F_SCOPE_GLOBAL) >= 0);
            loc.element = loc.reused = H5Dget_offset(d);
            CHECK(loc.element != HADDR_UNDEF);
        }
        CHECK(H5Gclose(sentinel) >= 0 && H5Dclose(d) >= 0);
        return loc;
    }

    void
    update(hid_t f) const
    {
        trace().phase = "replace-first";
        auto d        = H5Dopen2(f, name(), H5P_DEFAULT);
        CHECK(d >= 0);
        auto          file = H5Dget_space(d), mem = H5Screate(H5S_SCALAR);
        const hsize_t start = 0, count = 1;
        CHECK(file >= 0 && mem >= 0);
        CHECK(H5Sselect_hyperslab(file, H5S_SELECT_SET, &start, nullptr, &count, nullptr) >= 0);
        CHECK(H5Dwrite(d, H5T_NATIVE_INT32, mem, file, H5P_DEFAULT, &replacement) >= 0);
        CHECK(H5Sclose(mem) >= 0 && H5Sclose(file) >= 0 && H5Dclose(d) >= 0);
    }

    values_t
    verify(hid_t f, bool child) const
    {
        H5G_info_t root;
        CHECK(H5Gget_info(f, &root) >= 0 && root.nlinks == (raw_first ? 3u : 2u));
        auto sentinel = H5Gopen2(f, "sentinel", H5P_DEFAULT);
        CHECK(sentinel >= 0 && H5Gclose(sentinel) >= 0);
        CHECK(H5Lexists(f, "g1", H5P_DEFAULT) == 0);
        if (raw_first) {
            auto        g = H5Gopen2(f, "g", H5P_DEFAULT);
            H5O_info2_t info;
            CHECK(g >= 0 && H5Oget_info3(g, &info, H5O_INFO_NUM_ATTRS) >= 0 && info.num_attrs == 1);
            auto a = H5Aopen(g, "a", H5P_DEFAULT);
            CHECK(a >= 0);
            auto type = H5Aget_type(a), space = H5Aget_space(a);
            CHECK(type >= 0 && H5Tequal(type, H5T_STD_I32LE) > 0);
            CHECK(space >= 0 && H5Sget_simple_extent_ndims(space) == 1);
            CHECK(H5Sget_simple_extent_npoints(space) == 1);
            int32_t value;
            CHECK(H5Aread(a, H5T_NATIVE_INT32, &value) >= 0 && value == 4711);
            CHECK(H5Tclose(type) >= 0 && H5Sclose(space) >= 0 && H5Aclose(a) >= 0 && H5Gclose(g) >= 0);
        }
        auto d = H5Dopen2(f, name(), H5P_DEFAULT);
        CHECK(d >= 0);
        auto type = H5Dget_type(d), space = H5Dget_space(d), dcpl = H5Dget_create_plist(d);
        CHECK(type >= 0 && H5Tequal(type, H5T_STD_I32LE) > 0);
        hsize_t n, limit, block;
        CHECK(space >= 0 && H5Sget_simple_extent_ndims(space) == 1);
        CHECK(H5Sget_simple_extent_dims(space, &n, &limit) == 1 && n == (raw_first ? chunk : 36));
        CHECK(limit == (raw_first ? H5S_UNLIMITED : n));
        CHECK(dcpl >= 0 && H5Pget_layout(dcpl) == (raw_first ? H5D_CHUNKED : H5D_CONTIGUOUS));
        if (raw_first)
            CHECK(H5Pget_chunk(dcpl, 1, &block) == 1 && block == chunk);
        values_t got(n), expected(n);
        std::iota(expected.begin(), expected.end(), initial());
        if (child)
            expected[0] = replacement;
        CHECK(H5Dread(d, H5T_NATIVE_INT32, H5S_ALL, H5S_ALL, H5P_DEFAULT, got.data()) >= 0);
        CHECK(got == expected);
        CHECK(H5Tclose(type) >= 0 && H5Sclose(space) >= 0 && H5Pclose(dcpl) >= 0 && H5Dclose(d) >= 0);
        return got;
    }
};
} // namespace reuse
