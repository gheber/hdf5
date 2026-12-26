#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

#include <aws/auth/credentials.h>
#include <aws/common/uri.h>
#include <aws/http/proxy.h>
#include <aws/http/request_response.h>
#include <aws/io/channel_bootstrap.h>
#include <aws/io/event_loop.h>
#include <aws/io/host_resolver.h>
#include <aws/io/stream.h>
#include <aws/s3/s3.h>
#include <aws/s3/s3_client.h>

#include "upload.hpp"

namespace {
using namespace objstore;
using std::runtime_error;

// Objects in flight (PUT plus read-back), and so also the number of staged buffers held at once:
// at most 32 packs of about 8 MiB each. Live S3 export throughput rose from 8 to 32 readers.
constexpr std::size_t k_inflight = 32;

template <class T, class D>
auto
own(T *ptr, D release)
{
    if (!ptr)
        throw runtime_error("cannot initialize AWS CRT resource");
    return std::unique_ptr<T, D>(ptr, release);
}

aws_byte_cursor
cursor(const std::string &s)
{
    return aws_byte_cursor_from_array(s.data(), s.size());
}

// DEFAULT sends one request, never a multipart upload with a separate completion step.
void
create(aws_s3_client *client, const aws_uri &endpoint, const std::string &path,
       std::span<const std::byte> bytes)
{
    auto *a      = aws_default_allocator();
    auto  body   = aws_byte_cursor_from_array(bytes.data(), bytes.size());
    auto  stream = own(aws_input_stream_new_from_cursor(a, &body), aws_input_stream_release);
    auto  msg    = own(aws_http_message_new_request(a), aws_http_message_release);
    auto  add    = [&](const char *key, const std::string &value) {
        aws_http_header header{};
        header.name  = aws_byte_cursor_from_c_str(key);
        header.value = cursor(value);
        return aws_http_message_add_header(msg.get(), header);
    };
    if (aws_http_message_set_request_method(msg.get(), aws_byte_cursor_from_c_str("PUT")) ||
        aws_http_message_set_request_path(msg.get(), cursor(path)) || add("If-None-Match", "*") ||
        add("Content-Length", std::to_string(bytes.size())))
        throw runtime_error("cannot prepare PUT");
    aws_http_message_set_body_stream(msg.get(), stream.get());
    // The CRT calls back from its own threads. Both callbacks run under the lock and the waiter
    // leaves only after both ran, so nothing touches this frame or `bytes` afterwards.
    struct state_t {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    finished = false, released = false;
        int                     status = 0;
    } state;
    aws_s3_meta_request_options options{};
    options.type            = AWS_S3_META_REQUEST_TYPE_DEFAULT;
    options.operation_name  = aws_byte_cursor_from_c_str("PutObject");
    options.endpoint        = &endpoint;
    options.message         = msg.get();
    options.user_data       = &state;
    options.finish_callback = [](aws_s3_meta_request *, const aws_s3_meta_request_result *r, void *data) {
        const bool complete =
            r->error_code == AWS_ERROR_SUCCESS ||
            (r->error_code == AWS_ERROR_S3_INVALID_RESPONSE_STATUS && r->response_status == 412);
        auto           &s = *static_cast<state_t *>(data);
        std::lock_guard lock(s.mutex);
        s.status   = complete ? r->response_status : 0;
        s.finished = true;
        s.cv.notify_all();
    };
    options.shutdown_callback = [](void *data) {
        auto           &s = *static_cast<state_t *>(data);
        std::lock_guard lock(s.mutex);
        s.released = true;
        s.cv.notify_all();
    };
    auto *request = aws_s3_client_make_meta_request(client, &options);
    if (!request)
        throw runtime_error("cannot initialize AWS CRT resource");
    std::unique_lock lock(state.mutex);
    state.cv.wait(lock, [&] { return state.finished; });
    lock.unlock();
    aws_s3_meta_request_release(request);
    lock.lock();
    state.cv.wait(lock, [&] { return state.released; });
    if (state.status != 200 && state.status != 412)
        throw runtime_error("conditional PUT failed: " + std::to_string(state.status));
}
} // namespace

