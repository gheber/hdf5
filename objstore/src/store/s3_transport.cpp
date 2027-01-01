#include "s3_transport.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <utility>

#include <aws/auth/credentials.h>
#include <aws/auth/signable.h>
#include <aws/auth/signing.h>
#include <aws/auth/signing_result.h>
#include <aws/common/shutdown_types.h>
#include <aws/http/connection.h>
#include <aws/http/connection_manager.h>
#include <aws/http/proxy.h>
#include <aws/http/request_response.h>
#include <aws/io/channel_bootstrap.h>
#include <aws/io/event_loop.h>
#include <aws/io/host_resolver.h>
#include <aws/io/socket.h>
#include <aws/io/stream.h>
#include <aws/io/tls_channel_handler.h>
#include <aws/s3/s3.h>
#include <aws/s3/s3_client.h>

#include "objstore/object_store.hpp"
#include "objstore/s3_store.hpp"
#include "format_internal.hpp"

namespace m7_s3 {
#ifdef OBJSTORE_WITH_S3
static thread_local http_sink_t http_sink{};

http_sink_t
current_http_sink() noexcept
{
    return http_sink;
}

http_sink_t
set_http_sink(http_sink_t sink) noexcept
{
    return std::exchange(http_sink, sink);
}
#endif

namespace {

aws_byte_cursor
cursor(const std::string &s)
{
    return aws_byte_cursor_from_array(s.data(), s.size());
}

std::string
encode(const std::string &raw, bool keep_slashes)
{
    constexpr char hex[] = "0123456789ABCDEF";
    std::string    result;
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '.' || c == '_' || c == '~' || (keep_slashes && c == '/'))
            result += static_cast<char>(c);
        else {
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 15];
        }
    }
    return result;
}

#ifdef OBJSTORE_WITH_S3
// A slot branch can itself be named packs, nodes, commits or refs.
http_object_t
object_class(std::string_view key)
{
    const auto slash = key.rfind('/');
    if (slash == key.npos)
        return http_object_t::other;
    const auto dir = key.substr(0, slash);
    if (dir.substr(0, dir.rfind('/')).ends_with("/slots")) {
        const auto number = key.substr(slash + 1);
        uint64_t   slot{};
        const auto end = number.data() + number.size();
        auto [ptr, ec] = std::from_chars(number.data(), end, slot);
        if (ec == std::errc{} && ptr == end && slot && number.front() != '0')
            return http_object_t::slot;
    }
    if (dir.ends_with("/packs"))
        return http_object_t::pack;
    if (dir.ends_with("/nodes"))
        return http_object_t::node;
    if (dir.ends_with("/commits"))
        return http_object_t::commit;
    if (dir.ends_with("/refs"))
        return http_object_t::ref;
    return http_object_t::other;
}
#endif

bool
immutable_path(std::string_view path)
{
    for (std::string_view dir : {"lineage/packs/", "lineage/nodes/", "lineage/commits/"})
        if (path.starts_with(dir) && objstore::validate_object_id(path.substr(dir.size())))
            return true;
    return false;
}

#ifdef OBJSTORE_LIVE_S3_SLOTS
bool
slot_path(std::string_view path)
{
    constexpr std::string_view root = "lineage/slots/";
    if (!path.starts_with(root))
        return false;
    path.remove_prefix(root.size());
    const auto slash = path.find('/');
    if (slash == path.npos || !objstore::validate_branch_name(path.substr(0, slash)))
        return false;
    path.remove_prefix(slash + 1);
    uint64_t n{};
    auto     end   = path.data() + path.size();
    auto [ptr, ec] = std::from_chars(path.data(), end, n);
    return ec == std::errc{} && ptr == end && n && path.front() != '0';
}
#endif

using steady_clock_t = std::chrono::steady_clock;
using deadline_t     = steady_clock_t::time_point;

struct completion_t {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;

    void
    signal()
    {
        std::lock_guard<std::mutex> lock(mutex);
        done = true;
        cv.notify_one();
    }

    static void
    notify(void *data)
    {
        static_cast<completion_t *>(data)->signal();
    }

    bool
    wait_until(deadline_t deadline)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_until(lock, deadline, [this] { return done; });
    }

    void
    wait()
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait(lock, [this] { return done; });
    }
};

// Releasing the last reference starts shutdown. Keep the callback and the next
// layer down alive until shutdown completes, including on partial initialization.
template <class T, auto release> struct async_owner_t {
    completion_t                          shutdown;
    std::unique_ptr<T, decltype(release)> handle{nullptr, release};

    ~async_owner_t()
    {
        if (handle) {
            handle.reset();
            shutdown.wait();
        }
    }
};

struct request_t {
    completion_t destroyed;
    response_t   response;
    size_t       limit;
    int          expected_status;
    bool         head;
    bool         bounded_get   = false;
    bool         live_exchange = false;
    bool         ref_exchange  = false; // Test-only ref exchange: report every status, bounded body.
    size_t       sent          = 0;     // Request body size, for the byte budget.

#ifdef OBJSTORE_WITH_S3
    using clock_t = std::chrono::steady_clock;
    http_exchange_t     event{};
    clock_t::time_point start{};
    bool                measuring = false;

