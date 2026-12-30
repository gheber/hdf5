#include "s3_slot_store.hpp"

#include <algorithm>
#include <limits>
#include <utility>

#include "objstore/store_io.hpp"
#include "s3_upload.hpp"

namespace m7_s3 {

std::string
slot_namespace(const live_write_config_t &run)
{
    const auto endpoint = run.loopback_port ? "loopback:" + std::to_string(run.loopback_port) : "s3";
    return "M7.8d/" + endpoint + "/" + run.region + "/" + run.bucket + "/" + run.prefix;
}

namespace {
// A value outside the enumeration must fail closed before any request, never fall back to trust.
bool
valid_readback(const live_write_config_t &run)
{
    return run.immutable_readback == immutable_readback_t::full ||
           run.immutable_readback == immutable_readback_t::trust_200 ||
           run.immutable_readback == immutable_readback_t::trust_200_and_412;
}
} // namespace

std::unique_ptr<s3_slot_store_t>
s3_slot_store_t::open(const live_write_config_t &run, bool bundle)
{
    if (!valid_readback(run) || (bundle && (!run.objperf || !run.loopback_port || !run.allow_write ||
                                            run.immutable_readback != immutable_readback_t::full)))
        return {};
    auto store = make(run, connect_slots(run), {});
    if (store)
        store->bundle_ = bundle;
    return store;
}

std::unique_ptr<s3_slot_store_t>
s3_slot_store_t::loopback(const live_write_config_t &run, slot_access_t access, const std::string &identity)
{
    if (!valid_readback(run))
        return {};
    return make(run, loopback_slots(run, access, identity), identity);
}

std::unique_ptr<s3_slot_store_t>
s3_slot_store_t::make(const live_write_config_t &run, std::unique_ptr<transport_t> client,
                      const std::string &identity)
{
    if (!client)
        return {};
    // Only M8 loopback has a lineage identity. Borrow its already admitted client;
    // the manual M7 qualifier keeps its independent read-only connection. An objperf run also
    // borrows it, so reads share the request and byte budget instead of bypassing it.
    auto reader = identity.empty() && !run.objperf
                      ? objstore::s3_store_t::open(run_reader(run))
                      : objstore::s3_store_t::open_impl(run_reader(run), client.get());
    if (!reader)
        return {};
    return std::unique_ptr<s3_slot_store_t>(
        new s3_slot_store_t(run, std::move(client), std::move(*reader), identity));
}

s3_slot_store_t::s3_slot_store_t(const live_write_config_t &run, std::unique_ptr<transport_t> client,
                                 std::unique_ptr<objstore::s3_store_t> reader, const std::string &identity)
    : client_(std::move(client)), reader_(std::move(reader)), namespace_(slot_namespace(run)),
      identity_(identity), run_root_(run.prefix + "/"), writer_(run.allow_write),
      readback_(run.immutable_readback), sibling_heads_(run.concurrent_sibling_heads && run.allow_write &&
                                                        run.immutable_readback == immutable_readback_t::full)
{
}

bool
s3_slot_store_t::concurrent_sibling_heads() const noexcept
{
    if (!sibling_heads_)
        return false;
    // Decided on the calling thread, where the sink is bound. An unsafe sink disables the option.
    const auto sink = current_http_sink();
    return (!sink.admit && !sink.record) || sink.concurrent_heads;
}

bool
s3_slot_store_t::accepts_recovery(const objstore::journal_binding_t &binding,
                                  const objstore::journal_intent_t  &intent)
{
    using namespace objstore;
    if (binding.store_namespace != namespace_)
        return false;
    if (identity_.empty())
        return true; // M7 qualification.
    if (format_hex32(binding.lineage) != identity_)
        return false;
    const auto &req   = intent.request;
    const auto *match = std::get_if<if_match_t>(&req.condition());
    if (!scan(directory(req.branch()), match, &req))
        return false;
    staged_ledger_t verified;
    for (const auto &obj : intent.staged) {
        // Treat every entry as reuse: compare version, size and digest, not just existence.
        put_receipt_t expected{std::string(kind_prefix(obj.kind)) + '/' + format_hex64(obj.id), obj.version,
                               obj.size, obj.id, false};
        if (!verified.record(*this, obj.kind, obj.id, obj.size, expected))
            return false;
    }
    return true;
}

objstore::store_capabilities_t
s3_slot_store_t::capabilities() const noexcept
{
    return {.writable_refs = writer_, .non_reusable_tokens = true};
}

objstore::result_t<objstore::put_receipt_t>
s3_slot_store_t::put_immutable(objstore::immutable_kind_t k, std::string_view id,
                               std::span<const std::byte> d)
{
    if (!writer_)
        return reader_->put_immutable(k, id, d);
    return upload_checked(*client_, k, id, d, readback_);
}

bool
s3_slot_store_t::full_creation_readback() const noexcept
{
    return writer_ && readback_ == immutable_readback_t::full;
}

objstore::result_t<objstore::object_meta_t>
s3_slot_store_t::stat_immutable(objstore::immutable_kind_t k, std::string_view id)
{
    return reader_->stat_immutable(k, id);
}

objstore::result_t<std::vector<std::byte>>
s3_slot_store_t::get_immutable(objstore::immutable_kind_t k, std::string_view id, std::uint64_t max)
{
    return reader_->get_immutable(k, id, max);
}

objstore::result_t<void>
s3_slot_store_t::get_immutable_range(objstore::immutable_kind_t k, std::string_view id, std::uint64_t off,
                                     std::span<std::byte> out)
{
    return reader_->get_immutable_range(k, id, off, out);
}

objstore::result_t<objstore::object_meta_t>
s3_slot_store_t::stat_external(const objstore::external_ref_t &e)
{
    return reader_->stat_external(e);
}

objstore::result_t<void>
s3_slot_store_t::get_external_range(const objstore::external_ref_t &e, std::uint64_t off,
                                    std::span<std::byte> out)
{
    return reader_->get_external_range(e, off, out);
}

objstore::result_t<objstore::ref_object_t>
s3_slot_store_t::get_ref(std::string_view branch)
{
    using namespace objstore;
    if (auto valid = validate_branch_name(branch); !valid)
        return std::unexpected(valid.error());
    auto chain = scan(directory(branch));
    if (!chain)
        return std::unexpected(chain.error());
    if (!chain->last)
        return std::unexpected(objstore::error_t{errc_t::not_found, "no first slot"});
    return std::move(chain->head);
}

objstore::result_t<objstore::ref_object_t>
s3_slot_store_t::get_ref_fast(std::string_view branch, std::uint64_t hint)
{
    using namespace objstore;
    if (auto valid = validate_branch_name(branch); !valid)
        return std::unexpected(valid.error());

    const auto    dir = directory(branch);
    std::uint64_t floor;
    {
        std::lock_guard lock(mu_);
        floor = seen_[dir];
    }

    struct observed_t {
        ref_object_t  obj;
        ref_head_t    head;
        std::uint64_t seq = 0;
    };

    constexpr auto                         max_slot     = std::numeric_limits<std::uint64_t>::max();
    constexpr auto                         half_max     = max_slot >> 1;
    std::uint64_t                          max_occupied = floor;
    std::uint64_t                          seq          = 0;
    std::map<std::uint64_t, observed_t>    occupied;
    std::map<std::uint64_t, std::uint64_t> missing_seq;

    auto probe = [&](std::uint64_t n) -> result_t<bool> {
        if (!n)
            return std::unexpected(objstore::error_t{errc_t::invalid_argument, "zero slot probe"});
        if (occupied.contains(n))
            return true;

        const auto key = dir + std::to_string(n);
        const auto r   = client_->ref_request("GET", key, {}, {}, {}, 4096);
        if (!r.ok || !r.range.empty())
            return std::unexpected(objstore::error_t{errc_t::io_error, "incomplete slot GET"});
        if (r.status == 404) {
            if (!missing(r, key))
                return std::unexpected(objstore::error_t{errc_t::io_error, "ambiguous slot absence"});
            if (n <= max_occupied)
                return std::unexpected(objstore::error_t{errc_t::corrupt, "missing slot history"});
            missing_seq[n] = ++seq;
            return false;
        }
        if (r.status != 200)
            return std::unexpected(objstore::error_t{errc_t::io_error, "unexpected slot GET status"});

        const auto bytes = std::as_bytes(std::span(r.body));
        const auto head  = decode_ref(bytes);
        if (!head)
            return std::unexpected(objstore::error_t{errc_t::corrupt, "invalid slot body"});
        if (!occupied.empty() && occupied.begin()->second.head.incarnation != head->incarnation)
            return std::unexpected(objstore::error_t{errc_t::corrupt, "broken slot lineage"});
        if (n > 1) {
            if (const auto prev = occupied.find(n - 1);
                prev != occupied.end() && (prev->second.head.incarnation != head->incarnation ||
                                           prev->second.head.generation == head->generation))
                return std::unexpected(objstore::error_t{errc_t::corrupt, "broken slot lineage"});
        }
        if (n < max_slot) {
            if (const auto next = occupied.find(n + 1);
                next != occupied.end() && (next->second.head.incarnation != head->incarnation ||
                                           next->second.head.generation == head->generation))
                return std::unexpected(objstore::error_t{errc_t::corrupt, "broken slot lineage"});
        }
        if (n == max_slot)
            return std::unexpected(objstore::error_t{errc_t::corrupt, "slot counter exhausted"});

        remember(dir, n);
        max_occupied = std::max(max_occupied, n);
        missing_seq.erase(n);
        ref_object_t obj;
        obj.body.assign(bytes.begin(), bytes.end());
        obj.version_token = namespace_ + "/" + key;
        occupied.emplace(n, observed_t{std::move(obj), *head, ++seq});
        return true;
    };

    std::uint64_t lo = 0;
    std::uint64_t hi = 0;

    const std::uint64_t initial = std::max<std::uint64_t>(1, std::max(floor, hint));
    auto                first   = probe(initial);
    if (!first)
        return std::unexpected(first.error());

    if (*first) {
        lo = initial;
    }
    else {
        hi = initial;
        for (std::uint64_t step = 1; hi > 1;) {
            const std::uint64_t candidate = hi > step ? hi - step : 1;
            auto                present   = probe(candidate);
            if (!present)
                return std::unexpected(present.error());
            if (*present) {
                lo = candidate;
                break;
            }
            hi   = candidate;
            step = step <= half_max ? (step << 1) : max_slot;
        }
        if (!lo) {
            if (max_occupied || !missing_seq.contains(1))
                return std::unexpected(objstore::error_t{errc_t::corrupt, "missing slot history"});
            return std::unexpected(objstore::error_t{errc_t::not_found, "no first slot"});
        }
    }

    for (;;) {
        for (std::uint64_t step = 1; hi <= lo;) {
            if (lo == max_slot)
                return std::unexpected(objstore::error_t{errc_t::corrupt, "slot counter exhausted"});
            const std::uint64_t candidate = step >= max_slot - lo ? max_slot : lo + step;
            auto                present   = probe(candidate);
            if (!present)
                return std::unexpected(present.error());
            if (*present) {
                lo   = candidate;
                step = step <= half_max ? (step << 1) : max_slot;
            }
            else {
                hi = candidate;
            }
        }

        while (hi - lo > 1) {
            const std::uint64_t mid     = lo + (hi - lo) / 2;
            auto                present = probe(mid);
            if (!present)
                return std::unexpected(present.error());
            if (*present)
                lo = mid;
            else
                hi = mid;
        }

        if (lo > 1 && !occupied.contains(lo - 1)) {
            auto prev = probe(lo - 1);
            if (!prev)
                return std::unexpected(prev.error());
            if (!*prev)
                return std::unexpected(objstore::error_t{errc_t::corrupt, "missing slot history"});
        }

        if (lo == max_slot)
            return std::unexpected(objstore::error_t{errc_t::corrupt, "slot counter exhausted"});
        const std::uint64_t cand_seq = occupied.at(lo).seq;
        const std::uint64_t succ     = lo + 1;
        const auto          miss_it  = missing_seq.find(succ);
        if (miss_it == missing_seq.end() || miss_it->second <= cand_seq) {
            auto succ_present = probe(succ);
            if (!succ_present)
                return std::unexpected(succ_present.error());
            if (*succ_present) {
                lo = succ;
                hi = 0;
                continue;
            }
        }

        if (lo < floor || (lo > 1 && !occupied.contains(lo - 1)))
            return std::unexpected(objstore::error_t{errc_t::corrupt, "missing slot history"});
        const auto confirmed = missing_seq.find(succ);
        if (confirmed == missing_seq.end() || confirmed->second <= cand_seq)
            return std::unexpected(objstore::error_t{errc_t::io_error, "unconfirmed slot absence"});
        return std::move(occupied.at(lo).obj);
    }
}

objstore::put_ref_result_t
s3_slot_store_t::put_ref(std::string_view branch, std::span<const std::byte> body,
                         const objstore::ref_condition_t &condition)
{
    using namespace objstore;
    if (!writer_)
        return {cas_outcome_t::failed_pre_cas, errc_t::unsupported, {}, "read-only slot client"};
    if (!validate_branch_name(branch) || !decode_ref(body))
        return {cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, {}, "bad slot or ref"};
    const auto  dir   = directory(branch);
    const auto *match = std::get_if<if_match_t>(&condition);
    if (match && !match->expected_token.starts_with(namespace_ + "/" + dir))
        return {cas_outcome_t::failed_pre_cas, errc_t::invalid_argument, {}, "wrong slot scope"};
    auto chain = scan(dir, match);
    if (!chain)
        return {cas_outcome_t::failed_pre_cas, chain.error().code, {}, chain.error().message};
    // The condition, NOT the latest observation, chooses the only permissible destination.
    // A delayed sender still contends for the occupied successor and receives 412.
    const auto        n   = chain->successor;
    const auto        key = dir + std::to_string(n);
    const std::string payload(reinterpret_cast<const char *>(body.data()), body.size());
    auto              reply = client_->ref_request("PUT", key, "*", {}, payload, 4096);
    if (reply.ok && reply.status == 412) {
        remember(dir, n);
        return {cas_outcome_t::lost, errc_t::precondition_failed, {}, "slot occupied"};
    }
    if (!reply.ok || reply.status != 200 || !reply.body.empty() || reply.etag.empty() ||
        !reply.range.empty() || n <= chain->last)
        return {cas_outcome_t::unknown, errc_t::uncertain, {}, "unexpected slot PUT response"};
    remember(dir, n);
    if (drop_next_ack) {
        drop_next_ack = false;
        return {cas_outcome_t::unknown, errc_t::uncertain, {}, "simulated lost slot acknowledgement"};
    }
    return {cas_outcome_t::ok, errc_t::ok, namespace_ + "/" + key, {}};
}

std::string
s3_slot_store_t::directory(std::string_view branch)
{
    return "lineage/slots/" + std::string(branch) + "/";
}

void
s3_slot_store_t::remember(const std::string &dir, std::uint64_t n)
{
    std::lock_guard lock(mu_);
    auto           &last = seen_[dir];
    last                 = std::max(last, n);
}

// Accept only the expected S3 error envelope, not a generic HTTP 404 or a
// NoSuchKey string embedded in a different error. Unknown shapes stop the scan.
bool
s3_slot_store_t::missing(const response_t &r, std::string_view key) const
{
    if (!r.version.empty() || !r.etag.empty())
        return false;
    const std::string          body(r.body.begin(), r.body.end());
    std::string_view           xml(body);
    constexpr std::string_view declaration = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
    const bool                 declared    = xml.starts_with(declaration);
    if (declared)
        xml.remove_prefix(declaration.size());
    while (!xml.empty() && (xml.front() == '\n' || xml.front() == '\r'))
        xml.remove_prefix(1);
    while (!xml.empty() && (xml.back() == '\n' || xml.back() == '\r'))
        xml.remove_suffix(1);
    if (xml == "<Error><Code>NoSuchKey</Code></Error>")
        return true;

    // Match the complete AWS form in wire order. Slot keys and IDs need no XML escapes.
    auto consume = [&](std::string_view token) {
        if (!xml.starts_with(token))
            return false;
        xml.remove_prefix(token.size());
        return true;
    };
    auto field = [&](std::string_view open, std::string_view close) {
        if (!consume(open))
            return false;
        const auto end = xml.find('<');
        if (!end || end == std::string_view::npos)
            return false;
        for (char c : xml.substr(0, end))
            if (c < '!' || c > '~' || c == '&' || c == '>')
                return false;
        xml.remove_prefix(end);
        return consume(close);
    };
    return declared &&
           consume("<Error><Code>NoSuchKey</Code>"
                   "<Message>The specified key does not exist.</Message>") &&
           consume("<Key>") && consume(run_root_) && consume(key) && consume("</Key>") &&
           field("<RequestId>", "</RequestId>") && field("<HostId>", "</HostId>") && xml == "</Error>";
}

objstore::result_t<s3_slot_store_t::chain_t>
s3_slot_store_t::scan(const std::string &dir, const objstore::if_match_t *match,
                      const objstore::frozen_ref_request_t *request)
{
    using namespace objstore;
    // Concurrent creates after scan start can legitimately race a missing GET.
    std::uint64_t floor;
    {
        std::lock_guard lock(mu_);
        floor = seen_[dir];
    }
    chain_t chain;
    if (match)
        chain.successor = 0;
    for (std::uint64_t i = 1; i; ++i) {
        const auto key = dir + std::to_string(i);
        const auto r   = client_->ref_request("GET", key, {}, {}, {}, 4096);
        if (!r.ok || !r.range.empty())
            return std::unexpected(objstore::error_t{errc_t::io_error, "incomplete slot GET"});
        if (r.status == 404) {
            if (!missing(r, key))
                return std::unexpected(objstore::error_t{errc_t::io_error, "ambiguous slot absence"});
            if (chain.last < floor || !chain.successor)
                return std::unexpected(objstore::error_t{errc_t::corrupt, "missing slot history"});
            return chain;
        }
        if (r.status != 200)
            return std::unexpected(objstore::error_t{errc_t::io_error, "unexpected slot GET status"});
        remember(dir, i);
        const auto bytes = std::as_bytes(std::span(r.body));
        const auto head  = decode_ref(bytes);
        if (!head)
            return std::unexpected(objstore::error_t{errc_t::corrupt, "invalid slot body"});
        if (request) {
            const auto &prior = request->prior();
            if (prior && prior->version_token == namespace_ + "/" + key && prior->head != *head)
                return std::unexpected(objstore::error_t{errc_t::corrupt, "changed predecessor"});
            if (i == chain.successor &&
                (prior ? head->tip_commit_id == request->head().tip_commit_id
                       : head->incarnation == request->head().incarnation) &&
                !std::ranges::equal(bytes, request->body()))
                return std::unexpected(objstore::error_t{errc_t::corrupt, "changed proposal"});
            if (chain.last) {
                const auto previous = decode_ref(chain.head.body).value();
                const auto commit   = read_commit(*this, format_hex64(head->tip_commit_id));
                if (!commit || commit->branch != request->branch() ||
                    commit->parent_id != previous.tip_commit_id ||
                    head->incarnation != previous.incarnation || head->generation == previous.generation)
                    return std::unexpected(objstore::error_t{errc_t::corrupt, "broken slot lineage"});
            }
        }
        chain.last = i;
        chain.head.body.assign(bytes.begin(), bytes.end());
        chain.head.version_token = namespace_ + "/" + key;
        if (match && match->expected_token == chain.head.version_token)
            chain.successor = i + 1;
    }
    return std::unexpected(objstore::error_t{errc_t::corrupt, "slot counter exhausted"});
}

} // namespace m7_s3