void
upload(const s3_store_config_t &cfg, const std::vector<import_job_t> &bulk, const import_job_t &tip,
       const load_t &load)
{
    // Validate the destination and initialize CRT through the production reader first.
    // Every in-flight object reads itself back, so the reader needs one connection per worker.
    auto reader_cfg            = cfg;
    reader_cfg.max_connections = static_cast<unsigned>(k_inflight);
    auto reader                = s3_store_t::open(reader_cfg);
    if (!reader)
        throw runtime_error(reader.error().message);
    auto *a = aws_default_allocator();
    // One event loop thread per in-flight object, but never more than there are cores.
    const auto io_threads = static_cast<std::uint16_t>(
        std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, k_inflight));
    auto loops = own(aws_event_loop_group_new_default(a, io_threads, nullptr), aws_event_loop_group_release);
    aws_host_resolver_default_options dns{};
    dns.max_entries = 16;
    dns.el_group    = loops.get();
    auto resolver   = own(aws_host_resolver_new_default(a, &dns), aws_host_resolver_release);
    aws_client_bootstrap_options io{};
    io.event_loop_group = loops.get();
    io.host_resolver    = resolver.get();
    auto bootstrap      = own(aws_client_bootstrap_new(a, &io), aws_client_bootstrap_release);
    aws_credentials_provider_chain_default_options chain{};
    chain.bootstrap = bootstrap.get();
    auto provider   = own(cfg.loopback_port ? aws_credentials_provider_new_anonymous(a, nullptr)
                                            : aws_credentials_provider_new_chain_default(a, &chain),
                        aws_credentials_provider_release);
    aws_signing_config_aws signing{};
    aws_s3_init_default_signing_config(&signing, cursor(cfg.region), provider.get());
    aws_s3_client_config config{};
    config.client_bootstrap = bootstrap.get();
    config.region           = cursor(cfg.region);
    config.signing_config   = &signing;
    config.tls_mode         = cfg.loopback_port ? AWS_MR_TLS_DISABLED : AWS_MR_TLS_ENABLED;
    proxy_env_var_settings direct{};
    direct.env_var_type = AWS_HPEV_DISABLE;
    if (cfg.loopback_port)
        config.proxy_ev_settings = &direct;
    std::promise<void> stopped;
    config.shutdown_callback           = [](void *p) { static_cast<std::promise<void> *>(p)->set_value(); };
    config.shutdown_callback_user_data = &stopped;
    auto       client                  = own(aws_s3_client_new(a, &config), [&](aws_s3_client *p) {
        aws_s3_client_release(p);
        stopped.get_future().wait();
    });
    const auto url                     = cfg.loopback_port
                                             ? "http://127.0.0.1:" + std::to_string(cfg.loopback_port)
                                             : "https://s3." + cfg.region +
                               (cfg.region.starts_with("cn-") ? ".amazonaws.com.cn" : ".amazonaws.com");
    auto       text                    = cursor(url);
    aws_uri    uri{};
    if (aws_uri_init_parse(&uri, a, &text))
        throw runtime_error("invalid S3 endpoint");
    auto       endpoint = own(&uri, aws_uri_clean_up);
    const auto prefix   = "/" + cfg.bucket + "/" + cfg.lineage_prefix + "/";
    // s3_store_t::get_immutable is const and keeps no per-call state in the reader. Each call builds
    // its own request and the CRT connection manager is thread safe, so all workers share one reader.
    auto send = [&](const import_job_t &job) {
        const auto bytes = load(job);
        create(client.get(), uri, prefix + std::string(kind_prefix(job.kind)) + "/" + job.id, bytes);
        // A 412 is safe only if the existing object is identical. Verify new objects too.
        auto actual = (*reader)->get_immutable(job.kind, job.id, bytes.size());
        if (!actual)
            throw runtime_error("S3 verification failed: " + actual.error().message);
        if (!std::ranges::equal(*actual, bytes))
            throw runtime_error("S3 verification failed: " + job.id);
    };
    std::mutex         mutex;
    std::exception_ptr first;
    std::atomic<bool>  failed{false};
    std::atomic_size_t next{0};
    auto               record = [&](std::exception_ptr e) {
        std::lock_guard lock(mutex);
        if (!first)
            first = std::move(e);
        failed = true;
    };
    auto work = [&] {
        while (!failed) {
            const auto i = next.fetch_add(1);
            if (i >= bulk.size())
                return;
            try {
                send(bulk[i]);
            }
            catch (...) {
                record(std::current_exception());
            }
        }
    };
    {
        // The jthread destructors join every worker, so every request and callback is finished
        // before this scope ends, whether or not a worker failed.
        std::vector<std::jthread> pool;
        try {
            for (std::size_t n = std::min(k_inflight, bulk.size()); n; --n)
                pool.emplace_back(work);
        }
        catch (...) {
            record(std::current_exception());
        }
    }
    if (first)
        std::rethrow_exception(first);
    // The tip commit references everything else. Send it only after all of that was verified.
    send(tip);
}