    static std::uint64_t
    elapsed(clock_t::time_point from)
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(clock_t::now() - from).count();
    }
#endif
    static int
    headers(aws_http_stream *, aws_http_header_block block, const aws_http_header *fields, size_t count,
            void *data)
    {
        if (block != AWS_HTTP_HEADER_BLOCK_MAIN)
            return AWS_OP_SUCCESS;
        auto &state = *static_cast<request_t *>(data);
        auto &out   = state.response;
        try {
            for (size_t i = 0; i < count; ++i) {
                const auto  &field  = fields[i];
                std::string *target = nullptr;
                if (aws_byte_cursor_eq_c_str_ignore_case(&field.name, "Content-Length"))
                    target = &out.length;
                else if (aws_byte_cursor_eq_c_str_ignore_case(&field.name, "Content-Range"))
                    target = &out.range;
                else if (aws_byte_cursor_eq_c_str_ignore_case(&field.name, "x-amz-version-id"))
                    target = &out.version;
#ifdef OBJSTORE_LIVE_S3_SLOTS
                else if (state.ref_exchange &&
                         aws_byte_cursor_eq_c_str_ignore_case(&field.name, "x-amz-delete-marker"))
                    return aws_raise_error(AWS_ERROR_HTTP_INVALID_HEADER_VALUE);
#endif
                else if (state.ref_exchange && aws_byte_cursor_eq_c_str_ignore_case(&field.name, "ETag"))
                    target = &out.etag;
                if (target) {
                    if (!target->empty() || !field.value.len || field.value.len > 8192)
                        return aws_raise_error(AWS_ERROR_HTTP_INVALID_HEADER_VALUE);
                    target->assign(reinterpret_cast<const char *>(field.value.ptr), field.value.len);
                }
            }
            return AWS_OP_SUCCESS;
        }
        catch (...) {
            return aws_raise_error(AWS_ERROR_OOM);
        }
    }

    static int
    headers_done(aws_http_stream *stream, aws_http_header_block block, void *data)
    {
        if (block != AWS_HTTP_HEADER_BLOCK_MAIN)
            return AWS_OP_SUCCESS;
        auto &state = *static_cast<request_t *>(data);
        auto &out   = state.response;
#ifdef OBJSTORE_WITH_S3
        if (state.measuring)
            state.event.ttfb_ns = elapsed(state.start); // End of main headers, not first wire byte.
#endif
        if (aws_http_stream_get_incoming_response_status(stream, &out.status))
            return AWS_OP_ERR;
        // Preserve the status for store error mapping, but never drain error
        // bodies or an entire object returned in place of a range.
        if (!state.ref_exchange && out.status != state.expected_status)
            return aws_raise_error(AWS_ERROR_HTTP_INVALID_STATUS_CODE);
        // S3 error XML can be chunked. CRT checks framing; body() still enforces the cap.
        if (state.live_exchange && out.status >= 400 && out.length.empty())
            return AWS_OP_SUCCESS;
        if (!state.head) {
            size_t     length;
            const auto end = out.length.data() + out.length.size();
            auto [ptr, ec] = std::from_chars(out.length.data(), end, length);
            if (ec != std::errc{} || ptr != end ||
                ((state.ref_exchange || state.bounded_get) ? length > state.limit : length != state.limit))
                return aws_raise_error(AWS_ERROR_HTTP_INVALID_HEADER_VALUE);
            if (state.bounded_get)
                state.limit = length; // Tighten the streaming cap to the accepted Content-Length.
        }
        return AWS_OP_SUCCESS;
    }

    static int
    body(aws_http_stream *, const aws_byte_cursor *chunk, void *data)
    {
        auto &state = *static_cast<request_t *>(data);
#ifdef OBJSTORE_WITH_S3
        if (state.measuring)
            state.event.response_body_bytes += chunk->len;
#endif
        auto &bytes = state.response.body;
        if (chunk->len > state.limit - bytes.size())
            return aws_raise_error(AWS_ERROR_SHORT_BUFFER);
        try {
            if (chunk->len)
                bytes.insert(bytes.end(), chunk->ptr, chunk->ptr + chunk->len);
            return AWS_OP_SUCCESS;
        }
        catch (...) {
            return aws_raise_error(AWS_ERROR_OOM);
        }
    }

    response_t
    send(aws_http_connection *connection, aws_http_message *message, deadline_t deadline)
    {
        if (deadline != deadline_t::max() && steady_clock_t::now() >= deadline)
            return {};
        aws_http_make_request_options options{};
        options.self_size                     = sizeof(options);
        options.request                       = message;
        options.user_data                     = this;
        options.on_response_headers           = headers;
        options.on_response_header_block_done = headers_done;
        options.on_response_body              = body;
        options.on_complete                   = [](aws_http_stream *, int error, void *data) {
            static_cast<request_t *>(data)->response.ok = error == AWS_ERROR_SUCCESS;
        };
        options.on_destroy = [](void *data) { static_cast<request_t *>(data)->destroyed.signal(); };
        auto *stream       = aws_http_connection_make_request(connection, &options);
        if (!stream)
            return {};
        const int failed = aws_http_stream_activate(stream);
        aws_http_stream_release(stream);
        // Unlike on_complete, on_destroy also runs if activation failed.
        // This HTTP/1.1 lease is exclusive. Close even on a stalled upload or partial
        // reply, then drain callbacks before releasing the stack state and PUT buffer.
        if (deadline == deadline_t::max())
            destroyed.wait();
        else if (!destroyed.wait_until(deadline)) {
            aws_http_connection_close(connection);
            destroyed.wait();
            return {};
        }
        return failed ? response_t{} : std::move(response);
    }
};

