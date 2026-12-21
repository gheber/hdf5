#pragma once

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#include "native_hooks.hpp"

namespace gates {
using namespace objstore;
namespace nt = objstore::native_test;
using nt::fault_t;
using nt::trace;
using std::string_view;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #x);                              \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (0)

struct traffic_t {
    struct upload_t {
        uint64_t count{}, bytes{};
        bool     operator==(const upload_t &) const = default;
    };
    std::array<upload_t, 3> puts{};
    uint64_t                refs{};
    bool                    operator==(const traffic_t &) const = default;
};
traffic_t          traffic();
size_t             count(string_view op);
const nt::event_t &last(string_view op);
os_info_t          info(os_txn_t *t);
hid_t              fapl(os_txn_t *t);
hid_t              open_file(os_txn_t *t);
void               barred(os_txn_t *t);
void               cleanup(os_txn_t *&t);

struct fixture_t {
    os_store_t  *store{};
    loaded_ref_t original;
    std::string  pin;
    uint64_t     length{};
    explicit fixture_t(string_view test);
    os_txn_t    *begin(os_mode_t mode = OS_UPDATE) const;
    loaded_ref_t current() const;
    void         unchanged() const;
};
void lifetime(const fixture_t &s, string_view test);
void publication(const fixture_t &s, string_view test, const char *self);
} // namespace gates
