#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <hdf5.h>

#include "objstore/engine.hpp"
#include "objstore/local_store.hpp"
#include "upload.hpp"

namespace {
using namespace objstore;
namespace fs = std::filesystem;
using std::runtime_error;

template <class T, class E>
T
checked(std::expected<T, E> result)
{
    if (!result)
        throw runtime_error(result.error().message);
    return std::move(result).value();
}

struct fd_t {
    int fd;
    ~fd_t()
    {
        if (fd >= 0)
            ::close(fd);
    }
};

struct scratch_t {
    fs::path path;
    explicit scratch_t(const fs::path &parent)
    {
        auto name = (parent / ".h5objstore-XXXXXX").string();
        if (!mkdtemp(name.data()))
            throw runtime_error("cannot create private staging directory");
        path = name;
    }
    ~scratch_t()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// Each flush fits one pack. At 16 GiB the journal needs at most 2048 packs,
// 1024 + 4 + 1 radix nodes and one commit, below its 4096-object limit.
constexpr std::uint64_t import_limit = 16ULL << 30;
constexpr std::size_t   flush_bytes  = 8 << 20;
constexpr std::uint8_t  page_log2    = 16;
static_assert(k_pack_header_bytes + flush_bytes + 4 * (flush_bytes >> page_log2) <= k_default_pack_target);
static_assert(k_node_fanout_m1 == 256);

struct image_t {
    const fs::path path;
    struct stat    initial {};
    hid_t          id = H5I_INVALID_HID;
    int            fd = -1; // Borrowed from sec2 until H5Fclose.

    explicit image_t(const fs::path &file) : path(file)
    {
        if (::stat(path.c_str(), &initial) < 0 || !S_ISREG(initial.st_mode))
            throw runtime_error("not a regular file");
    }
    image_t(const image_t &) = delete;
    ~image_t()
    {
        if (id >= 0)
            H5Fclose(id);
    }

    void
    check() const
    {
        auto unchanged = [&](const struct stat &s) {
            return s.st_dev == initial.st_dev && s.st_ino == initial.st_ino && s.st_size == initial.st_size &&
                   s.st_mtim.tv_sec == initial.st_mtim.tv_sec &&
                   s.st_mtim.tv_nsec == initial.st_mtim.tv_nsec &&
                   s.st_ctim.tv_sec == initial.st_ctim.tv_sec && s.st_ctim.tv_nsec == initial.st_ctim.tv_nsec;
        };
        struct stat current {};
        if (fstat(fd, &current) < 0 || !unchanged(current) || ::stat(path.c_str(), &current) < 0 ||
            !unchanged(current))
            throw runtime_error("HDF5 file changed");
    }

    void
    open()
    {
        auto fapl = H5Pcreate(H5P_FILE_ACCESS);
        if (fapl < 0)
            throw runtime_error("cannot create HDF5 access properties");
        if (H5Pset_fapl_sec2(fapl) >= 0 && H5Pset_file_locking(fapl, true, false) >= 0)
            id = H5Fopen(path.c_str(), H5F_ACC_RDONLY, fapl);
        if (H5Pclose(fapl) < 0 || id < 0)
            throw runtime_error("not an accessible HDF5 file");
        void *handle = nullptr;
        if (H5Fget_vfd_handle(id, H5P_DEFAULT, &handle) < 0 || !handle)
            throw runtime_error("cannot get sec2 file descriptor");
        fd = *static_cast<int *>(handle);
        // HDF5_USE_FILE_LOCKING can override the property list. Require a lock even then.
        if (flock(fd, LOCK_SH | LOCK_NB) < 0)
            throw runtime_error("cannot lock HDF5 file");
        check();
    }

