#pragma once

#include <string_view>

#include "native_hooks.hpp"
#include "store_test_common.hpp"

namespace restart {
using namespace objstore;
namespace nt = objstore::native_test;
using nt::trace;
using std::string_view;

constexpr uint64_t page  = 4096;
constexpr hsize_t  chunk = 1024, elements = 5 * chunk, index = 2 * chunk + 37;
constexpr int32_t  original = index + 1, left_value = -101, right_value = -202, interim = -303;
constexpr char     base_path[] = "external/base.h5";

struct fixture_t {
    loaded_ref_t root;
    uint64_t     address, length;
    std::string
    id() const
    {
        return format_hex64(root.head.tip_commit_id);
    }
};
void        synthetic(string_view test, bool writer);
fixture_t   setup();
fixture_t   load();
nt::bytes_t contents(const char *path);
void        verify_dataset(hid_t d, int32_t value);
void        verify_sec2(const char *path, int32_t value);
void        reference_edit(const char *branch, int32_t value, string_view test);
void        write_value(hid_t d, int32_t value);
int32_t     read_value(hid_t d);

struct edit_t {
    os_info_t   info;
    std::string branch;
    int32_t     value;
    string_view test;
};
void check_read(uint64_t serial, hid_t d, const fixture_t &s, int32_t expected, bool staged = false);
void check_stage(uint64_t serial, const fixture_t &s, int32_t expected);
void check_publication(const os_info_t &i, string_view branch, bool fork, bool lost);
void check_edit(const nt::trace_t &log, const edit_t &edit, object_store_t &store, const fixture_t &s,
                const nt::bytes_t &parent, const nt::bytes_t &exported);
} // namespace restart
