#include <algorithm>
#include <future>
#include <stdexcept>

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
    std::promise<int>           result;
    aws_s3_meta_request_options options{};
    options.type            = AWS_S3_META_REQUEST_TYPE_DEFAULT;
    options.operation_name  = aws_byte_cursor_from_c_str("PutObject");
    options.endpoint        = &endpoint;
    options.message         = msg.get();
    options.user_data       = &result;
    options.finish_callback = [](aws_s3_meta_request *, const aws_s3_meta_request_result *r, void *data) {
        const bool complete =
            r->error_code == AWS_ERROR_SUCCESS ||
            (r->error_code == AWS_ERROR_S3_INVALID_RESPONSE_STATUS && r->response_status == 412);
        static_cast<std::promise<int> *>(data)->set_value(complete ? r->response_status : 0);
    };
    auto request = own(aws_s3_client_make_meta_request(client, &options), aws_s3_meta_request_release);
    auto status  = result.get_future().get();
    if (status != 200 && status != 412)
        throw runtime_error("conditional PUT failed: " + std::to_string(status));
}
} // namespace

void
upload(const s3_store_config_t &cfg, const std::function<void(const put_t &)> &copy)
{
    // Validate the destination and initialize CRT through the production reader first.
    auto reader = s3_store_t::open(cfg);
    if (!reader)
        throw runtime_error(reader.error().message);
    auto *a     = aws_default_allocator();
    auto  loops = own(aws_event_loop_group_new_default(a, 1, nullptr), aws_event_loop_group_release);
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
    copy([&](immutable_kind_t kind, const std::string &id, std::span<const std::byte> bytes) {
        create(client.get(), uri, prefix + std::string(kind_prefix(kind)) + "/" + id, bytes);
        // A 412 is safe only if the existing object is identical. Verify new objects too.
        auto actual = (*reader)->get_immutable(kind, id, bytes.size());
        if (!actual)
            throw runtime_error("S3 verification failed: " + actual.error().message);
        if (!std::ranges::equal(*actual, bytes))
            throw runtime_error("S3 verification failed: " + id);
    });
}
