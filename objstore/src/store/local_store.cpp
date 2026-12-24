#include "objstore/local_store.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "objstore/format.hpp"
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
#include "objstore/test_hooks.hpp"
#endif

namespace objstore {
namespace {

namespace fs    = std::filesystem;
using failure_t = std::unexpected<error_t>;

constexpr int         directory_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
constexpr int         read_flags      = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
constexpr auto        io_chunk_max    = static_cast<std::size_t>(std::numeric_limits<ssize_t>::max());
constexpr auto        sequence_magic  = std::string_view{"H5OSSEQ1"};
constexpr auto        binding_magic   = std::string_view{"H5OSTOK1"};
constexpr std::size_t sequence_size   = 20;
constexpr std::size_t binding_size    = 60;

failure_t
fail(errc_t code, const char *message)
{
    return std::unexpected(error_t{code, message});
}

failure_t
os_error(const char *operation, int saved_errno, errc_t code = errc_t::io_error)
{
    return std::unexpected(
        error_t{code, std::string(operation) + ": " + std::generic_category().message(saved_errno)});
}

class fd_t {
  public:
    explicit fd_t(int fd = -1) noexcept : fd_(fd)
    {
    }
    ~fd_t()
    {
        if (fd_ >= 0)
            ::close(fd_);
    }

    fd_t(const fd_t &)            = delete;
    fd_t &operator=(const fd_t &) = delete;
    fd_t(fd_t &&other) noexcept : fd_(other.release())
    {
    }
    fd_t &
    operator=(fd_t &&other) noexcept
    {
        std::swap(fd_, other.fd_);
        return *this;
    }

    int
    get() const noexcept
    {
        return fd_;
    }
    int
    release() noexcept
    {
        return std::exchange(fd_, -1);
    }

    result_t<void>
    close_checked()
    {
        if (fd_ >= 0 && ::close(release()) != 0) {
            const int saved_errno = errno;
            return os_error("close", saved_errno);
        }
        return {};
    }

  private:
    int fd_;
};

result_t<fd_t>
open_dir(int parent, const char *name, errc_t on_missing, bool follow = false)
{
    const int fd = ::openat(parent, name, directory_flags | (follow ? 0 : O_NOFOLLOW));
    if (fd < 0) {
        const int saved_errno = errno;
        return os_error(name, saved_errno, saved_errno == ENOENT ? on_missing : errc_t::io_error);
    }
    return fd_t(fd);
}

result_t<struct stat>
stat_fd(int fd)
{
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        const int saved_errno = errno;
        return os_error("fstat", saved_errno);
    }
    return st;
}

struct regular_file_t {
    fd_t        fd;
    struct stat st;

    std::uint64_t
    size() const noexcept
    {
        return static_cast<std::uint64_t>(st.st_size);
    }
    std::uint64_t
    inode() const noexcept
    {
        return static_cast<std::uint64_t>(st.st_ino);
    }
};

result_t<regular_file_t>
open_regular(int parent, const char *name)
{
    fd_t fd(::openat(parent, name, read_flags));
    if (fd.get() < 0) {
        const int saved_errno = errno;
        return os_error(name, saved_errno, saved_errno == ENOENT ? errc_t::not_found : errc_t::io_error);
    }
    auto st = stat_fd(fd.get());
    if (!st)
        return std::unexpected(std::move(st.error()));
    if (!S_ISREG(st->st_mode) || st->st_size < 0)
        return fail(errc_t::io_error, "expected a regular file with nonnegative size");
    return regular_file_t{std::move(fd), *st};
}

result_t<void>
sync_fd(int fd, const char *operation)
{
    if (::fsync(fd) != 0) {
        const int saved_errno = errno;
        return os_error(operation, saved_errno);
    }
    return {};
}

result_t<void>
write_all(int fd, std::span<const std::byte> bytes)
{
    while (!bytes.empty()) {
        const auto n = ::write(fd, bytes.data(), std::min(bytes.size(), io_chunk_max));
        if (n < 0) {
            const int saved_errno = errno;
            if (saved_errno == EINTR)
                continue;
            return os_error("write staged file", saved_errno);
        }
        if (n == 0)
            return fail(errc_t::io_error, "write made no progress");
        bytes = bytes.subspan(static_cast<std::size_t>(n));
    }
    return {};
}

result_t<void>
pread_exact(int fd, std::uint64_t offset, std::span<std::byte> bytes)
{
    while (!bytes.empty()) {
        const auto n =
            ::pread(fd, bytes.data(), std::min(bytes.size(), io_chunk_max), static_cast<off_t>(offset));
        if (n < 0) {
            const int saved_errno = errno;
            if (saved_errno == EINTR)
                continue;
            return os_error("pread", saved_errno);
        }
        if (n == 0)
            return fail(errc_t::short_object, "file ended during read");
        offset += static_cast<std::uint64_t>(n);
        bytes = bytes.subspan(static_cast<std::size_t>(n));
    }
    return {};
}

bool
valid_range(std::uint64_t offset, std::size_t len) noexcept
{
    constexpr auto max_offset = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
    return offset <= max_offset && len <= max_offset - offset;
}

bool
range_fits(std::uint64_t size, std::uint64_t offset, std::size_t len) noexcept
{
    return offset <= size && len <= size - offset;
}

struct dir_identity_t {
    dev_t device;
    ino_t inode;