// No URI decoding or normalization. Reject empty labels, escapes, userinfo, ports and paths.
bool
valid_labels(std::string_view name)
{
    for (;;) {
        const auto dot   = name.find('.');
        const auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != label.npos)
            return false;
        if (dot == name.npos)
            return true;
        name.remove_prefix(dot + 1);
    }
}

struct endpoint_t {
    std::string_view host;
    aws_byte_cursor  access, secret;
};

class s3_transport_t final : public transport_t {
    std::string                                                                     prefix, authority, region;
    async_owner_t<aws_event_loop_group, aws_event_loop_group_release>               loops;
    async_owner_t<aws_host_resolver, aws_host_resolver_release>                     resolver;
    async_owner_t<aws_client_bootstrap, aws_client_bootstrap_release>               bootstrap;
    async_owner_t<aws_credentials_provider, aws_credentials_provider_release>       provider;
    async_owner_t<aws_http_connection_manager, aws_http_connection_manager_release> pool;

    bool explicit_endpoint = false;
    bool scoped = false, reserved = false;
#ifdef OBJSTORE_LIVE_S3_SLOTS
    bool        slots = false, read_only = false;
    std::string loopback_root;
#endif
    std::atomic<bool>     created_probe = false;
    deadline_t            deadline      = deadline_t::max();
    std::atomic<unsigned> remaining{0};
    unsigned              max_retries = 0;
    // Budget of request plus response body bytes. Each exchange reserves its worst case up front.
    bool                            byte_limited = false;
    std::atomic<unsigned long long> bytes_left{0};

    bool
    init_io(unsigned threads)
    {
        auto                         *allocator = aws_default_allocator();
        aws_shutdown_callback_options shutdown{completion_t::notify, &loops.shutdown};
        loops.handle.reset(aws_event_loop_group_new_default(allocator, threads, &shutdown));
        if (!loops.handle)
            return false;
        shutdown.shutdown_callback_user_data = &resolver.shutdown;
        aws_host_resolver_default_options dns{};
        dns.max_entries      = 16;
        dns.el_group         = loops.handle.get();
        dns.shutdown_options = &shutdown;
        resolver.handle.reset(aws_host_resolver_new_default(allocator, &dns));
        if (!resolver.handle)
            return false;
        aws_client_bootstrap_options options{};
        options.event_loop_group     = loops.handle.get();
        options.host_resolver        = resolver.handle.get();
        options.on_shutdown_complete = completion_t::notify;
        options.user_data            = &bootstrap.shutdown;
        bootstrap.handle.reset(aws_client_bootstrap_new(allocator, &options));
        return bootstrap.handle != nullptr;
    }

    bool
    sign(aws_http_message *message, bool put = false)
    {
        auto                                                          *allocator = aws_default_allocator();
        std::unique_ptr<aws_signable, decltype(&aws_signable_destroy)> signable(
            aws_signable_new_http_request(allocator, message), aws_signable_destroy);
        if (!signable)
            return false;
        aws_signing_config_aws signing{};
        aws_s3_init_default_signing_config(&signing, cursor(region), provider.handle.get());
        signing.signature_type = AWS_ST_HTTP_REQUEST_HEADERS;
        if (put) {
            // Hash the attached seekable stream, not the S3 default payload placeholder.
            signing.signed_body_value  = {};
            signing.signed_body_header = AWS_SBHT_X_AMZ_CONTENT_SHA256;
        }
        aws_date_time_init_now(&signing.date);
        struct signing_t {
            aws_http_message *message;
            bool              ok = false;
            completion_t      done;
        } state{message, false, {}};
        auto apply = [](aws_signing_result *result, int error, void *data) {
            auto &state = *static_cast<signing_t *>(data);
            state.ok =
                !error && result &&
                !aws_apply_signing_result_to_http_request(state.message, aws_default_allocator(), result);
            state.done.signal();
        };
        if (aws_sign_request_aws(allocator, signable.get(),
                                 reinterpret_cast<const aws_signing_config_base *>(&signing), apply, &state))
            return false;
        state.done.wait();
        return state.ok;
    }

