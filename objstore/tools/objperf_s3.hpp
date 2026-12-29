#pragma once

#include <string>

#include "objstore_vfd.h"

#ifdef OBJSTORE_LIVE_S3_SLOTS
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>

#include <fcntl.h>
#include <unistd.h>

#include "objperf_jsonl.hpp"
#include "objstore/hash.hpp"
#include "../src/native/native.hpp"
#include "../src/store/s3_slot_store.hpp"
#endif

namespace objperf {

#ifdef OBJSTORE_LIVE_S3_SLOTS
// Keep the destination outside the journal even if reservation fails or its reply is lost.
inline bool
save_destination(const std::filesystem::path &root, const m7_s3::live_write_config_t &run,
                 const std::string &lineage)
{
    json_t record;
    record.begin_object()
        .str("s3_bucket", run.bucket)
        .str("s3_region", run.region)
        .str("s3_prefix", run.prefix)
        .boolean("s3_loopback", run.loopback_port != 0)
        .u64("s3_loopback_port", run.loopback_port)
        .str("lineage_id", lineage)
        .end_object();
    const auto data = record.text() + '\n';
    const int  dir  = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0)
        return false;
    const int fd = ::openat(dir, "s3-destination.json", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    bool ok = false;
    if (fd >= 0) {
        ok = ::write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()) && ::fsync(fd) == 0;
        if (::close(fd) != 0 || ::fsync(dir) != 0)
            ok = false;
    }
    return ::close(dir) == 0 && ok;
}
#endif

inline os_store_t *
open_writer_s3(const std::string &bucket, const std::string &region, unsigned loopback_port,
               const std::string &journal, std::string &prefix)
try {
    prefix.clear();
#ifdef OBJSTORE_LIVE_S3_SLOTS
    using namespace std::chrono;
    const auto stamp = duration_cast<nanoseconds>(system_clock::now().time_since_epoch());
    const m7_s3::live_write_config_t run{
        bucket, region, "experiments/publish/" + std::to_string(stamp.count()), true, loopback_port};
    if (!m7_s3::valid_run(run))
        return nullptr;
    const auto id = objstore::mint_id128();
    if (!id)
        return nullptr;
    const auto lineage = objstore::format_hex32(*id);
    auto       store   = std::make_unique<os_store>();
    if (os_store_bind_journal(store.get(), journal.c_str(), m7_s3::slot_namespace(run).c_str(),
                              lineage.c_str()) != OS_OK)
        return nullptr;
    if (!save_destination(std::filesystem::path(journal).parent_path(), run, lineage)) {
        std::fprintf(stderr, "failed to save s3-destination.json; no reservation attempted\n");
        return nullptr;
    }

    // Keep the attempted prefix even if the exclusive reservation loses its acknowledgement.
    prefix = run.prefix;
    store->backend = m7_s3::s3_slot_store_t::open(run);
    return store->backend ? store.release() : nullptr;
#else
    (void)bucket;
    (void)region;
    (void)loopback_port;
    (void)journal;
    return nullptr;
#endif
}
catch (...) {
    return nullptr;
}

} // namespace objperf