    bool operator==(const dir_identity_t &) const noexcept = default;
};

result_t<dir_identity_t>
dir_identity(int fd)
{
    auto st = stat_fd(fd);
    if (!st)
        return std::unexpected(std::move(st.error()));
    if (!S_ISDIR(st->st_mode))
        return fail(errc_t::io_error, "expected a directory");
    return dir_identity_t{st->st_dev, st->st_ino};
}

result_t<bool>
ancestor_includes(int start_fd, dir_identity_t start, dir_identity_t sought)
{
    fd_t current;
    int  current_fd = start_fd;
    for (;;) {
        if (start == sought)
            return true;
        auto parent = open_dir(current_fd, "..", errc_t::io_error, true);
        if (!parent)
            return std::unexpected(std::move(parent.error()));
        auto identity = dir_identity(parent->get());
        if (!identity)
            return std::unexpected(std::move(identity.error()));
        if (*identity == start)
            return false;
        start      = *identity;
        current    = std::move(*parent);
        current_fd = current.get();
    }
}

result_t<void>
check_disjoint(int lineage_fd, dir_identity_t lineage, int external_fd, dir_identity_t external,
               bool lineage_exists)
{
    auto inside = ancestor_includes(lineage_fd, lineage, external);
    if (!inside)
        return std::unexpected(std::move(inside.error()));
    if (!*inside && lineage_exists)
        inside = ancestor_includes(external_fd, external, lineage);
    if (!inside)
        return std::unexpected(std::move(inside.error()));
    if (*inside)
        return fail(errc_t::invalid_argument, "lineage and external roots overlap");
    return {};
}

// Preserve actual POSIX resolution (in particular, symlink/.. is not lexical).
result_t<fd_t>
existing_ancestor(const fs::path &path)
{
    if (path.filename() == "..")
        return fail(errc_t::io_error, "missing lineage prefix before '..'");
    for (auto candidate = path.parent_path();; candidate = candidate.parent_path()) {
        auto dir = open_dir(AT_FDCWD, candidate.c_str(), errc_t::not_found, true);
        if (dir || dir.error().code != errc_t::not_found)
            return dir;
        if (candidate.filename() == ".." || candidate == candidate.root_path())
            return fail(errc_t::io_error, "cannot resolve lineage parent directory");
    }
}

enum class layout_dir_t { packs, nodes, commits, refs, tmp, meta, tokens };
constexpr std::array layout_names{"packs", "nodes", "commits", "refs", ".tmp", ".meta", "tokens"};
constexpr std::array top_level_dirs{layout_dir_t::packs, layout_dir_t::nodes, layout_dir_t::commits,
                                    layout_dir_t::refs,  layout_dir_t::tmp,   layout_dir_t::meta};
constexpr std::array data_dirs{layout_dir_t::refs, layout_dir_t::tokens, layout_dir_t::packs,
                               layout_dir_t::nodes, layout_dir_t::commits};

const char *
layout_name(layout_dir_t dir) noexcept
{
    return layout_names[static_cast<std::size_t>(dir)];
}

struct lineage_t {
    fd_t           root;
    dir_identity_t root_id;