    void
    close()
    {
        check();
        if (H5Fclose(std::exchange(id, H5I_INVALID_HID)) < 0)
            throw runtime_error("cannot close HDF5 file");
    }
};

std::string
stage(image_t &in, local_store_t &store, const fs::path &root)
{
    const auto     size = static_cast<std::uint64_t>(in.initial.st_size);
    scratch_t      dir(root);
    auto           journal = checked(local_journal_t::open(dir.path, {root.string(), {1}}));
    genesis_spec_t spec;
    spec.branch    = "main";
    spec.page_log2 = page_log2;
    auto genesis   = create_genesis(store, *journal, spec);
    if (genesis.status != publish_status_t::published)
        throw runtime_error(genesis.error.message);
    auto writer = checked(session_t::open_branch_write(store, *journal, spec.branch, {}));
    checked(writer->set_eoa(size));
    // Read piece k+1 on a helper thread while this thread writes and flushes piece k. The helper
    // only calls pread into the other buffer. Pieces and flush boundaries are the same as before.
    // `pending` is declared after the buffers: its destructor joins the helper first, also when
    // an exception leaves this scope, so `in.fd` and the buffers outlive the helper.
    std::array<std::vector<std::byte>, 2> buffers{std::vector<std::byte>(flush_bytes),
                                                  std::vector<std::byte>(size > flush_bytes ? flush_bytes : 0)};
    auto piece = [&](std::uint64_t offset, std::size_t slot) {
        return std::span(buffers[slot]).first(std::min<std::uint64_t>(flush_bytes, size - offset));
    };
    auto read_ahead = [&](std::uint64_t offset, std::size_t slot) {
        return std::async(std::launch::async, [fd = in.fd, offset, part = piece(offset, slot)] {
            for (std::size_t done = 0; done < part.size();) {
                auto n = pread(fd, part.data() + done, part.size() - done, offset + done);
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    throw runtime_error("cannot read HDF5 file");
                done += n;
            }
        });
    };
    std::future<void> pending;
    if (size)
        pending = read_ahead(0, 0);
    std::size_t slot = 0;
    for (std::uint64_t offset = 0; offset < size;) {
        pending.get();
        const auto part = piece(offset, slot);
        offset += part.size();
        if (offset < size)
            pending = read_ahead(offset, slot ^ 1);
        checked(writer->write(offset - part.size(), part));
        checked(writer->flush());
        slot ^= 1;
    }
    checked(writer->truncate());
    in.close();
    auto result = writer->publish();
    if (result.status != publish_status_t::published)
        throw runtime_error(result.error.message);
    return format_hex64(result.commit_id);
}

void
import_file(const fs::path &file, const fs::path &dest, const s3_store_config_t &cfg)
{
    image_t in(file);
    if (static_cast<std::uint64_t>(in.initial.st_size) > import_limit)
        throw runtime_error("input exceeds 16 GiB import limit");
    in.open();
    scratch_t  tmp(fs::temp_directory_path());
    const auto root     = tmp.path / "stage";
    const auto external = tmp.path / "external";
    fs::create_directory(external);
    auto       store = checked(local_store_t::open({root, external}));
    const auto tip   = stage(in, *store, tmp.path);
    auto       load  = [&](const import_job_t &job) {
        auto bytes = checked(store->get_immutable(job.kind, job.id, k_default_pack_target));
        if (checked(sha256_hex(bytes)) != job.id)
            throw runtime_error("staged digest mismatch");
        return bytes;
    };
    using kind = immutable_kind_t;
    std::vector<import_job_t> jobs;
    for (auto k : {kind::pack, kind::node, kind::commit})
        for (const auto &entry : fs::directory_iterator(root / kind_prefix(k))) {
            auto id = entry.path().filename().string();
            if (k != kind::commit || id != tip)
                jobs.push_back({k, std::move(id)});
        }
    const import_job_t last{kind::commit, tip};
#ifdef OBJSTORE_WITH_S3
    if (!cfg.bucket.empty())
        upload(cfg, jobs, last, load);
    else
#else
    (void)cfg;
#endif
    {
        auto local = checked(local_store_t::open({dest, external}));
        jobs.push_back(last);
        for (const auto &job : jobs)
            checked(local->put_immutable(job.kind, job.id, load(job)));
    }
    std::cout << tip << '\n';
}

void
export_file(const fs::path &src, s3_store_config_t cfg, const sha256_t &id, const fs::path &output,
            std::size_t width)
{
    if (fs::exists(fs::symlink_status(output)))
        throw runtime_error("output exists");
    scratch_t                       tmp(output.parent_path());
    const auto                      image = tmp.path / "image";
    std::unique_ptr<object_store_t> store;
#ifdef OBJSTORE_WITH_S3
    if (!cfg.bucket.empty()) {
        cfg.max_connections = static_cast<unsigned>(std::max<std::size_t>(width, 4)); // One per reader.
        store               = checked(s3_store_t::open(cfg));
    }
    else
#else
    (void)cfg;
#endif
        store = checked(local_store_t::open({src, tmp.path, false}));
    // Both reads verify the commit digest, so the engine opens the same descriptor.
    const auto commit = checked(read_commit(*store, format_hex64(id)));
    if (commit.base || commit.onion_v1)
        throw runtime_error("export requires a self-contained commit");
    engine_config_t config;
    config.page_cache_max = 16; // Coalesce one 1 MiB export chunk at 64 KiB per page.
    // The local store is only exercised serially: its reads are not audited for concurrent use.
    if (cfg.bucket.empty())
        width = 1;
    fd_t out{::open(image.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
    if (out.fd < 0)
        throw runtime_error("cannot create staging image");
    if (ftruncate(out.fd, static_cast<off_t>(commit.eof)) != 0)
        throw runtime_error("cannot size staging image");
    checked(export_commit_parallel(
        *store, id, config, width,
        [&](std::uint64_t offset, std::span<const std::byte> bytes) -> result_t<void> {
            while (!bytes.empty()) {
                const auto n = ::pwrite(out.fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    return std::unexpected(objstore::error_t{errc_t::io_error, "cannot write staging image"});
                bytes = bytes.subspan(static_cast<std::size_t>(n));
                offset += static_cast<std::uint64_t>(n);
            }
            return {};
        }));
    if (::close(std::exchange(out.fd, -1)) != 0)
        throw runtime_error("cannot close staging image");
    image_t staged(image);
    staged.open();
    staged.close();
    // Atomic publication on the output filesystem, even if a competing creator won.
    fs::create_hard_link(image, output);
}
} // namespace

int
main(int argc, char **argv)
try {
    const std::string_view   op = argc > 1 ? argv[1] : "";
    std::vector<std::string> args;
    s3_store_config_t        cfg;
    // Live S3, 3.05 GB file: width 8 about 94 s, 16 about 73 s, 32 about 55 s, at about 210 MiB RSS.
    std::size_t width = 32;
    for (int i = 2; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--region" && i + 1 < argc && cfg.region.empty())
            cfg.region = argv[++i];
        else if (arg == "--loopback-port" && i + 1 < argc && !cfg.loopback_port) {
            std::string_view port = argv[++i];
            auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), cfg.loopback_port);
            if (ec != std::errc{} || end != port.data() + port.size() || !cfg.loopback_port ||
                cfg.loopback_port > 65535)
                throw runtime_error("invalid loopback port");
        }
        else if (arg == "--width" && i + 1 < argc) {
            std::string_view n = argv[++i];
            auto [end, ec]     = std::from_chars(n.data(), n.data() + n.size(), width);
            if (ec != std::errc{} || end != n.data() + n.size() || !width || width > 64)
                throw runtime_error("invalid width");
        }
        else if (arg.starts_with("--") || arg.empty())
            throw runtime_error("invalid argument");
        else
            args.emplace_back(arg);
    }
    if (!((op == "import" && args.size() == 2) || (op == "export" && args.size() == 3)))
        throw runtime_error("usage: h5objstore import FILE STORE | export STORE COMMIT OUTPUT [--width N] "
                            "[--region REGION [--loopback-port PORT]]");
    const auto &name = args[op == "import"];
    if (name.starts_with("s3://")) {
#ifndef OBJSTORE_WITH_S3
        throw runtime_error("built without S3");
#else
        auto slash = name.find('/', 5);
        if (slash == std::string::npos || slash == 5 || cfg.region.empty())
            throw runtime_error("expected s3://bucket/prefix and --region REGION");
        cfg.bucket         = name.substr(5, slash - 5);
        cfg.lineage_prefix = name.substr(slash + 1);
        if (!validate_external_key(cfg.lineage_prefix) ||
            cfg.lineage_prefix.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~/") != std::string::npos)
            throw runtime_error("invalid S3 prefix");
        if (cfg.lineage_prefix == "external" || cfg.lineage_prefix.starts_with("external/"))
            cfg.external_prefix = "lineage";
#endif
    }
    else if (name.contains("://") || !cfg.region.empty() || cfg.loopback_port)
        throw runtime_error("invalid local store or S3 options");
    if (op == "import")
        import_file(args[0], name, cfg);
    else
        export_file(name, cfg, checked(parse_hex64(args[1])), args[2], width);
    return 0;
}
catch (const std::exception &e) {
    std::cerr << "h5objstore: " << e.what() << '\n';
    return 1;
}