    response_t
    exchange(aws_http_message *message, request_t &state, bool get)
    {
        if (deadline == deadline_t::max())
            return attempt(message, state);

        for (unsigned retries = 0;; ++retries) {
            auto left = remaining.load();
            while (left && !remaining.compare_exchange_weak(left, left - 1)) {
            }
            if (!left || steady_clock_t::now() >= deadline)
                return {};
            unsigned long long reserved_bytes = 0;
            if (byte_limited) {
                reserved_bytes = state.sent + (state.head ? 0 : state.limit);
                auto room      = bytes_left.load();
                while (room >= reserved_bytes &&
                       !bytes_left.compare_exchange_weak(room, room - reserved_bytes)) {
                }
                if (room < reserved_bytes)
                    return {};
            }

            // Each retry needs fresh callback state, including the destruction latch.
            request_t next{};
            next.limit           = state.limit;
            next.head            = state.head;
            next.expected_status = state.expected_status;
            next.bounded_get     = state.bounded_get;
            next.live_exchange   = state.live_exchange;
            next.ref_exchange    = state.ref_exchange;
            next.sent            = state.sent;
#ifdef OBJSTORE_WITH_S3
            next.event       = state.event;
            next.event.retry = retries != 0;
#endif
            auto reply = attempt(message, next);
            if (byte_limited) {
                // Give back what the worst case reserved but the exchange did not use.
                const unsigned long long used = state.sent + reply.body.size();
                if (used < reserved_bytes)
                    bytes_left += reserved_bytes - used;
            }
            if (steady_clock_t::now() >= deadline)
                return {};
            if (!get)
                return reply;
            switch (reply.status) {
                case 408:
                case 429:
                case 500:
                case 502:
                case 503:
                case 504:
                    if (retries == max_retries)
                        return {};
                    break;
                default:
                    return reply;
            }
        }
    }

    response_t
    attempt(aws_http_message *message, request_t &state)
    {
        struct acquisition_t {
            completion_t         ready;
            aws_http_connection *connection = nullptr;
        } lease;
        auto acquired = [](aws_http_connection *connection, int, void *data) {
            auto &lease      = *static_cast<acquisition_t *>(data);
            lease.connection = connection;
            lease.ready.signal();
        };
#ifdef OBJSTORE_WITH_S3
        const auto sink = http_sink;
        state.measuring = sink.record != nullptr;
        if (state.measuring) {
            if (!sink.admit || !sink.admit(state.event.method, sink.user))
                return {};
            state.start = request_t::clock_t::now();
        }
#endif
        if (deadline == deadline_t::max()) {
            aws_http_connection_manager_acquire_connection(pool.handle.get(), acquired, &lease);
            lease.ready.wait();
        }
        else {
            // A timed-out waiter transfers ownership to the callback under the same
            // lock. CRT fails outstanding acquisitions during manager shutdown.
            struct pending_t : acquisition_t {
                aws_http_connection_manager *manager{};
                bool                         abandoned = false;
            };
            auto pending     = std::make_unique<pending_t>();
            pending->manager = pool.handle.get();
            auto finish      = [](aws_http_connection *connection, int, void *data) {
                auto            *p = static_cast<pending_t *>(data);
                std::unique_lock lock(p->ready.mutex);
                if (p->abandoned) {
                    lock.unlock();
                    std::unique_ptr<pending_t> cleanup(p);
                    if (connection)
                        aws_http_connection_manager_release_connection(p->manager, connection);
                    return;
                }
                p->connection = connection;
                p->ready.done = true;
                p->ready.cv.notify_one();
            };
            aws_http_connection_manager_acquire_connection(pool.handle.get(), finish, pending.get());
            std::unique_lock lock(pending->ready.mutex);
            if (!pending->ready.cv.wait_until(lock, deadline, [&] { return pending->ready.done; }))
                pending.release()->abandoned = true;
            else
                lease.connection = pending->connection;
        }
#ifdef OBJSTORE_WITH_S3
        if (state.measuring)
            state.event.acquire_ns = request_t::elapsed(state.start);
#endif
        auto release = [this](aws_http_connection *connection) {
            aws_http_connection_manager_release_connection(pool.handle.get(), connection);
        };
        std::unique_ptr<aws_http_connection, decltype(release)> connection(lease.connection, release);
#ifdef OBJSTORE_WITH_S3
        if (state.measuring) {
            response_t reply{};
            if (connection) {
                state.start           = request_t::clock_t::now();
                reply                 = state.send(connection.get(), message, deadline);
                state.event.stream_ns = request_t::elapsed(state.start);
                state.event.status    = reply.status;
                state.event.ok        = reply.ok;
            }
            // send waits for on_destroy before we consume the CRT callback fields.
            sink.record(state.event, sink.user);
            return reply;
        }
#endif
        if (!connection)
            return {};
        return state.send(connection.get(), message, deadline);
    }