    result_t<fd_t> open_layout(layout_dir_t dir, errc_t on_missing = errc_t::corrupt) const;
    result_t<void> fsync_dir(layout_dir_t dir) const;
    result_t<void> make_lineage_durable() const;
    result_t<void> prepare_layout(bool create) const;
    result_t<bool> has_counter() const;
    result_t<bool> has_data() const;
    result_t<fd_t> open_lock() const;
};

result_t<fs::path>
lineage_path(const fs::path &root)
{
    std::error_code ec;
    auto            path = fs::absolute(root, ec);
    if (ec)
        return os_error("resolve absolute lineage path", ec.value());
    // Neither trailing separators nor '/.' may hide a final symlink. The path
    // is absolute, so '.' denotes the current directory. Never fold symlink/..
    while (path != path.root_path() && (path.filename().empty() || path.filename() == "."))
        path = path.parent_path();
    return path;
}

result_t<lineage_t>
open_lineage(const fs::path &root, errc_t on_missing)
{
    auto fd = open_dir(AT_FDCWD, root.c_str(), on_missing);
    if (!fd)
        return std::unexpected(std::move(fd.error()));
    auto identity = dir_identity(fd->get());
    if (!identity)
        return std::unexpected(std::move(identity.error()));
    return lineage_t{std::move(*fd), *identity};
}

result_t<fd_t>
lineage_t::open_layout(layout_dir_t dir, errc_t on_missing) const
{
    fd_t meta;
    if (dir == layout_dir_t::tokens) {
        auto opened = open_layout(layout_dir_t::meta, on_missing);
        if (!opened)
            return std::unexpected(std::move(opened.error()));
        meta = std::move(*opened);
    }
    auto fd = open_dir(meta.get() < 0 ? root.get() : meta.get(), layout_name(dir), on_missing);
    if (!fd)
        return std::unexpected(std::move(fd.error()));
    auto identity = dir_identity(fd->get());
    if (!identity)
        return std::unexpected(std::move(identity.error()));
    if (identity->device != root_id.device)
        return fail(errc_t::io_error, "lineage layout crosses filesystem devices");
    if (auto closed = meta.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    return fd;
}

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
using test_hooks::fsync_target_t;
// In layout_dir_t order. Staging names are not durability targets.
constexpr std::array<std::optional<fsync_target_t>, layout_names.size()> layout_sync_targets{
    fsync_target_t::packs, fsync_target_t::nodes, fsync_target_t::commits, fsync_target_t::refs,
    std::nullopt,          fsync_target_t::meta,  fsync_target_t::tokens};
#endif

result_t<void>
lineage_t::fsync_dir(layout_dir_t dir) const
{
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    const auto target = layout_sync_targets[static_cast<std::size_t>(dir)];
    if (target && test_hooks::detail::on_fsync_dir(*target))
        return os_error("fsync directory (injected)", EIO);
#endif
    auto fd = open_layout(dir);
    if (!fd)
        return std::unexpected(std::move(fd.error()));
    if (auto synced = sync_fd(fd->get(), layout_name(dir)); !synced)
        return synced;
    return fd->close_checked();
}

result_t<void>
lineage_t::make_lineage_durable() const
{
    if (auto synced = fsync_dir(layout_dir_t::meta); !synced)
        return synced;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    if (test_hooks::detail::on_fsync_dir(fsync_target_t::lineage_root))
        return os_error("fsync lineage root (injected)", EIO);
#endif
    if (auto synced = sync_fd(root.get(), "fsync lineage root"); !synced)
        return synced;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    if (test_hooks::detail::on_fsync_dir(fsync_target_t::lineage_parent))
        return os_error("fsync lineage parent (injected)", EIO);
#endif
    // Resolve the actual parent even if the configured path ends in '.' or '..'.
    auto fd = open_dir(root.get(), "..", errc_t::io_error, true);
    if (!fd)
        return std::unexpected(std::move(fd.error()));
    if (auto synced = sync_fd(fd->get(), "fsync lineage parent"); !synced)
        return synced;
    return fd->close_checked();
}

result_t<void>
ensure_dir(int parent, const char *name)
{
    if (::mkdirat(parent, name, 0755) != 0) {
        const int saved_errno = errno;
        if (saved_errno != EEXIST)
            return os_error(name, saved_errno);
    }
    return {};
}

result_t<void>
lineage_t::prepare_layout(bool create) const
{
    for (auto dir : top_level_dirs) {
        if (create) {
            if (auto ensured = ensure_dir(root.get(), layout_name(dir)); !ensured)
                return ensured;
        }
        auto fd = open_layout(dir);
        if (!fd)
            return std::unexpected(std::move(fd.error()));
        if (create && dir == layout_dir_t::meta) {
            if (auto ensured = ensure_dir(fd->get(), layout_name(layout_dir_t::tokens)); !ensured)
                return ensured;
        }
        if (auto closed = fd->close_checked(); !closed)
            return closed;
    }
    auto tokens = open_layout(layout_dir_t::tokens);
    if (!tokens)
        return std::unexpected(std::move(tokens.error()));
    return tokens->close_checked();
}

result_t<bool>
lineage_t::has_counter() const
{
    auto meta = open_layout(layout_dir_t::meta, errc_t::not_found);
    if (!meta) {
        if (meta.error().code == errc_t::not_found)
            return false;
        return std::unexpected(std::move(meta.error()));
    }
    struct stat st {};
    const int   rc = ::fstatat(meta->get(), "token_seq", &st, AT_SYMLINK_NOFOLLOW);
    if (rc != 0) {
        const int saved_errno = errno;
        if (saved_errno != ENOENT)
            return os_error("probe token_seq", saved_errno);
    }
    if (auto closed = meta->close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    return rc == 0;
}

result_t<bool>
dir_has_entries(fd_t fd)
{
    DIR *dir = ::fdopendir(fd.get());
    if (!dir) {
        const int saved_errno = errno;
        return os_error("fdopendir", saved_errno);
    }
    fd.release(); // closedir owns the descriptor now.
    for (;;) {
        errno                   = 0;
        const auto *entry       = ::readdir(dir);
        const int   saved_errno = errno;
        if (entry && (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0))
            continue;
        const bool found = entry != nullptr;
        if (::closedir(dir) != 0) {
            const int close_errno = errno;
            if (found || saved_errno == 0)
                return os_error("closedir", close_errno);
        }
        if (!found && saved_errno != 0)
            return os_error("readdir", saved_errno);
        return found;
    }
}

result_t<bool>
lineage_t::has_data() const
{
    bool found = false;
    for (auto dir : data_dirs) {
        auto fd = open_layout(dir, errc_t::not_found);
        if (!fd) {
            if (fd.error().code == errc_t::not_found)
                continue;
            return std::unexpected(std::move(fd.error()));
        }
        auto nonempty = dir_has_entries(std::move(*fd));
        if (!nonempty)
            return std::unexpected(std::move(nonempty.error()));
        found = found || *nonempty;
    }
    return found;
}

result_t<fd_t>
lineage_t::open_lock() const
{
    fd_t lock(::openat(root.get(), ".lock", O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0644));
    if (lock.get() < 0) {
        const int saved_errno = errno;
        return os_error("open .lock", saved_errno);
    }
    auto st = stat_fd(lock.get());
    if (!st)
        return std::unexpected(std::move(st.error()));
    if (!S_ISREG(st->st_mode) || st->st_dev != root_id.device)
        return fail(errc_t::io_error, "expected .lock to be a regular file on the lineage device");
    return lock;
}

// Only this call's staging file is cleaned up. Never sweep .tmp: another
// opener or an immutable writer can stage without holding the lineage lock.
struct staged_file_t {
    fd_t          dir;
    std::string   name;
    std::uint64_t inode  = 0;
    bool          linked = false;

    explicit staged_file_t(fd_t tmp) : dir(std::move(tmp))
    {
    }
    staged_file_t(staged_file_t &&other) noexcept
        : dir(std::move(other.dir)), name(std::move(other.name)), inode(other.inode),
          linked(std::exchange(other.linked, false))
    {
    }
    ~staged_file_t()
    {
        discard();
    }

    // Consume the name even on failure: unlinkat must not be retried on EINTR.
    int
    discard() noexcept
    {
        if (std::exchange(linked, false) && ::unlinkat(dir.get(), name.c_str(), 0) != 0)
            return errno;
        return 0;
    }
};

result_t<staged_file_t>
stage_temp_file(const lineage_t &lineage, std::span<const std::byte> bytes, bool record_inode = false)
{
    auto tmp = lineage.open_layout(layout_dir_t::tmp);
    if (!tmp)
        return std::unexpected(std::move(tmp.error()));
    staged_file_t                     staged(std::move(*tmp));
    static std::atomic<std::uint64_t> counter{0};
    const auto                        prefix = "tmp." + std::to_string(::getpid()) + ".";
    for (;;) {
        staged.name = prefix + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
        fd_t file(::openat(staged.dir.get(), staged.name.c_str(),
                           O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0644));
        if (file.get() < 0) {
            const int saved_errno = errno;
            if (saved_errno == EEXIST)
                continue;
            return os_error("create staged file", saved_errno,
                            saved_errno == ENOENT ? errc_t::corrupt : errc_t::io_error);
        }
        staged.linked = true;
        if (auto written = write_all(file.get(), bytes); !written)
            return std::unexpected(std::move(written.error()));
        if (auto synced = sync_fd(file.get(), "fsync staged file"); !synced)
            return std::unexpected(std::move(synced.error()));
        if (record_inode) {
            auto st = stat_fd(file.get());
            if (!st)
                return std::unexpected(std::move(st.error()));
            staged.inode = static_cast<std::uint64_t>(st->st_ino);
        }
        if (auto closed = file.close_checked(); !closed)
            return std::unexpected(std::move(closed.error()));
        return staged;
    }
}

// Distinguish a missing layout directory from a missing staging name.
errc_t
install_error(const lineage_t &lineage, layout_dir_t target, int saved_errno)
{
    if (saved_errno == ENOENT) {
        for (auto dir : {layout_dir_t::tmp, target}) {
            auto fd = lineage.open_layout(dir);
            if (!fd && fd.error().code == errc_t::corrupt)
                return errc_t::corrupt;
        }
    }
    return errc_t::io_error;
}

result_t<void>
replace_metadata(const lineage_t &lineage, layout_dir_t dir, const char *name,
                 std::span<const std::byte> bytes)
{
    auto staged = stage_temp_file(lineage, bytes);
    if (!staged)
        return std::unexpected(std::move(staged.error()));
    auto target = lineage.open_layout(dir);
    if (!target)
        return std::unexpected(std::move(target.error()));
    if (::renameat(staged->dir.get(), staged->name.c_str(), target->get(), name) != 0) {
        const int saved_errno = errno;
        return os_error("rename metadata", saved_errno, install_error(lineage, dir, saved_errno));
    }
    staged->linked = false;
    if (auto closed = target->close_checked(); !closed)
        return closed;
    return lineage.fsync_dir(dir);
}

void
store_le(std::span<std::byte> field, std::uint64_t value) noexcept
{
    for (auto &byte : field) {
        byte = static_cast<std::byte>(value & 0xff);
        value >>= 8;
    }
}

std::uint64_t
load_le(std::span<const std::byte> field) noexcept
{
    std::uint64_t value = 0;
    for (auto it = field.rbegin(); it != field.rend(); ++it)
        value = (value << 8) | std::to_integer<std::uint64_t>(*it);
    return value;
}

std::array<std::byte, sequence_size>
sequence_record(std::uint64_t last_seq)
{
    std::array<std::byte, sequence_size> bytes{};
    auto                                 out = std::span(bytes);
    std::memcpy(out.data(), sequence_magic.data(), sequence_magic.size());
    store_le(out.subspan<8, 8>(), last_seq);
    store_le(out.subspan<16, 4>(), crc32c(out.first<16>()));
    return bytes;
}

std::array<std::byte, binding_size>
binding_record(std::uint64_t seq, std::uint64_t inode, const sha256_t &digest)
{
    std::array<std::byte, binding_size> bytes{};
    auto                                out = std::span(bytes);
    std::memcpy(out.data(), binding_magic.data(), binding_magic.size());
    store_le(out.subspan<8, 8>(), seq);
    store_le(out.subspan<16, 8>(), inode);
    std::memcpy(out.data() + 24, digest.data(), digest.size());
    store_le(out.subspan<56, 4>(), crc32c(out.first<56>()));
    return bytes;
}

template <std::size_t N>
result_t<std::array<std::byte, N>>
read_record(regular_file_t file, std::string_view magic)
{
    if (file.size() != N)
        return fail(errc_t::corrupt, "invalid metadata record size");
    std::array<std::byte, N> bytes{};
    const auto               fields = std::span(bytes).template first<N - 4>();
    if (auto read = pread_exact(file.fd.get(), 0, bytes); !read) {
        if (read.error().code == errc_t::short_object)
            return fail(errc_t::corrupt, "truncated metadata record");
        return std::unexpected(std::move(read.error()));
    }
    if (auto closed = file.fd.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    if (std::memcmp(bytes.data(), magic.data(), magic.size()) != 0 ||
        crc32c(fields) != load_le(std::span(bytes).template last<4>()))
        return fail(errc_t::corrupt, "invalid metadata record magic or checksum");
    return bytes;
}

result_t<std::uint64_t>
read_token_seq(const lineage_t &lineage)
{
    auto meta = lineage.open_layout(layout_dir_t::meta);
    if (!meta)
        return std::unexpected(std::move(meta.error()));
    auto file = open_regular(meta->get(), "token_seq");
    if (!file) {
        if (file.error().code == errc_t::not_found)
            return fail(errc_t::corrupt, "missing token_seq");
        return std::unexpected(std::move(file.error()));
    }
    if (auto closed = meta->close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    auto bytes = read_record<sequence_size>(std::move(*file), sequence_magic);
    if (!bytes)
        return std::unexpected(std::move(bytes.error()));
    return load_le(std::span(*bytes).subspan<8, 8>());
}

result_t<std::uint64_t>
allocate_next_token(const lineage_t &lineage)
{
    auto last = read_token_seq(lineage);
    if (!last)
        return last;
    if (*last == std::numeric_limits<std::uint64_t>::max())
        return fail(errc_t::io_error, "token sequence exhausted");
    const auto next = *last + 1;
    if (auto installed = replace_metadata(lineage, layout_dir_t::meta, "token_seq", sequence_record(next));
        !installed)
        return std::unexpected(std::move(installed.error()));
    return next;
}

std::string
format_token(std::uint64_t seq)
{
    constexpr std::string_view hex = "0123456789abcdef";
    std::string                token(17, 'v');
    for (std::size_t i = token.size() - 1; i > 0; --i) {
        token[i] = hex[seq & 0xf];
        seq >>= 4;
    }
    return token;
}

struct ref_snapshot_t {
    std::uint64_t                 last_seq;
    std::optional<regular_file_t> file;
};

result_t<ref_snapshot_t>
ref_recovery_barrier(const lineage_t &lineage, const char *branch)
{
    auto refs = lineage.open_layout(layout_dir_t::refs);
    if (!refs)
        return std::unexpected(std::move(refs.error()));
    auto tokens = lineage.open_layout(layout_dir_t::tokens);
    if (!tokens)
        return std::unexpected(std::move(tokens.error()));
    if (auto closed = tokens->close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    auto last_seq = read_token_seq(lineage);
    if (!last_seq)
        return std::unexpected(std::move(last_seq.error()));

    auto file = open_regular(refs->get(), branch);
    if (file) {
        if (file->size() > k_max_ref_bytes)
            return fail(errc_t::corrupt, "stored ref exceeds the size ceiling");
        if (auto synced = sync_fd(file->fd.get(), "fsync ref file"); !synced)
            return std::unexpected(std::move(synced.error()));
    }
    else if (file.error().code != errc_t::not_found)
        return std::unexpected(std::move(file.error()));
    if (auto closed = refs->close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));

    if (auto synced = lineage.fsync_dir(layout_dir_t::refs); !synced)
        return std::unexpected(std::move(synced.error()));
    if (auto synced = lineage.fsync_dir(layout_dir_t::tokens); !synced)
        return std::unexpected(std::move(synced.error()));
    ref_snapshot_t snapshot{*last_seq, std::nullopt};
    if (file)
        snapshot.file.emplace(std::move(*file));
    return snapshot;
}

result_t<ref_object_t>
read_or_repair_tok(const lineage_t &lineage, const char *branch, regular_file_t file, std::uint64_t last_seq)
{
    std::vector<std::byte> body(static_cast<std::size_t>(file.size()));
    if (auto read = pread_exact(file.fd.get(), 0, body); !read)
        return std::unexpected(std::move(read.error()));
    if (auto closed = file.fd.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    auto digest = sha256(body);
    if (!digest)
        return std::unexpected(std::move(digest.error()));

    auto tokens = lineage.open_layout(layout_dir_t::tokens);
    if (!tokens)
        return std::unexpected(std::move(tokens.error()));
    auto binding = open_regular(tokens->get(), branch);
    if (!binding && binding.error().code != errc_t::not_found)
        return std::unexpected(std::move(binding.error()));
    if (auto closed = tokens->close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    if (binding) {
        auto bytes = read_record<binding_size>(std::move(*binding), binding_magic);
        if (!bytes)
            return std::unexpected(std::move(bytes.error()));
        const auto record = std::span(*bytes);
        const auto seq    = load_le(record.subspan<8, 8>());
        if (seq == 0 || seq > last_seq)
            return fail(errc_t::corrupt, "invalid ref binding sequence");
        if (load_le(record.subspan<16, 8>()) == file.inode()) {
            if (std::memcmp(record.data() + 24, digest->data(), digest->size()) != 0)
                return fail(errc_t::corrupt, "ref digest differs from its inode binding");
            return ref_object_t{std::move(body), format_token(seq)};
        }
    }

    // A missing or structurally valid stale binding can follow an interrupted
    // commit. Never reuse a sequence, including one whose writer returned unknown.
    auto seq = allocate_next_token(lineage);
    if (!seq)
        return std::unexpected(std::move(seq.error()));
    if (auto installed = replace_metadata(lineage, layout_dir_t::tokens, branch,
                                          binding_record(*seq, file.inode(), *digest));
        !installed)
        return std::unexpected(std::move(installed.error()));
    return ref_object_t{std::move(body), format_token(*seq)};
}

int
flock_retry(int fd, int mode) noexcept
{
    for (;;) {
        if (::flock(fd, mode) == 0)
            return 0;
        const int saved_errno = errno;
        if (saved_errno != EINTR)
            return saved_errno;
    }
}

class ref_lock_t {
  public:
    ref_lock_t(std::mutex &mu, fd_t &fd) : guard_(mu), fd_(fd)
    {
    }
    ~ref_lock_t()
    {
        if (held_)
            unlock();
    }

    result_t<void>
    acquire()
    {
        if (fd_.get() < 0)
            return fail(errc_t::io_error, "lineage lock invalidated");
        if (const int saved_errno = flock_retry(fd_.get(), LOCK_EX); saved_errno != 0)
            return os_error("flock LOCK_EX", saved_errno);
        held_ = true;
        return {};
    }

    // Check after the potentially blocking flock, before even token repair.
    result_t<void>
    verify(const lineage_t &lineage) const
    {
        auto held = stat_fd(fd_.get());
        if (!held)
            return std::unexpected(std::move(held.error()));
        struct stat named {};
        if (::fstatat(lineage.root.get(), ".lock", &named, AT_SYMLINK_NOFOLLOW) != 0) {
            const int saved_errno = errno;
            return os_error("stat .lock", saved_errno);
        }
        if (named.st_dev != held->st_dev || named.st_ino != held->st_ino)
            return fail(errc_t::io_error, "lineage lock replaced");
        return {};
    }

    result_t<void>
    release()
    {
        if (const int saved_errno = unlock(); saved_errno != 0)
            return os_error("flock LOCK_UN", saved_errno);
        return {};
    }

#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    void
    record_put_ref() noexcept
    {
        record_ = true;
        test_hooks::detail::record_lock_event(test_hooks::lock_event_t::acquire_ex);
    }
#endif

  private:
    int
    unlock() noexcept
    {
        held_                 = false;
        const int saved_errno = flock_retry(fd_.get(), LOCK_UN);
        // Drop the open file description while still holding ref_mu. No waiter
        // may cache the old number or reuse it after the kernel recycles it.
        if (saved_errno != 0)
            ::close(fd_.release());
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        if (record_ && saved_errno == 0)
            test_hooks::detail::record_lock_event(test_hooks::lock_event_t::release);
#endif
        return saved_errno;
    }

    std::lock_guard<std::mutex> guard_;
    fd_t                       &fd_;
    bool                        held_ = false;
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    bool record_ = false;
#endif
};

put_ref_result_t
pre_cas(error_t error)
{
    return {cas_outcome_t::failed_pre_cas, error.code, {}, std::move(error.message)};
}

put_ref_result_t
lost(const char *message)
{
    return {cas_outcome_t::lost, errc_t::precondition_failed, {}, message};
}

put_ref_result_t
uncertain(error_t error)
{
    return {cas_outcome_t::unknown, errc_t::uncertain, {}, std::move(error.message)};
}

bool
rename_definitely_failed(int saved_errno) noexcept
{
    switch (saved_errno) {
        case EACCES:
        case EPERM:
        case ENOENT:
        case ENOTDIR:
        case EINVAL:
        case EROFS:
        case EXDEV:
        case ENAMETOOLONG:
        case ENOSPC:
        case EDQUOT:
        case EBUSY:
            return true;
        default:
            return false;
    }
}

result_t<layout_dir_t>
validate_immutable(immutable_kind_t kind, std::string_view id)
{
    if (auto valid = validate_object_id(id); !valid)
        return std::unexpected(std::move(valid.error()));
    switch (kind) {
        case immutable_kind_t::pack:
            return layout_dir_t::packs;
        case immutable_kind_t::node:
            return layout_dir_t::nodes;
        case immutable_kind_t::commit:
            return layout_dir_t::commits;
    }
    return fail(errc_t::invalid_argument, "invalid immutable kind");
}

std::uint64_t
class_max(immutable_kind_t kind) noexcept
{
    switch (kind) {
        case immutable_kind_t::pack:
            return k_max_pack_bytes;
        case immutable_kind_t::node:
            return k_max_node_bytes;
        case immutable_kind_t::commit:
            return k_max_commit_bytes;
    }
    return 0;
}

result_t<regular_file_t>
open_immutable(const lineage_t &lineage, layout_dir_t dir, std::string_view id)
{
    auto folder = lineage.open_layout(dir);
    if (!folder)
        return std::unexpected(std::move(folder.error()));
    auto file = open_regular(folder->get(), std::string(id).c_str());
    if (!file)
        return file;
    if (auto closed = folder->close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    return file;
}

result_t<void>
verify_existing_immutable(regular_file_t file, std::span<const std::byte> bytes)
{
    if (file.size() != bytes.size())
        return fail(errc_t::conflict, "existing immutable object differs in size");
    std::array<std::byte, 64 * 1024> buffer;
    for (std::size_t done = 0; done < bytes.size();) {
        const auto chunk = std::span(buffer).first(std::min(buffer.size(), bytes.size() - done));
        if (auto read = pread_exact(file.fd.get(), done, chunk); !read) {
            if (read.error().code == errc_t::short_object)
                return fail(errc_t::conflict, "existing immutable object ended during comparison");
            return read;
        }
        if (!std::equal(chunk.begin(), chunk.end(), bytes.subspan(done).begin()))
            return fail(errc_t::conflict, "existing immutable object differs in content");
        done += chunk.size();
    }
    if (auto synced = sync_fd(file.fd.get(), "fsync existing immutable object"); !synced)
        return synced;
    return file.fd.close_checked();
}

result_t<regular_file_t>
open_external_regular(int external_root, std::string_view key)
{
    fd_t current;
    int  parent = external_root;
    for (auto slash = key.find('/'); slash != std::string_view::npos; slash = key.find('/')) {
        auto next = open_dir(parent, std::string(key.substr(0, slash)).c_str(), errc_t::not_found);
        if (!next)
            return std::unexpected(std::move(next.error()));
        if (auto closed = current.close_checked(); !closed)
            return std::unexpected(std::move(closed.error()));
        current = std::move(*next);
        parent  = current.get();
        key.remove_prefix(slash + 1);
    }
    auto file = open_regular(parent, std::string(key).c_str());
    if (!file)
        return file;
    if (auto closed = current.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    return file;
}

} // namespace

struct local_store_t::impl_t {
    fs::path       lineage_root;
    dir_identity_t root_id;
    fd_t           external_root_fd;
    fd_t           lock_fd;
    std::mutex     ref_mu;
    bool           immutable_reader = false;

    // Only the external root and lock descriptors survive open(). Check the
    // actual directory we will operate on, not a separate pathname probe.
    result_t<lineage_t>
    reopen_lineage() const
    {
        auto lineage = open_lineage(lineage_root, errc_t::corrupt);
        if (lineage && lineage->root_id != root_id)
            return fail(errc_t::io_error, "lineage root replaced");
        return lineage;
    }

    put_ref_result_t put_ref(std::string_view branch, std::span<const std::byte> body,
                             const ref_condition_t &cond, bool &may_have_committed);
};

local_store_t::local_store_t(std::unique_ptr<impl_t> impl) noexcept : impl_(std::move(impl))
{
}
local_store_t::~local_store_t() = default;

result_t<std::unique_ptr<local_store_t>>
local_store_t::open(const local_store_config_t &cfg)
{
    if (cfg.lineage_root.empty() || cfg.external_root.empty() || cfg.lineage_root.native().contains('\0') ||
        cfg.external_root.native().contains('\0'))
        return fail(errc_t::invalid_argument, "lineage and external directory paths are required");

    auto resolved = lineage_path(cfg.lineage_root);
    if (!resolved)
        return std::unexpected(std::move(resolved.error()));
    auto path = std::move(*resolved);

    struct stat st {};
    if (::lstat(path.c_str(), &st) == 0) {
        if (!S_ISDIR(st.st_mode))
            return fail(errc_t::io_error, "lineage root is not a real directory");
    }
    else {
        const int saved_errno = errno;
        if (saved_errno != ENOENT)
            return os_error("lstat lineage root", saved_errno);
    }

    auto external = open_dir(AT_FDCWD, cfg.external_root.c_str(), errc_t::io_error, true);
    if (!external)
        return std::unexpected(std::move(external.error()));
    auto external_id = dir_identity(external->get());
    if (!external_id)
        return std::unexpected(std::move(external_id.error()));

    const auto verify_disjoint = [&](int fd, bool exists) -> result_t<void> {
        auto id = dir_identity(fd);
        if (!id)
            return std::unexpected(std::move(id.error()));
        return check_disjoint(fd, *id, external->get(), *external_id, exists);
    };

    auto lineage = open_lineage(path, errc_t::not_found);
    if (lineage) {
        if (auto disjoint = verify_disjoint(lineage->root.get(), true); !disjoint)
            return std::unexpected(std::move(disjoint.error()));
    }
    else {
        if (lineage.error().code != errc_t::not_found)
            return std::unexpected(std::move(lineage.error()));
        auto ancestor = existing_ancestor(path);
        if (!ancestor)
            return std::unexpected(std::move(ancestor.error()));
        if (auto disjoint = verify_disjoint(ancestor->get(), false); !disjoint)
            return std::unexpected(std::move(disjoint.error()));
        if (auto closed = ancestor->close_checked(); !closed)
            return std::unexpected(std::move(closed.error()));
    }

    auto has_counter = lineage ? lineage->has_counter() : result_t<bool>{false};
    if (!has_counter)
        return std::unexpected(std::move(has_counter.error()));

    fd_t lock;
    int  unlink_error = 0;
    if (!*has_counter) {
        if (cfg.create_if_missing) {
            if (auto created = ensure_dir(AT_FDCWD, path.c_str()); !created)
                return std::unexpected(std::move(created.error()));
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
            test_hooks::detail::invoke(test_hooks::point_t::after_lineage_mkdir);
#endif
            lineage = open_lineage(path, errc_t::io_error);
            if (!lineage)
                return std::unexpected(std::move(lineage.error()));
            if (auto disjoint = verify_disjoint(lineage->root.get(), true); !disjoint)
                return std::unexpected(std::move(disjoint.error()));
            // All subsequent lineage operations in open use this descriptor.
            if (auto layout = lineage->prepare_layout(true); !layout)
                return std::unexpected(std::move(layout.error()));
            auto opened = lineage->open_lock();
            if (!opened)
                return std::unexpected(std::move(opened.error()));
            lock = std::move(*opened);
        }
        else if (!lineage)
            return fail(errc_t::not_found, "lineage does not exist");

        auto data = lineage->has_data();
        if (!data)
            return std::unexpected(std::move(data.error()));
        if (*data) {
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
            test_hooks::detail::invoke(test_hooks::point_t::after_data_probe);
#endif
            has_counter = lineage->has_counter();
            if (!has_counter)
                return std::unexpected(std::move(has_counter.error()));
            if (!*has_counter)
                return fail(errc_t::corrupt, "lineage contains data but no token_seq");
        }
        else if (!cfg.create_if_missing)
            return fail(errc_t::not_found, "lineage does not exist");
        else {
            auto staged = stage_temp_file(*lineage, sequence_record(0));
            if (!staged)
                return std::unexpected(std::move(staged.error()));
            auto meta = lineage->open_layout(layout_dir_t::meta);
            if (!meta)
                return std::unexpected(std::move(meta.error()));
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
            test_hooks::detail::invoke(test_hooks::point_t::before_initial_link);
#endif
            const int rc = ::linkat(staged->dir.get(), staged->name.c_str(), meta->get(), "token_seq", 0);
            const int saved_errno = rc != 0 ? errno : 0;
            unlink_error          = staged->discard();
            if (rc != 0 && saved_errno != EEXIST)
                return os_error("install initial token_seq", saved_errno);
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
            if (rc != 0)
                test_hooks::detail::record_initial_link_eexist();
#endif
            if (auto closed = meta->close_checked(); !closed)
                return std::unexpected(std::move(closed.error()));
        }
    }

    // Validate and sync on every success path, including a lost initial link.
    if (auto seq = read_token_seq(*lineage); !seq)
        return std::unexpected(std::move(seq.error()));
    if (auto layout = lineage->prepare_layout(false); !layout)
        return std::unexpected(std::move(layout.error()));
    if (lock.get() < 0) {
        auto opened = lineage->open_lock();
        if (!opened)
            return std::unexpected(std::move(opened.error()));
        lock = std::move(*opened);
    }
    if (auto made_durable = lineage->make_lineage_durable(); !made_durable)
        return std::unexpected(std::move(made_durable.error()));
    if (auto closed = lineage->root.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));

    if (unlink_error != 0)
        return os_error("unlink staged token_seq", unlink_error);

    auto impl              = std::make_unique<impl_t>();
    impl->lineage_root     = std::move(path);
    impl->root_id          = lineage->root_id;
    impl->external_root_fd = std::move(*external);
    impl->lock_fd          = std::move(lock);
    return std::unique_ptr<local_store_t>(new local_store_t(std::move(impl)));
}

result_t<std::unique_ptr<local_store_t>>
local_store_t::open_immutable_reader(const fs::path &root)
{
    if (root.empty() || root.native().contains('\0'))
        return fail(errc_t::invalid_argument, "lineage directory path is required");
    auto path = lineage_path(root);
    if (!path)
        return std::unexpected(std::move(path.error()));
    auto lineage = open_lineage(*path, errc_t::not_found);
    if (!lineage)
        return std::unexpected(std::move(lineage.error()));
    for (auto dir : {layout_dir_t::packs, layout_dir_t::nodes, layout_dir_t::commits}) {
        auto fd = lineage->open_layout(dir);
        if (!fd)
            return std::unexpected(std::move(fd.error()));
    }
    auto impl              = std::make_unique<impl_t>();
    impl->lineage_root     = std::move(*path);
    impl->root_id          = lineage->root_id;
    impl->immutable_reader = true;
    return std::unique_ptr<local_store_t>(new local_store_t(std::move(impl)));
}

store_capabilities_t
local_store_t::capabilities() const noexcept
{
    return {.writable_refs              = !impl_->immutable_reader,
            .non_reusable_tokens        = !impl_->immutable_reader,
            .supports_external_versions = false};
}

result_t<put_receipt_t>
local_store_t::put_immutable(immutable_kind_t kind, std::string_view id, std::span<const std::byte> data)
{
    if (impl_->immutable_reader)
        return fail(errc_t::unsupported, "immutable reader cannot write objects");
    auto dir = validate_immutable(kind, id);
    if (!dir)
        return std::unexpected(std::move(dir.error()));
    auto digest = sha256(data);
    if (!digest)
        return std::unexpected(std::move(digest.error()));
    auto lineage = impl_->reopen_lineage();
    if (!lineage)
        return std::unexpected(std::move(lineage.error()));
    auto staged = stage_temp_file(*lineage, data);
    if (!staged)
        return std::unexpected(std::move(staged.error()));
    auto folder = lineage->open_layout(*dir);
    if (!folder)
        return std::unexpected(std::move(folder.error()));
    const std::string name(id);
    const int         rc = ::linkat(staged->dir.get(), staged->name.c_str(), folder->get(), name.c_str(), 0);
    const int         saved_errno  = rc != 0 ? errno : 0;
    const int         unlink_error = staged->discard();
    if (rc != 0 && saved_errno != EEXIST)
        return os_error("link immutable object", saved_errno, install_error(*lineage, *dir, saved_errno));
    if (rc != 0) {
        auto existing = open_regular(folder->get(), name.c_str());
        if (!existing)
            return std::unexpected(std::move(existing.error()));
        if (auto same = verify_existing_immutable(std::move(*existing), data); !same)
            return std::unexpected(std::move(same.error()));
    }
    if (auto closed = folder->close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    if (auto synced = lineage->fsync_dir(*dir); !synced)
        return std::unexpected(std::move(synced.error()));
    if (unlink_error != 0)
        return os_error("unlink staged immutable object", unlink_error);
    return put_receipt_t{.key     = std::string(kind_prefix(kind)) + '/' + name,
                         .version = {},
                         .size    = data.size(),
                         .sha256  = *digest,
                         .created = rc == 0};
}

result_t<object_meta_t>
local_store_t::stat_immutable(immutable_kind_t kind, std::string_view id)
{
    auto dir = validate_immutable(kind, id);
    if (!dir)
        return std::unexpected(std::move(dir.error()));
    auto lineage = impl_->reopen_lineage();
    if (!lineage)
        return std::unexpected(std::move(lineage.error()));
    auto file = open_immutable(*lineage, *dir, id);
    if (!file)
        return std::unexpected(std::move(file.error()));
    if (auto closed = file->fd.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    if (!impl_->immutable_reader) {
        if (auto synced = lineage->fsync_dir(*dir); !synced)
            return std::unexpected(std::move(synced.error()));
    }
    return object_meta_t{file->size(), {}};
}

result_t<std::vector<std::byte>>
local_store_t::get_immutable(immutable_kind_t kind, std::string_view id, std::uint64_t max_size)
{
    auto dir = validate_immutable(kind, id);
    if (!dir)
        return std::unexpected(std::move(dir.error()));
    auto lineage = impl_->reopen_lineage();
    if (!lineage)
        return std::unexpected(std::move(lineage.error()));
    auto file = open_immutable(*lineage, *dir, id);
    if (!file)
        return std::unexpected(std::move(file.error()));
    if (file->size() > std::min(max_size, class_max(kind)))
        return fail(errc_t::corrupt, "immutable object exceeds the size ceiling");
    if (file->size() > std::numeric_limits<std::size_t>::max())
        return fail(errc_t::io_error, "immutable object cannot fit in memory");
    std::vector<std::byte> bytes;
    try {
        bytes.resize(static_cast<std::size_t>(file->size()));
    }
    catch (const std::exception &) {
        return fail(errc_t::io_error, "cannot allocate immutable read buffer");
    }
    if (auto read = pread_exact(file->fd.get(), 0, bytes); !read)
        return std::unexpected(std::move(read.error()));
    if (auto closed = file->fd.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    if (!impl_->immutable_reader) {
        if (auto synced = lineage->fsync_dir(*dir); !synced)
            return std::unexpected(std::move(synced.error()));
    }
    return bytes;
}

result_t<void>
local_store_t::get_immutable_range(immutable_kind_t kind, std::string_view id, std::uint64_t offset,
                                   std::span<std::byte> out)
{
    auto dir = validate_immutable(kind, id);
    if (!dir)
        return std::unexpected(std::move(dir.error()));
    if (!valid_range(offset, out.size()))
        return fail(errc_t::invalid_argument, "immutable range overflows the supported offset");
    auto lineage = impl_->reopen_lineage();
    if (!lineage)
        return std::unexpected(std::move(lineage.error()));
    auto file = open_immutable(*lineage, *dir, id);
    if (!file)
        return std::unexpected(std::move(file.error()));
    if (!range_fits(file->size(), offset, out.size()))
        return fail(errc_t::short_object, "immutable range exceeds the file size");
    // Skip the publisher's durability barrier for pinned readers.
    if (!impl_->immutable_reader) {
        if (auto synced = lineage->fsync_dir(*dir); !synced)
            return synced;
    }
    if (auto read = pread_exact(file->fd.get(), offset, out); !read)
        return read;
    return file->fd.close_checked();
}

result_t<object_meta_t>
local_store_t::stat_external(const external_ref_t &ext)
{
    if (impl_->immutable_reader)
        return fail(errc_t::unsupported, "immutable reader has no external root");
    if (auto valid = validate_external_key(ext.key); !valid)
        return std::unexpected(std::move(valid.error()));
    if (!ext.version.empty())
        return fail(errc_t::unsupported, "local disk does not support external versions");
    auto file = open_external_regular(impl_->external_root_fd.get(), ext.key);
    if (!file)
        return std::unexpected(std::move(file.error()));
    if (auto closed = file->fd.close_checked(); !closed)
        return std::unexpected(std::move(closed.error()));
    return object_meta_t{file->size(), {}};
}

result_t<void>
local_store_t::get_external_range(const external_ref_t &ext, std::uint64_t offset, std::span<std::byte> out)
{
    if (impl_->immutable_reader)
        return fail(errc_t::unsupported, "immutable reader has no external root");
    if (auto valid = validate_external_key(ext.key); !valid)
        return valid;
    if (!valid_range(offset, out.size()))
        return fail(errc_t::invalid_argument, "external range overflows the supported offset");
    if (!ext.version.empty())
        return fail(errc_t::unsupported, "local disk does not support external versions");
    auto file = open_external_regular(impl_->external_root_fd.get(), ext.key);
    if (!file)
        return std::unexpected(std::move(file.error()));
    if (!range_fits(file->size(), offset, out.size()))
        return fail(errc_t::short_object, "external range exceeds the file size");
    if (auto read = pread_exact(file->fd.get(), offset, out); !read)
        return read;
    return file->fd.close_checked();
}

result_t<ref_object_t>
local_store_t::get_ref(std::string_view branch)
{
    if (impl_->immutable_reader)
        return fail(errc_t::unsupported, "immutable reader cannot resolve refs");
    if (auto valid = validate_branch_name(branch); !valid)
        return std::unexpected(std::move(valid.error()));
    const std::string name(branch);
    ref_lock_t        lock(impl_->ref_mu, impl_->lock_fd);
    if (auto acquired = lock.acquire(); !acquired)
        return std::unexpected(std::move(acquired.error()));

    auto result = [&]() -> result_t<ref_object_t> {
        auto lineage = impl_->reopen_lineage();
        if (!lineage)
            return std::unexpected(std::move(lineage.error()));
        if (auto verified = lock.verify(*lineage); !verified)
            return std::unexpected(std::move(verified.error()));
        auto snapshot = ref_recovery_barrier(*lineage, name.c_str());
        if (!snapshot)
            return std::unexpected(std::move(snapshot.error()));
        if (!snapshot->file)
            return fail(errc_t::not_found, "ref does not exist");
        return read_or_repair_tok(*lineage, name.c_str(), std::move(*snapshot->file), snapshot->last_seq);
    }();
    if (auto released = lock.release(); !released && result)
        return std::unexpected(std::move(released.error()));
    return result;
}

put_ref_result_t
local_store_t::put_ref(std::string_view branch, std::span<const std::byte> body, const ref_condition_t &cond)
{
    if (impl_->immutable_reader)
        return pre_cas({errc_t::unsupported, "immutable reader cannot write refs"});
    bool may_have_committed = false;
    try {
        return impl_->put_ref(branch, body, cond, may_have_committed);
    }
    catch (const std::exception &) {
        // Even formatting an error or staging the token binding can allocate.
        // The lock guard has already unwound. Do not allocate another message.
        if (may_have_committed)
            return {cas_outcome_t::unknown, errc_t::uncertain, {}, {}};
        return {cas_outcome_t::failed_pre_cas, errc_t::io_error, {}, {}};
    }
}

put_ref_result_t
local_store_t::impl_t::put_ref(std::string_view branch, std::span<const std::byte> body,
                               const ref_condition_t &cond, bool &may_have_committed)
{
    if (auto valid = validate_branch_name(branch); !valid)
        return pre_cas(std::move(valid.error()));
    const auto *match = std::get_if<if_match_t>(&cond);
    if (body.empty() || body.size() > k_max_ref_bytes || cond.valueless_by_exception() ||
        (match && match->expected_token.empty()))
        return pre_cas({errc_t::invalid_argument, "invalid ref body or condition"});
    auto digest = sha256(body);
    if (!digest)
        return pre_cas(std::move(digest.error()));
    const std::string name(branch);
    auto              lineage = reopen_lineage();
    if (!lineage)
        return pre_cas(std::move(lineage.error()));
    auto staged = stage_temp_file(*lineage, body, true);
    if (!staged)
        return pre_cas(std::move(staged.error()));

    ref_lock_t lock(ref_mu, lock_fd);
    if (auto acquired = lock.acquire(); !acquired)
        return pre_cas(std::move(acquired.error()));
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
    lock.record_put_ref();
#endif

    auto result = [&]() -> put_ref_result_t {
        if (auto verified = lock.verify(*lineage); !verified)
            return pre_cas(std::move(verified.error()));
        auto snapshot = ref_recovery_barrier(*lineage, name.c_str());
        if (!snapshot)
            return pre_cas(std::move(snapshot.error()));
        if (match) {
            if (!snapshot->file)
                return lost("ref does not exist");
            auto current =
                read_or_repair_tok(*lineage, name.c_str(), std::move(*snapshot->file), snapshot->last_seq);
            if (!current)
                return pre_cas(std::move(current.error()));
            if (current->version_token != match->expected_token)
                return lost("version token mismatch");
        }
        else if (snapshot->file) {
            if (auto closed = snapshot->file->fd.close_checked(); !closed)
                return pre_cas(std::move(closed.error()));
            return lost("ref exists");
        }
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        test_hooks::detail::record_lock_event(test_hooks::lock_event_t::compare_ok);
        test_hooks::detail::invoke(test_hooks::point_t::after_cas_compare);
#endif

        auto seq = allocate_next_token(*lineage);
        if (!seq)
            return pre_cas(std::move(seq.error()));
        // Allocate the return token before the commit point.
        auto token = format_token(*seq);
        auto refs  = lineage->open_layout(layout_dir_t::refs);
        if (!refs)
            return pre_cas(std::move(refs.error()));
        const int rc = match
                           ? ::renameat(staged->dir.get(), staged->name.c_str(), refs->get(), name.c_str())
                           : ::linkat(staged->dir.get(), staged->name.c_str(), refs->get(), name.c_str(), 0);
        if (rc != 0) {
            const int saved_errno = errno;
            if (!match && saved_errno == EEXIST)
                return lost("ref exists");
            may_have_committed = !match || !rename_definitely_failed(saved_errno);
            auto error         = os_error(match ? "rename ref" : "link ref", saved_errno);
            if (!may_have_committed)
                return pre_cas(std::move(error.error()));
            return uncertain(std::move(error.error()));
        }

        // The body is already visible. No failure below can report a definite loss.
        may_have_committed = true;
        if (match)
            staged->linked = false;
        const int unlink_error = staged->discard();
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
        test_hooks::detail::record_lock_event(test_hooks::lock_event_t::rename_done);
#endif
        if (auto closed = refs->close_checked(); !closed)
            return uncertain(std::move(closed.error()));
        if (auto synced = lineage->fsync_dir(layout_dir_t::refs); !synced)
            return uncertain(std::move(synced.error()));
        if (auto installed = replace_metadata(*lineage, layout_dir_t::tokens, name.c_str(),
                                              binding_record(*seq, staged->inode, *digest));
            !installed)
            return uncertain(std::move(installed.error()));
        if (unlink_error != 0)
            return uncertain(os_error("unlink staged ref", unlink_error).error());
        return {cas_outcome_t::ok, errc_t::ok, std::move(token), {}};
    }();
    // A failed comparison or install already has an authoritative outcome.
    staged->discard();
    if (auto released = lock.release(); !released && result.outcome != cas_outcome_t::unknown) {
        if (result.outcome == cas_outcome_t::ok)
            return uncertain(std::move(released.error()));
        if (result.outcome == cas_outcome_t::lost)
            return pre_cas(std::move(released.error()));
    }
    return result;
}

} // namespace objstore
