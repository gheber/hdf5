#pragma once

#include <cstdlib>
#include <fstream>
#include <memory>

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "runner.hpp"
#include "test_journal.hpp"

namespace objstore_test {

inline objstore::map_policy_t
test_policy()
{
    const char *map = std::getenv("OBJSTORE_TEST_MAP");
    if (!map || std::string_view(map) == "fixed")
        return objstore::map_policy_t::fixed;
    CHECK(std::string_view(map) == "hybrid");
    return objstore::map_policy_t::hybrid;
}

// Cut through a committed span, then grow past the discarded pages before reading.
inline trace_t
regrow_trace()
{
    auto t = parse_trace(serialize_trace(trace_t{}) +
                         "E 1048576\nW 0 ff\nP\nO\nE 4099\nT\nE 1048576\nT\nR 0 1048576\nP\nO\nE 1048576\nR 0 1048576\n");
    auto &write = t.ops[1];
    write.len   = t.max_bytes;
    write.data.assign(write.len, std::byte{0xa5});
    return t;
}

inline objstore::sha256_t
init_trace(objstore::object_store_t &store, const std::filesystem::path &external, const trace_t &t)
{
    objstore::genesis_spec_t spec{"main", t.page_log2, {}, "replay"};
    if (!t.initial.empty()) {
        std::ofstream base(external / "base", std::ios::binary);
        base.write(reinterpret_cast<const char *>(t.initial.data()), t.initial.size());
        base.close();
        CHECK(base);
        spec.base = objstore::commit_base_binding_t{
            "base", {}, t.initial.size(), objstore::sha256(t.initial).value()};
    }
    test_journal_t owner;
    const auto     genesis = objstore::create_genesis(store, *owner.journal, spec);
    CHECK(genesis.status == objstore::publish_status_t::published);
    return genesis.commit_id;
}

inline objstore::eresult_t<void>
export_bytes(objstore::object_store_t &store, const objstore::sha256_t &id, std::vector<std::byte> &out)
{
    out.clear();
    return objstore::export_commit(store, id, {},
                                   [&](std::span<const std::byte> chunk) -> objstore::result_t<void> {
                                       out.insert(out.end(), chunk.begin(), chunk.end());
                                       return {};
                                   });
}

class session_target_t final : public target_t {
  public:
    session_target_t(objstore::object_store_t &store, const objstore::sha256_t &tip,
                     objstore::map_policy_t policy = objstore::map_policy_t::fixed)
        : store_(store), tip_(tip), policy_(policy)
    {
        CHECK(reopen() == status_t::ok);
    }

    status_t
    set_eoa(std::uint64_t v) override
    {
        return status(writer_->set_eoa(v));
    }
    status_t
    read(std::uint64_t a, std::span<std::byte> out) override
    {
        return status(writer_->read(a, out));
    }
    status_t
    write(std::uint64_t a, std::span<const std::byte> in) override
    {
        return status(writer_->write(a, in));
    }
    status_t
    truncate() override
    {
        return status(writer_->truncate());
    }
    status_t
    flush() override
    {
        return status(writer_->flush());
    }
    status_t
    abort() override
    {
        return status(writer_->abort());
    }
    std::uint64_t
    eoa() const override
    {
        return writer_->eoa();
    }
    std::uint64_t
    eof() const override
    {
        return writer_->eof();
    }

    status_t
    publish() override
    {
        using namespace objstore;
        const auto result = writer_->publish();
        if (result.status == publish_status_t::published && writer_->state() == session_state_t::published &&
            result.error.code == errc_t::ok && result.head.tip_commit_id == result.commit_id) {
            tip_ = result.commit_id;
            commits_.push_back(tip_);
            return status_t::ok;
        }
        if (result.status == publish_status_t::refused && result.error.code == errc_t::invalid_argument) {
            if (result.error.reason == reason_t::bad_state)
                return status_t::bad_state;
            if (result.error.reason == reason_t::eoa_ne_eof && writer_->state() == session_state_t::refused)
                return status_t::refused_eoa_ne_eof;
        }
        return status_t::failed;
    }

    status_t
    reopen() override
    {
        using namespace objstore;
        if (writer_ && writer_->state() != session_state_t::published &&
            writer_->state() != session_state_t::aborted)
            return status_t::bad_state;
        auto next = session_t::open_branch_write(store_, *owner_.journal, "main", {.map_policy = policy_});
        if (!next || (*next)->pinned_commit() != tip_ || (*next)->state() != session_state_t::open)
            return status_t::failed;
        writer_ = std::move(*next);
        return status_t::ok;
    }

    status_t
    export_published(std::vector<std::byte> &out) override
    {
        return status(export_bytes(store_, writer_->pinned_commit(), out));
    }

    const objstore::session_t &
    writer() const
    {
        return *writer_;
    }
    const auto &
    commits() const
    {
        return commits_;
    }

  private:
    static status_t
    status(const objstore::eresult_t<void> &result)
    {
        using namespace objstore;
        if (result)
            return status_t::ok;
        if (result.error().code == errc_t::invalid_argument) {
            switch (result.error().reason) {
                case reason_t::bad_state:
                    return status_t::bad_state;
                case reason_t::overflow:
                    return status_t::overflow;
                case reason_t::beyond_eoa:
                    return status_t::beyond_eoa;
                default:
                    break;
            }
        }
        return status_t::failed;
    }

    objstore::object_store_t            &store_;
    objstore::sha256_t                   tip_;
    objstore::map_policy_t               policy_;
    test_journal_t                       owner_;
    std::unique_ptr<objstore::session_t> writer_;
    std::vector<objstore::sha256_t>      commits_;
};

} // namespace objstore_test