  public:
    bool
    init(const std::string &bucket, const std::string &aws_region, unsigned port, unsigned connect_ms,
         unsigned max_connections, const endpoint_t *endpoint)
    {
        explicit_endpoint = endpoint != nullptr;
        // The CRT spreads connections over the loops and copies each response body on the loop that
        // owns its connection, so one loop per connection (up to the core count) removes the bottleneck.
        const auto cores = std::max(1u, std::thread::hardware_concurrency());
        if (!init_io(static_cast<uint16_t>(std::clamp(max_connections, 1u, cores))))
            return false;
        auto *allocator = aws_default_allocator();
        region          = aws_region;
        aws_socket_options socket{};
        socket.type               = AWS_SOCKET_STREAM;
        socket.domain             = AWS_SOCKET_IPV4;
        socket.connect_timeout_ms = connect_ms;
        aws_http_connection_manager_options options{};
        options.bootstrap                   = bootstrap.handle.get();
        options.socket_options              = &socket;
        options.max_connections             = max_connections;
        options.port                        = port ? port : 443;
        options.shutdown_complete_callback  = completion_t::notify;
        options.shutdown_complete_user_data = &pool.shutdown;
        proxy_env_var_settings     no_proxy{};
        aws_tls_connection_options tls{};
        if (port) {
            authority                 = "127.0.0.1:" + std::to_string(port);
            prefix                    = "/" + encode(bucket, false) + "/";
            options.host              = aws_byte_cursor_from_c_str("127.0.0.1");
            no_proxy.env_var_type     = AWS_HPEV_DISABLE;
            options.proxy_ev_settings = &no_proxy;
        }
        else {
            if (endpoint) {
                authority                 = endpoint->host;
                prefix                    = "/" + bucket + "/";
                no_proxy.env_var_type     = AWS_HPEV_DISABLE;
                options.proxy_ev_settings = &no_proxy;
            }
            else {
                // A wildcard TLS certificate cannot match multiple bucket labels.
                const bool path_style = bucket.find('.') != std::string::npos;
                authority             = (path_style ? std::string{} : bucket + ".") + "s3." + region +
                            (region.compare(0, 3, "cn-") == 0 ? ".amazonaws.com.cn" : ".amazonaws.com");
                prefix = path_style ? "/" + bucket + "/" : "/";
            }
            options.host = cursor(authority);
            aws_tls_ctx_options defaults{};
            aws_tls_ctx_options_init_default_client(&defaults, allocator);
            if (endpoint)
                aws_tls_ctx_options_set_verify_peer(&defaults, true);
            std::unique_ptr<aws_tls_ctx, decltype(&aws_tls_ctx_release)> context(
                aws_tls_client_ctx_new(allocator, &defaults), aws_tls_ctx_release);
            aws_tls_ctx_options_clean_up(&defaults);
            if (!context)
                return false;
            if (endpoint) {
                aws_credentials_provider_static_options keys{};
                keys.shutdown_options  = {completion_t::notify, &provider.shutdown};
                keys.access_key_id     = endpoint->access;
                keys.secret_access_key = endpoint->secret;
                provider.handle.reset(aws_credentials_provider_new_static(allocator, &keys));
            }
            else {
                aws_credentials_provider_chain_default_options chain{};
                chain.bootstrap        = bootstrap.handle.get();
                chain.tls_ctx          = context.get();
                chain.shutdown_options = {completion_t::notify, &provider.shutdown};
                provider.handle.reset(aws_credentials_provider_new_chain_default(allocator, &chain));
            }
            if (!provider.handle)
                return false;
            aws_tls_connection_options_init_from_ctx(&tls, context.get());
            if (aws_tls_connection_options_set_server_name(&tls, allocator, &options.host)) {
                aws_tls_connection_options_clean_up(&tls);
                return false;
            }
            options.tls_connection_options = &tls;
        }
        pool.handle.reset(aws_http_connection_manager_new(allocator, &options));
        if (!port)
            aws_tls_connection_options_clean_up(&tls);
        return pool.handle != nullptr;
    }

#ifdef OBJSTORE_LIVE_S3_SLOTS
    void
    limit_slots(const live_write_config_t &config, deadline_t end)
    {
        loopback_root = config.prefix + "/";
        deadline      = end;
        remaining     = config.max_requests;
        max_retries   = config.max_retries;
        byte_limited  = config.max_bytes != 0;
        bytes_left    = config.max_bytes;
    }

    response_t
    slot_read(bool head, const std::string &key, const std::string &version, const std::string &range,
              size_t limit) override
    {
        if (!slots || !scoped || !reserved || loopback_root.empty() || !key.starts_with(loopback_root) ||
            key.size() > 1024)
            return {};
        // init_slots already appended the run root to the transport's wire prefix.
        const auto                 relative = key.substr(loopback_root.size());
        constexpr std::string_view external = "external/";
        if (!relative.starts_with(external))
            return request(head, relative, version, range, limit);
        if (!objstore::validate_external_key(std::string_view(relative).substr(external.size())) ||
            version.empty() || version == "null" || !objstore::format_detail::valid_version_text(version))
            return {};
        return read_object(head, relative, version, range, limit, read_kind_t::external);
    }

    bool
    slot_bounded_get_admitted(const std::string &key) const override
    {
        if (!slots || !scoped || !reserved || loopback_root.empty() || !key.starts_with(loopback_root) ||
            key.size() > 1024)
            return false;
        const auto relative = std::string_view(key).substr(loopback_root.size());
        return !relative.starts_with("external/") && immutable_path(relative);
    }

