#include <algorithm>
#include <cerrno>
#include <concepts>
#include <cstring>
#include <future>
#include <optional>
#include <utility>

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "head_trace.hpp"
#include "journal_test_hooks.hpp"
#include "objstore/publication_journal.hpp"
#ifdef OBJSTORE_WITH_S3
#include "s3_transport.hpp"
#endif

namespace objstore {
namespace {

constexpr std::string_view magic       = "OSJOURNL";
constexpr std::string_view prefix      = "intent-";
constexpr std::size_t      max_record  = 4 * 1024 * 1024;
constexpr std::size_t      max_objects = 4096;
constexpr std::size_t      max_text    = 4096;
using bytes_t                          = std::span<const std::byte>;

std::unexpected<error_t>
fail(errc_t code, std::string message)
{
    return std::unexpected(error_t{code, std::move(message)});
}

error_t
os_error(const char *what, int code = errno)
{
    return {errc_t::io_error, std::string(what) + ": " + std::generic_category().message(code)};
}

struct fd_t {
    int value;
    explicit fd_t(int fd) : value(fd)
    {
    }
    fd_t(const fd_t &) = delete;
    ~fd_t()
    {
        if (value >= 0)
            ::close(value);
    }
    int
    release() noexcept
    {
        return std::exchange(value, -1);
    }
};

struct temp_t {
    int                directory;
    const std::string &name;
    bool               linked = false;
    ~temp_t()
    {
        if (linked)
            ::unlinkat(directory, name.c_str(), 0);
    }
};

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
bool
inject(journal_test::step step) noexcept
{
    const int error = journal_test::fault ? journal_test::fault(step) : 0;
    if (error)
        errno = error;
    return error != 0;
}
#define JOURNAL_FAIL(point) inject(journal_test::step::point)
#else
#define JOURNAL_FAIL(step) false
#endif

bool
valid_binding(const journal_binding_t &binding)
{
    return !binding.store_namespace.empty() && binding.store_namespace.size() <= max_text &&
           !binding.store_namespace.contains('\0') && !is_all_zero(binding.lineage);
}

bool
valid_staged(const staged_object_t &object)
{
    if (is_all_zero(object.id) || object.version.size() > max_text)
        return false;
    switch (object.kind) {
        case immutable_kind_t::pack:
            return object.size >= k_pack_header_bytes + (1u << k_min_page_log2) + 4 &&
                   object.size <= k_max_pack_bytes;
        case immutable_kind_t::node:
            return valid_node_size(object.size);
        case immutable_kind_t::commit:
            return object.size >= k_commit_header_bytes + k_min_commit_var_bytes + k_commit_crc_bytes &&
                   object.size <= k_max_commit_bytes;
    }
    return false;
}

bool
consistent(const id128_t &op, publication_kind_t kind, const frozen_ref_request_t &request,
           std::span<const staged_object_t> objects)
{
    if (is_all_zero(op))
        return false;
    const bool advance = request.prior().has_value();
    if (advance && (request.prior()->version_token.size() > max_text ||
                    request.prior()->head.tip_commit_id == request.head().tip_commit_id))
        return false;
    const auto has_target = [&] {
        return std::ranges::any_of(objects, [&](const auto &object) {
            return object.kind == immutable_kind_t::commit && object.id == request.head().tip_commit_id;
        });
    };
    switch (kind) {
        case publication_kind_t::genesis:
            return !advance && has_target();
        case publication_kind_t::fork:
            return !advance;
        case publication_kind_t::advance:
            return advance && has_target();
    }
    return false;
}

std::string
final_name(const journal_binding_t &binding, const id128_t &op)
{
    return std::string(prefix) + format_hex32(binding.lineage) + '-' + format_hex32(op);
}

struct writer_t {
    std::vector<std::byte> data;
    template <std::unsigned_integral T>
    void
    number(T n)
    {
        for (std::size_t i = 0; i < sizeof(T); ++i)
            data.push_back(static_cast<std::byte>(n >> (8 * i)));
    }
    void
    raw(bytes_t value)
    {
        data.insert(data.end(), value.begin(), value.end());
    }
    void
    field(bytes_t value)
    {
        number(static_cast<std::uint32_t>(value.size()));
        raw(value);
    }
    void
    text(std::string_view value)
    {
        field(std::as_bytes(std::span(value)));
    }
};

struct reader_t {
    bytes_t remaining;
    bool    good = true;
    bytes_t
    take(std::size_t size)
    {
        if (!good || size > remaining.size()) {
            good = false;
            return {};
        }
        auto value = remaining.first(size);
        remaining  = remaining.subspan(size);
        return value;
    }
    template <std::unsigned_integral T>
    T
    number()
    {
        T          n     = 0;
        const auto bytes = take(sizeof(T));
        for (std::size_t i = 0; i < bytes.size(); ++i)
            n |= std::to_integer<T>(bytes[i]) << (8 * i);
        return n;
    }
    template <std::size_t N>
    std::array<std::uint8_t, N>
    fixed()
    {
        std::array<std::uint8_t, N> result{};
        auto                        bytes = take(N);
        if (good)
            std::memcpy(result.data(), bytes.data(), N);
        return result;
    }
    bytes_t
    field(std::size_t limit)
    {
        const auto size = number<std::uint32_t>();
        if (size > limit)
            good = false;
        return take(size);
    }
    std::string
    text(std::size_t limit)
    {
        const auto bytes = field(limit);
        return bytes.empty() ? std::string{}
                             : std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }
};

result_t<std::vector<std::byte>>
encode(const journal_binding_t &binding, const journal_intent_t &intent)
{
    const auto &[op, kind, request, objects] = intent;
    if (objects.size() > max_objects || !consistent(op, kind, request, objects))
        return fail(errc_t::invalid_argument, "inconsistent journal intent");
    writer_t out;
    out.raw(std::as_bytes(std::span(magic)));
    out.number<std::uint32_t>(1);
    out.text(binding.store_namespace);
    out.raw(std::as_bytes(std::span(binding.lineage)));
    out.raw(std::as_bytes(std::span(op)));
    out.number(static_cast<std::uint8_t>(kind));
    out.text(request.branch());
    out.field(request.body());
    // The advance condition's token and E0 are the same field, not two independent copies.
    if (const auto &prior = request.prior()) {
        out.number<std::uint8_t>(1);
        out.text(std::get<if_match_t>(request.condition()).expected_token);
        auto head = encode_ref(prior->head);
        if (!head)
            return std::unexpected(std::move(head.error()));
        out.field(*head);
    }
    else
        out.number<std::uint8_t>(0);
    out.number(static_cast<std::uint32_t>(objects.size()));
    for (const auto &object : objects) {
        if (!valid_staged(object))
            return fail(errc_t::invalid_argument, "invalid staged object metadata");
        if (out.data.size() + 1 + 32 + 8 + 4 + object.version.size() + sha256_t{}.size() > max_record)
            return fail(errc_t::invalid_argument, "journal record exceeds size limit");
        out.number(static_cast<std::uint8_t>(object.kind));
        out.raw(std::as_bytes(std::span(object.id)));
        out.number(object.size);
        out.text(object.version);
    }
    auto digest = sha256(out.data);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    out.raw(std::as_bytes(std::span(*digest)));
    return std::move(out.data);
}

result_t<journal_intent_t>
decode(bytes_t bytes, const journal_binding_t &binding, std::string_view name)
{
    constexpr auto checksum_size = sha256_t{}.size();
    if (bytes.size() < magic.size() + sizeof(std::uint32_t) + checksum_size || bytes.size() > max_record)
        return fail(errc_t::corrupt, "journal record size out of bounds");
    reader_t in{bytes.first(bytes.size() - checksum_size)};
    auto     digest = sha256(in.remaining);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    if (!std::ranges::equal(std::as_bytes(std::span(*digest)), bytes.last(checksum_size)))
        return fail(errc_t::corrupt, "journal checksum mismatch");
    if (!std::ranges::equal(in.take(magic.size()), std::as_bytes(std::span(magic))) ||
        in.number<std::uint32_t>() != 1)
        return fail(errc_t::corrupt, "unknown journal magic or format");
    const journal_binding_t found{in.text(max_text), in.fixed<16>()};
    const auto              op = in.fixed<16>();
    if (!in.good || found != binding || name != final_name(binding, op))
        return fail(errc_t::corrupt, "journal binding or filename mismatch");
    const auto                  kind      = static_cast<publication_kind_t>(in.number<std::uint8_t>());
    const auto                  branch    = in.text(255);
    const auto                  body      = in.field(k_ref_encoded_size);
    ref_condition_t             condition = if_none_match_star_t{};
    std::optional<loaded_ref_t> prior;
    switch (in.number<std::uint8_t>()) {
        case 0:
            break;
        case 1: {
            auto token = in.text(max_text);
            auto head  = decode_ref(in.field(k_ref_encoded_size));
            if (!head)
                return fail(errc_t::corrupt, "invalid prior head in journal");
            condition = if_match_t{token};
            prior     = loaded_ref_t{*head, std::move(token)};
            break;
        }
        default:
            return fail(errc_t::corrupt, "unknown journal condition");
    }
    auto           request          = frozen_ref_request_t::restore(branch, body, condition, prior);
    const auto     count            = in.number<std::uint32_t>();
    constexpr auto min_staged_bytes = 1 + 32 + 8 + 4;
    if (!request || !in.good || count > max_objects || count > in.remaining.size() / min_staged_bytes)
        return fail(errc_t::corrupt, "invalid journal request or staged count");
    std::vector<staged_object_t> objects;
    objects.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        staged_object_t object{static_cast<immutable_kind_t>(in.number<std::uint8_t>()), in.fixed<32>(),
                               in.number<std::uint64_t>(), in.text(max_text)};
        if (!in.good || !valid_staged(object) ||
            (!objects.empty() &&
             std::tie(objects.back().kind, objects.back().id) >= std::tie(object.kind, object.id)))
            return fail(errc_t::corrupt, "invalid or unordered staged metadata");
        objects.push_back(std::move(object));
    }
    if (!in.remaining.empty() || !consistent(op, kind, *request, objects))
        return fail(errc_t::corrupt, "inconsistent journal intent or trailing bytes");
    return journal_intent_t{op, kind, std::move(*request), std::move(objects)};
}

result_t<journal_intent_t>
read_record(int directory, const char *name, const journal_binding_t &binding, bool resync,
            const sha256_t *expected = nullptr)
{
    fd_t file(::openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file.value < 0 && errno == ENOENT)
        return fail(errc_t::not_found, "journal record absent");
    if (file.value < 0)
        return std::unexpected(os_error("open journal record"));
    struct stat st {};
    if (::fstat(file.value, &st) != 0)
        return std::unexpected(os_error("stat journal record"));
    if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 077) || st.st_nlink != 1 ||
        st.st_size < 0 || st.st_size > static_cast<off_t>(max_record))
        return fail(errc_t::corrupt, "unsafe journal record type, permissions or size");
    std::vector<std::byte> bytes(static_cast<std::size_t>(st.st_size));
    for (std::size_t pos = 0; pos < bytes.size();) {
        const auto n = ::read(file.value, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return std::unexpected(os_error("read journal record"));
        if (n == 0)
            return fail(errc_t::corrupt, "truncated journal record");
        pos += static_cast<std::size_t>(n);
    }
    std::byte extra;
    ssize_t   n;
    do {
        n = ::read(file.value, &extra, 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return std::unexpected(os_error("check journal record end"));
    if (n != 0)
        return fail(errc_t::corrupt, "journal record grew during read");
    auto record = decode(bytes, binding, name);
    if (!record)
        return record;
    if (expected &&
        !std::ranges::equal(std::as_bytes(std::span(*expected)), std::span(bytes).last(expected->size())))
        return fail(errc_t::corrupt, "installed journal intent changed");
    if (resync && (JOURNAL_FAIL(load_file_sync) || ::fsync(file.value) != 0))
        return std::unexpected(os_error("sync journal record"));
    if (::close(file.release()) != 0)
        return std::unexpected(os_error("close journal record"));
    if (resync && (JOURNAL_FAIL(load_dir_sync) || ::fsync(directory) != 0))
        return std::unexpected(os_error("sync journal directory"));
    return record;
}

} // namespace

void
staged_ledger_t::veto(error_t error)
{
    if (!error_)
        error_ = std::move(error);
}

result_t<void>
staged_ledger_t::record(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                        std::uint64_t intended_size, const put_receipt_t &receipt)
{
    return verify(store, kind, id, intended_size, &receipt);
}

result_t<void>
staged_ledger_t::record_reuse(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                              std::uint64_t intended_size)
{
    return verify(store, kind, id, intended_size, nullptr);
}

result_t<void>
staged_ledger_t::verify(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                        std::uint64_t intended_size, const put_receipt_t *receipt, bool immediate)
{
    if (error_)
        return std::unexpected(*error_);
    auto object = validate(store, kind, id, intended_size, receipt, nullptr, immediate);
    if (!object) {
        veto(std::move(object.error()));
        return std::unexpected(*error_);
    }
    return accept(std::move(*object));
}

result_t<void>
staged_ledger_t::admit(const staged_object_t &object) const
{
    const auto found = objects_.find(std::pair(object.kind, object.id));
    if (found != objects_.end() && found->second != object)
        return fail(errc_t::corrupt, "conflicting staged receipts");
    if (found == objects_.end() && objects_.size() >= max_objects)
        return fail(errc_t::invalid_argument, "too many staged objects");
    return {};
}

result_t<void>
staged_ledger_t::accept(staged_object_t object)
{
    if (auto admitted = admit(object); !admitted) {
        veto(std::move(admitted.error()));
        return std::unexpected(*error_);
    }
    objects_.try_emplace(std::pair(object.kind, object.id), std::move(object));
    return {};
}

result_t<staged_object_t>
staged_ledger_t::validate(object_store_t &store, immutable_kind_t kind, const sha256_t &id,
                          std::uint64_t intended_size, const put_receipt_t *receipt,
                          result_t<object_meta_t> *stat, bool immediate) const
{
    staged_object_t object{kind, id, intended_size, {}};
    const auto      hex = format_hex64(id);
    if (!valid_staged(object) || (receipt && (receipt->key != std::string(kind_prefix(kind)) + '/' + hex ||
                                              receipt->sha256 != id || receipt->size != intended_size)))
        return fail(errc_t::corrupt, "staged receipt does not match intended object");
    // A caller-supplied creation receipt can outlive its attempt. On full-readback stores
    // treat it as reuse, even on its first presentation. Only the writer knows it just PUT.
    const bool readback = receipt && receipt->created && store.full_creation_readback();
    if (immediate && readback && receipt->version.empty())
        return object; // accept() still checks ledger conflicts and capacity.
    auto meta = [&]() -> result_t<object_meta_t> {
        if (stat)
            return std::move(*stat);
        if (kind == immutable_kind_t::pack) {
            OBJSTORE_HT_STAT(OBJSTORE_HT_NO_IDS, "ledger_before", hex, intended_size);
            return store.stat_immutable(kind, hex);
        }
        return store.stat_immutable(kind, hex);
    }();
    if (!meta)
        return std::unexpected(std::move(meta.error()));
    if (meta->size != intended_size || meta->version.size() > max_text ||
        (receipt && meta->version != receipt->version))
        return fail(errc_t::corrupt, "staged object size or version mismatch");
    object.version = std::move(meta->version);
    if (auto admitted = admit(object); !admitted)
        return std::unexpected(std::move(admitted.error()));
    if (!receipt || !receipt->created || readback) {
        auto bytes = store.get_immutable(kind, hex, intended_size);
        if (!bytes)
            return std::unexpected(std::move(bytes.error()));
        auto digest = sha256(*bytes);
        if (!digest)
            return std::unexpected(std::move(digest.error()));
        if (*digest != id || bytes->size() != intended_size)
            return fail(errc_t::corrupt, "reused staged object does not match intended bytes");
        // Check again after the read; immutable version tokens must identify the same object.
        auto after = [&]() -> result_t<object_meta_t> {
            if (kind == immutable_kind_t::pack) {
                OBJSTORE_HT_STAT(OBJSTORE_HT_NO_IDS, "ledger_after", hex, intended_size);
                return store.stat_immutable(kind, hex);
            }
            return store.stat_immutable(kind, hex);
        }();
        if (!after)
            return std::unexpected(std::move(after.error()));
        if (after->version != object.version || after->size != intended_size)
            return fail(errc_t::corrupt, "reused staged object changed during verification");
    }
    return object;
}

result_t<void>
staged_ledger_t::record_sibling_pair(object_store_t &store, const write_object_result_t &first,
                                     const write_object_result_t &second)
{
    constexpr auto kind = immutable_kind_t::node;
    if (error_)
        return std::unexpected(*error_);

        // Only the two initial HEADs may overlap. No GET, digest or cache is shared between them.
        // The store capability already accounts for the calling thread's HTTP sink.
#ifdef OBJSTORE_WITH_S3
    const auto sink = m7_s3::current_http_sink();
#endif
    const auto                             first_hex  = format_hex64(first.id);
    const auto                             second_hex = format_hex64(second.id);
    std::future<result_t<object_meta_t>>   job;
    std::optional<result_t<object_meta_t>> stat_a, stat_b;
    try {
        if (store.concurrent_sibling_heads()) {
            try {
                job = std::async(std::launch::async, [&] {
#ifdef OBJSTORE_WITH_S3
                    // Sinks are thread-local. The store only opts in when this sink declared
                    // concurrent_heads, so the helper may carry the same callbacks.
                    struct restore_sink_t {
                        m7_s3::http_sink_t previous;
                        ~restore_sink_t()
                        {
                            m7_s3::set_http_sink(previous);
                        }
                    } restore{m7_s3::set_http_sink(sink)};
#endif
                    return store.stat_immutable(kind, second_hex);
                });
            }
            catch (...) {
                // A failed launch leaves the second HEAD to run serially below.
            }
        }
        stat_a = store.stat_immutable(kind, first_hex);
        stat_b = job.valid() ? job.get() : store.stat_immutable(kind, second_hex);
    }
    catch (...) {
        if (job.valid())
            job.wait();
        veto({errc_t::io_error, "sibling verification failed"});
        return std::unexpected(*error_);
    }

    // Serial order: the first is verified and recorded before the second is judged.
    try {
        auto one = validate(store, kind, first.id, first.encoded_size, &first.receipt, &*stat_a);
        if (!one) {
            veto(std::move(one.error()));
            return std::unexpected(*error_);
        }
        if (auto recorded = accept(std::move(*one)); !recorded)
            return recorded;
        auto two = validate(store, kind, second.id, second.encoded_size, &second.receipt, &*stat_b);
        if (!two) {
            veto(std::move(two.error()));
            return std::unexpected(*error_);
        }
        return accept(std::move(*two));
    }
    catch (...) {
        veto({errc_t::io_error, "sibling verification failed"});
        return std::unexpected(*error_);
    }
}

local_journal_t::local_journal_t(journal_binding_t binding) : binding_(std::move(binding))
{
}

local_journal_t::~local_journal_t()
{
    if (fd_ >= 0)
        ::close(fd_);
}

result_t<std::unique_ptr<local_journal_t>>
local_journal_t::open(const std::filesystem::path &directory, journal_binding_t binding)
{
    if (!valid_binding(binding) || directory.empty() || directory.native().contains('\0'))
        return fail(errc_t::invalid_argument, "invalid journal location or binding");
    fd_t fd(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd.value < 0)
        return std::unexpected(os_error("open journal directory"));
    struct stat st {};
    if (::fstat(fd.value, &st) != 0)
        return std::unexpected(os_error("stat journal directory"));
    if (st.st_uid != ::geteuid() || (st.st_mode & 077))
        return fail(errc_t::invalid_argument, "journal directory must be private and owned by caller");
    if (::flock(fd.value, LOCK_EX | LOCK_NB) != 0)
        return std::unexpected(os_error("lock journal directory"));
    auto journal = std::unique_ptr<local_journal_t>(new local_journal_t(std::move(binding)));
    journal->fd_ = fd.release();
    return journal;
}

result_t<void>
local_journal_t::persist(const id128_t &op, publication_kind_t kind, const frozen_ref_request_t &request,
                         const staged_ledger_t &ledger, sha256_t *digest)
{
    if (uncertain_)
        return fail(errc_t::uncertain, "journal fenced by an uncertain directory update");
    if (ledger.error_)
        return std::unexpected(*ledger.error_);
    journal_intent_t intent{op, kind, request, {}};
    intent.staged.reserve(ledger.objects_.size());
    for (const auto &[key, value] : ledger.objects_)
        intent.staged.push_back(value);
    auto bytes = encode(binding_, intent);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    const auto target = final_name(binding_, op);
    auto       nonce  = mint_id128();
    if (!nonce)
        return std::unexpected(std::move(nonce.error()));
    const auto tmp_name = ".intent-tmp-" + format_hex32(*nonce);
    temp_t     temp{fd_, tmp_name};
    fd_t file(::openat(fd_, tmp_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (file.value < 0)
        return std::unexpected(os_error("create journal temporary"));
    temp.linked = true;
    for (std::size_t pos = 0; pos < bytes->size();) {
        auto count = bytes->size() - pos;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        if (journal_test::write_limit)
            count = std::min(count, journal_test::write_limit);
#endif
        const auto n = JOURNAL_FAIL(write) ? -1 : ::write(file.value, bytes->data() + pos, count);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return std::unexpected(os_error("write journal temporary", n == 0 ? EIO : errno));
        pos += static_cast<std::size_t>(n);
    }
    // Restore owner access masked by umask before syncing the file metadata.
    if (::fchmod(file.value, 0600) != 0)
        return std::unexpected(os_error("set journal temporary permissions"));
    if (JOURNAL_FAIL(file_sync) || ::fsync(file.value) != 0)
        return std::unexpected(os_error("sync journal temporary"));
    const int closed = ::close(file.release());
    if (JOURNAL_FAIL(close) || closed != 0)
        return std::unexpected(os_error("close journal temporary"));
    if (JOURNAL_FAIL(install) ||
        ::renameat2(fd_, tmp_name.c_str(), fd_, target.c_str(), RENAME_NOREPLACE) != 0 ||
        JOURNAL_FAIL(install_after_rename)) {
        const int error = errno;
        if (error == EEXIST)
            return fail(errc_t::conflict, "journal intent name already exists");
        if (error == EIO) {
            // EIO can leave the final name installed. Preserve it for recovery and fence this owner.
            uncertain_   = true;
            auto outcome = os_error("journal intent install outcome uncertain", error);
            outcome.code = errc_t::uncertain;
            return std::unexpected(std::move(outcome));
        }
        return std::unexpected(os_error("install journal intent", error));
    }
    temp.linked = false;
    if (!JOURNAL_FAIL(directory_sync) && ::fsync(fd_) == 0) {
        (void)JOURNAL_FAIL(durable);
        if (digest)
            std::memcpy(digest->data(), bytes->data() + bytes->size() - digest->size(), digest->size());
        return {};
    }

    // Do not allocate until the rollback has either become durable or fenced the owner.
    const int sync_error = errno;
    if (JOURNAL_FAIL(rollback_unlink) || ::unlinkat(fd_, target.c_str(), 0) != 0 ||
        JOURNAL_FAIL(rollback_sync) || ::fsync(fd_) != 0) {
        uncertain_ = true;
        auto error = os_error("journal rollback not proven durable");
        error.code = errc_t::uncertain;
        return std::unexpected(std::move(error));
    }
    return std::unexpected(os_error("sync installed journal intent (rolled back)", sync_error));
}

result_t<journal_intent_t>
local_journal_t::load(const id128_t &op) const
{
    if (uncertain_)
        return fail(errc_t::uncertain, "journal fenced by an uncertain directory update");
    return read_record(fd_, final_name(binding_, op).c_str(), binding_, true);
}

result_t<journal_intent_t>
local_journal_t::load(const id128_t &op, const sha256_t &installed) const
{
    if (uncertain_)
        return fail(errc_t::uncertain, "journal fenced by an uncertain directory update");
    return read_record(fd_, final_name(binding_, op).c_str(), binding_, true, &installed);
}

bool
local_journal_t::matches(const id128_t &op, const sha256_t &digest) const noexcept
try {
    return !uncertain_ && read_record(fd_, final_name(binding_, op).c_str(), binding_, true, &digest);
}
catch (...) {
    return false;
}

bool
local_journal_t::remove_resolved(const id128_t &op)
{
    if (uncertain_)
        return false;
    const auto name = final_name(binding_, op);
    if (JOURNAL_FAIL(retire_unlink) || ::unlinkat(fd_, name.c_str(), 0) != 0) {
        uncertain_ = errno == EIO;
        return false;
    }
    uncertain_ = JOURNAL_FAIL(retire_sync) || ::fsync(fd_) != 0;
    return !uncertain_;
}

journal_scan_t
local_journal_t::scan() const
{
    journal_scan_t result;
    if (uncertain_)
        result.issues.push_back({{}, {errc_t::uncertain, "journal fenced by an uncertain directory update"}});
    // A new open file description gives each scan its own directory offset.
    fd_t fd(::openat(fd_, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.value < 0) {
        result.issues.push_back({{}, os_error("open journal scan")});
        return result;
    }
    DIR *raw = ::fdopendir(fd.value);
    if (!raw) {
        result.issues.push_back({{}, os_error("start journal scan")});
        return result;
    }
    fd.release();
    std::unique_ptr<DIR, decltype([](DIR *dir) { ::closedir(dir); })> dir(raw);
    for (;;) {
        errno             = 0;
        const auto *entry = ::readdir(dir.get());
        if (!entry) {
            if (errno)
                result.issues.push_back({{}, os_error("read journal directory")});
            break;
        }
        const std::string_view name(entry->d_name);
        if (!name.starts_with(prefix))
            continue;
        auto record = read_record(fd_, entry->d_name, binding_, false);
        if (record)
            result.intents.push_back(std::move(*record));
        else
            result.issues.push_back({std::string(name), std::move(record.error())});
    }
    if (::closedir(dir.release()) != 0)
        result.issues.push_back({{}, os_error("close journal scan")});
    // A previous owner may have unlinked a final name but failed to sync it.
    // Do not certify a complete retention inventory until the observed names are durable.
    if (JOURNAL_FAIL(scan_sync) || ::fsync(fd_) != 0)
        result.issues.push_back({{}, os_error("sync journal inventory")});
    return result;
}

} // namespace objstore
