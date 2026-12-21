#include <type_traits>

#include "objstore/engine.hpp"
#include "store_test_common.hpp"

using namespace objstore;

using branch_open_t = session_t::opened_t (*)(object_store_t &, std::string_view, const engine_config_t &);
using writer_open_t = session_t::opened_t (*)(object_store_t &, local_journal_t &, std::string_view,
                                              const engine_config_t &);
static_assert(std::is_same_v<decltype(&session_t::open_branch_write), writer_open_t>);
static_assert(std::is_same_v<decltype(&session_t::open_branch_read), branch_open_t>);
static_assert(std::is_same_v<decltype(&session_t::read),
                             eresult_t<void> (session_t::*)(std::uint64_t, std::span<std::byte>)>);
static_assert(std::is_same_v<decltype(&session_t::write),
                             eresult_t<void> (session_t::*)(std::uint64_t, std::span<const std::byte>)>);
static_assert(std::is_same_v<decltype(&session_t::publish), publish_result_t (session_t::*)()>);
static_assert(!std::is_copy_constructible_v<session_t> && !std::is_default_constructible_v<session_t>);

int
main()
{
    return objstore_test::run_test_main([] {
        CHECK(checked_length(0) == 0);
        CHECK(checked_length(4096) == 4096);
        CHECK(check_range(UINT64_MAX - 3, 8, 0) == std::unexpected(reason_t::overflow));
        CHECK(check_range(UINT64_MAX - 3, 3, UINT64_MAX).value().end == UINT64_MAX);
        CHECK(check_range(UINT64_MAX, 0, UINT64_MAX));
        CHECK(check_range(5, 0, 4) == std::unexpected(reason_t::beyond_eoa));
        CHECK(check_range(3, 2, 4) == std::unexpected(reason_t::beyond_eoa));
        CHECK(to_string(reason_t::overflow) == "overflow");
        CHECK(!page_geometry_t::make(4) && !page_geometry_t::make(17));
        for (const auto l : {5, 12, 16}) {
            const auto g = page_geometry_t::make(l).value();
            const auto s = g.size();
            CHECK(g.ceil_page(0) == 0 && g.ceil_page(s) == 1 && g.ceil_page(s + 1) == 2);
            CHECK(g.ceil_page(UINT64_MAX) == g.page_limit());
            CHECK(g.page_of(UINT64_MAX) == g.page_limit() - 1);
            CHECK(g.page_start(g.page_limit() - 1) == UINT64_MAX - (s - 1));
            CHECK(!g.page_start(g.page_limit()));
            CHECK(g.piece_len(g.offset_of(UINT64_MAX - 3), 8) == 4);
            CHECK(g.piece_len(0, 3) == 3);
            CHECK(max_pages_per_pack(l, 67 + s) == std::unexpected(reason_t::bad_config));
            CHECK(max_pages_per_pack(l, 68 + s) == 1);
            CHECK(max_pages_per_pack(l, UINT64_MAX) == (1ULL << (28 - l)));
            const auto last = (UINT64_MAX - 64) / s;
            CHECK(pack_page_offset(g, last) == 64 + last * s);
            CHECK(pack_page_offset(g, last + 1) == std::unexpected(reason_t::overflow));
        }
        CHECK(max_pages_per_pack(64, UINT64_MAX) == std::unexpected(reason_t::bad_config));
        CHECK(max_pages_per_pack(12, 12364) == 3);
        CHECK(max_pages_per_pack(12, engine_config_t{}.pack_target_bytes) == 4091);
    });
}