    response_t
    slot_bounded_get(const std::string &key, size_t limit) override
    {
        if (!slot_bounded_get_admitted(key))
            return {};
        return read_object(false, key.substr(loopback_root.size()), {}, {}, limit, read_kind_t::lineage,
                           true);
    }

    bool
    init_slots(const live_write_config_t &config, const std::string &expected = "M7.8d", bool attach = false)
    {
        slots = true;
        if (config.allow_write && !attach)
            return reserve(config.prefix, expected);
        prefix += config.prefix + "/";
        read_only = scoped = true;
        const auto marker  = ref_request("GET", "_reserved", {}, {}, {}, 4096);
        reserved           = marker.ok && marker.status == 200 && marker.range.empty() &&
                   std::string(marker.body.begin(), marker.body.end()) == expected;
        read_only = !reserved || !config.allow_write;
        return reserved;
    }
#endif
#ifdef OBJSTORE_LIVE_S3_WRITE
    bool
    reserve(const std::string &run, const std::string &marker = "M7.8")
    {
        prefix += run + "/";
        scoped           = true;
        const auto reply = ref_request("PUT", "_reserved", "*", {}, marker, 4096);
        reserved         = reply.ok && reply.status == 200 && !reply.etag.empty() && reply.body.empty();
        return reserved;
    }
#endif

    response_t
    request(bool head, const std::string &key, const std::string &version, const std::string &range,
            size_t limit, read_kind_t kind = read_kind_t::lineage) override
    {
        if (scoped && (!reserved || !immutable_path(key) || !version.empty()))
            return {};
        return read_object(head, key, version, range, limit, kind);
    }

    response_t
    bounded_get(const std::string &key, size_t limit) override
    {
        if (scoped)
            return {};
        return read_object(false, key, {}, {}, limit, read_kind_t::lineage, true);
    }

  private:
    response_t
    read_object(bool head, const std::string &key, const std::string &version, const std::string &range,
                size_t limit, read_kind_t kind, bool bounded = false)
    {
        std::string path = prefix + encode(key, true);
        if (!version.empty())
            path += "?versionId=" + encode(version, false);
        std::unique_ptr<aws_http_message, decltype(&aws_http_message_release)> message(
            aws_http_message_new_request(aws_default_allocator()), aws_http_message_release);
        const auto method = aws_byte_cursor_from_c_str(head ? "HEAD" : "GET");
        auto       add    = [&](const char *name, const std::string &value) {
            aws_http_header header{};
            header.name  = aws_byte_cursor_from_c_str(name);
            header.value = cursor(value);
            return aws_http_message_add_header(message.get(), header);
        };
        if (!message || aws_http_message_set_request_method(message.get(), method) ||
            aws_http_message_set_request_path(message.get(), cursor(path)) || add("Host", authority))
            return {};
        if (!range.empty() &&
            (range.compare(0, 6, "bytes=") ||
             range.find_first_not_of("0123456789-", 6) != std::string::npos || add("Range", range)))
            return {};
        if (provider.handle && !sign(message.get()))
            return {};
        if (explicit_endpoint && !aws_http_headers_has(aws_http_message_get_const_headers(message.get()),
                                                        aws_byte_cursor_from_c_str("Authorization")))
            return {};

        request_t state{};
        state.head            = head;
        state.limit           = head ? 0 : limit;
        state.bounded_get     = bounded;
        state.expected_status = range.empty() ? 200 : 206;
#ifdef OBJSTORE_WITH_S3
        state.event.method = head ? http_method_t::head : http_method_t::get;
        state.event.ranged = !range.empty();
        state.event.object = kind == read_kind_t::external ? http_object_t::external : object_class(key);
#endif
        return exchange(message.get(), state, !head);
    }
#ifdef OBJSTORE_ENABLE_TEST_HOOKS
  public:
    response_t
    ref_request(const std::string &method, const std::string &key, const std::string &if_none_match,
                const std::string &if_match, const std::string &body, size_t limit) override
    {
        if ((method != "GET" && method != "PUT") || (method == "GET" && !body.empty()))
            return {};
        std::unique_ptr<aws_http_message, decltype(&aws_http_message_release)> message(
            aws_http_message_new_request(aws_default_allocator()), aws_http_message_release);
        if (provider.handle && !scoped)
            return {};
        constexpr std::string_view token_chars =
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._";
        const bool probe = key == "lineage/refs/etag-probe";
        if (scoped) {
            const bool create = method == "PUT" && if_none_match == "*" && if_match.empty();
#ifdef OBJSTORE_LIVE_S3_SLOTS
            if (slots) {
                const bool get = method == "GET" && if_none_match.empty() && if_match.empty();
                if (!reserved) {
                    if (key != "_reserved" || !(read_only ? get : create))
                        return {};
                }
                else if (!((get && slot_path(key)) ||
                           (!read_only && create && (slot_path(key) || immutable_path(key)))))
                    return {};
            }
            else
#endif
                if (!reserved) {
                if (!create || key != "_reserved")
                    return {};
            }
            else if (method == "GET") {
                if (!probe || !if_none_match.empty() || !if_match.empty())
                    return {};
            }
            else if (create) {
                if (!probe && !immutable_path(key))
                    return {};
            }
            // Only replace the one ref we created. Require a single quoted opaque ETag, not '*'.
            else if (!probe || !created_probe || !if_none_match.empty() || if_match.size() < 3 ||
                     if_match.front() != '"' || if_match.back() != '"' ||
                     if_match.find_first_not_of(token_chars, 1) != if_match.size() - 1)
                return {};
        }
        const auto verb = aws_byte_cursor_from_c_str(method.c_str());
        auto       add  = [&](const char *name, const std::string &value) {
            aws_http_header header{};
            header.name  = aws_byte_cursor_from_c_str(name);
            header.value = cursor(value);
            return aws_http_message_add_header(message.get(), header);
        };
        if (!message || aws_http_message_set_request_method(message.get(), verb) ||
            aws_http_message_set_request_path(message.get(), cursor(prefix + encode(key, true))) ||
            add("Host", authority))
            return {};
        if (!if_none_match.empty() && add("If-None-Match", if_none_match))
            return {};
        if (!if_match.empty() && add("If-Match", if_match))
            return {};
        aws_byte_cursor                                                        payload = cursor(body);
        std::unique_ptr<aws_input_stream, decltype(&aws_input_stream_release)> stream(
            nullptr, aws_input_stream_release);
        if (method == "PUT") {
            if (body.empty() || add("Content-Length", std::to_string(body.size())))
                return {};
            stream.reset(aws_input_stream_new_from_cursor(aws_default_allocator(), &payload));
            if (!stream)
                return {};
            aws_http_message_set_body_stream(message.get(), stream.get());
        }
        if (provider.handle && !sign(message.get(), method == "PUT"))
            return {};
        request_t state{};
        state.limit         = limit;
        state.sent          = body.size();
        state.ref_exchange  = true;
        state.live_exchange = scoped;
#ifdef OBJSTORE_WITH_S3
        state.event.method             = method == "PUT" ? http_method_t::put : http_method_t::get;
        state.event.object             = object_class(key);
        state.event.request_body_bytes = body.size();
#endif
        auto reply = exchange(message.get(), state, method == "GET");
        if (scoped && probe && if_none_match == "*" && reply.ok && reply.status == 200 &&
            !reply.etag.empty() && reply.body.empty())
            created_probe = true;
        return reply;
    }
#endif
};

std::unique_ptr<s3_transport_t>
connect_impl(const std::string &bucket, const std::string &region, unsigned port, unsigned connect_ms,
             unsigned max_connections = 4, const endpoint_t *endpoint = nullptr)
{
    if (port > 65535 || max_connections == 0 || max_connections > 256 || bucket.empty() || region.empty() ||
        bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") != std::string::npos ||
        region.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos)
        return nullptr;
    // CRT initialization is process-wide, not reference counted. Only the host
    // can know when all other users have finished and global cleanup is safe.
    static std::once_flag initialized;
    std::call_once(initialized, [] { aws_s3_library_init(aws_default_allocator()); });
    auto transport = std::make_unique<s3_transport_t>();
    if (!transport->init(bucket, region, port, connect_ms, max_connections, endpoint))
        return nullptr;
    return transport;
}

} // namespace

std::unique_ptr<transport_t>
connect(const std::string &bucket, const std::string &region, unsigned port, unsigned max_connections)
{
    return connect_impl(bucket, region, port, 10000, max_connections);
}

std::unique_ptr<transport_t>
connect_endpoint(const std::string &bucket, const std::string &endpoint, unsigned max_connections)
{
    constexpr std::string_view scheme = "https://";
    if (!endpoint.starts_with(scheme) || bucket.size() < 3 || bucket.size() > 63 || !valid_labels(bucket))
        return nullptr;
    const auto host = std::string_view(endpoint).substr(scheme.size());
    const auto dot  = host.rfind('.');
    if (host.size() > 253 || dot == host.npos || !valid_labels(host) ||
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyz", dot + 1) != host.npos ||
        host.ends_with(".localhost"))
        return nullptr;

    // The FAPL selects an origin, but cannot authorize it to receive the process's keys.
    const auto *trusted = std::getenv("HDF5_OBJSTORE_TRUSTED_ENDPOINT");
    if (!trusted || endpoint != trusted)
        return nullptr;
    const auto *access = std::getenv("HDF5_OBJSTORE_ENDPOINT_ACCESS_KEY_ID");
    const auto *secret = std::getenv("HDF5_OBJSTORE_ENDPOINT_SECRET_ACCESS_KEY");
    if (!access || !*access || !secret || !*secret)
        return nullptr;
    const std::string_view id(access), key(secret);
    if (id.size() > 128 || key.size() > 256 ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != id.npos ||
        !std::all_of(key.begin(), key.end(), [](unsigned char c) { return c >= 33 && c <= 126; }))
        return nullptr;
    const endpoint_t target{host, aws_byte_cursor_from_c_str(access), aws_byte_cursor_from_c_str(secret)};
    return connect_impl(bucket, "auto", 0, 10000, max_connections, &target);
}

bool
valid_run(const live_write_config_t &config)
{
    const std::string_view     root   = config.objperf ? "experiments/objperf/" : "experiments/publish/";
    constexpr std::string_view chars  = "abcdefghijklmnopqrstuvwxyz0123456789-";
    const auto                &bucket = config.bucket, &region = config.region;
    if (!config.prefix.starts_with(root) || bucket.size() < 3 || bucket.size() > 63 ||
        bucket.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") != std::string::npos ||
        bucket.contains("..") || bucket.contains(".-") || bucket.contains("-.") ||
        bucket.find_first_of("-.") == 0 || bucket.find_last_of("-.") == bucket.size() - 1 || region.empty() ||
        region.size() > 63 || region.find_first_not_of(chars) != std::string::npos || region.front() == '-' ||
        region.back() == '-' || config.loopback_port > 65535)
        return false;
    if (config.objperf &&
        ((!config.loopback_port && (bucket != objperf_bucket || region != objperf_region)) ||
         config.max_retries != 0 || !config.max_requests || config.max_requests > objperf_max_requests ||
         !config.max_bytes || config.max_bytes > objperf_max_bytes || !config.timeout_ms))
        return false;
    using namespace std::chrono;
    const auto     run    = std::string_view(config.prefix).substr(root.size());
    const auto     now    = duration_cast<nanoseconds>(system_clock::now().time_since_epoch());
    constexpr auto window = duration_cast<nanoseconds>(minutes(5));
    long long      stamp{};
    const auto     end = run.data() + run.size();
    auto [ptr, ec]     = std::from_chars(run.data(), end, stamp);
    return ec == std::errc{} && ptr == end && stamp >= (now - window).count() && stamp <= now.count() &&
           run.front() != '0';
}

std::unique_ptr<transport_t>
connect_live_write(const live_write_config_t &config)
{
#ifdef OBJSTORE_LIVE_S3_WRITE
    // objperf runs are budgeted and only valid through connect_slots.
    if (config.objperf || !config.allow_write || !valid_run(config))
        return nullptr;
    auto client = connect(config.bucket, config.region, config.loopback_port);
    if (!client || !static_cast<s3_transport_t &>(*client).reserve(config.prefix))
        return nullptr;
    return client;
#else
    (void)config;
    return nullptr;
#endif
}
#ifdef OBJSTORE_LIVE_S3_SLOTS
std::unique_ptr<transport_t>
loopback_slots(const live_write_config_t &config, slot_access_t access, const std::string &identity)
{
    const auto end = steady_clock_t::now() + std::chrono::milliseconds(config.timeout_ms);
    if (!config.max_requests || !config.timeout_ms)
        return nullptr;
    const auto id = objstore::parse_hex32(identity);
    if (!config.loopback_port || !config.allow_write || !valid_run(config) || !id ||
        objstore::is_all_zero(*id) || objstore::format_hex32(*id) != identity)
        return nullptr;
    if (access != slot_access_t::attach && access != slot_access_t::provision)
        return nullptr;
    // Bound pending TCP setup too: manager shutdown waits for outstanding connects.
    const auto connect_ms = config.timeout_ms < 10000 ? config.timeout_ms : 10000u;
    auto       client     = connect_impl(config.bucket, config.region, config.loopback_port, connect_ms);
    if (!client)
        return nullptr;
    client->limit_slots(config, end);
    // Synthetic control-plane GET on loopback only, before even attempting a marker PUT.
    const auto expected =
        "M8.3/create-only/retained/no-lifecycle/loopback:" + std::to_string(config.loopback_port) + "/" +
        config.region + "/" + config.bucket + "/" + config.prefix;
    const auto profile = client->request(false, config.prefix + "/_contract", {}, {}, expected.size());
    if (!profile.ok || profile.status != 200 || !profile.range.empty() || !profile.version.empty() ||
        std::string(profile.body.begin(), profile.body.end()) != expected)
        return nullptr;
    if (!client->init_slots(config, "M8.1/" + identity, access == slot_access_t::attach))
        return nullptr;
    return client;
}

std::unique_ptr<transport_t>
connect_slots(const live_write_config_t &config)
{
    if (!valid_run(config))
        return nullptr;
    auto client = connect(config.bucket, config.region, config.loopback_port);
    if (!client)
        return nullptr;
    // Bound the reservation too. The deadline covers the whole run, as for loopback.
    if (config.objperf)
        static_cast<s3_transport_t &>(*client).limit_slots(
            config, steady_clock_t::now() + std::chrono::milliseconds(config.timeout_ms));
    if (!static_cast<s3_transport_t &>(*client).init_slots(config))
        return nullptr;
    return client;
}
#endif
} // namespace m7_s3

bool
objstore::s3_store_t::allows_parallel_pack_reads() const noexcept
{
    // Request, signing and lease state are per exchange. The CRT manager pools cfg.max_connections.
    // Workers cannot inherit the caller's admission and recording hooks.
#ifdef OBJSTORE_WITH_S3
    const auto &sink = m7_s3::http_sink;
    return !sink.vfd_slots && !sink.parallel_ranges && !sink.record && !sink.admit && !sink.user;
#else
    return true;
#endif
}
