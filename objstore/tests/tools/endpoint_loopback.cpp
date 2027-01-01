// Linked only into the isolated test plugin. Keep the original TLS name, HTTP Host and
// signed request. No manager (including an unexpected AWS fallback) can dial off-host.
#include <cstdio>
#include <cstdlib>

#include <aws/auth/credentials.h>
#include <aws/common/string.h>
#include <aws/http/connection_manager.h>
#include <aws/http/proxy.h>
#include <aws/io/tls_channel_handler.h>

extern "C" {
void __real_aws_tls_ctx_options_init_default_client(aws_tls_ctx_options *, aws_allocator *);
void
__wrap_aws_tls_ctx_options_init_default_client(aws_tls_ctx_options *options, aws_allocator *alloc)
{
    __real_aws_tls_ctx_options_init_default_client(options, alloc);
    if (const char *ca = std::getenv("TEST_CA"))
        if (aws_tls_ctx_options_override_default_trust_store_from_path(options, nullptr, ca))
            std::abort();
}

// Fail on any chain construction in endpoint mode, even if no HTTP request follows.
aws_credentials_provider *
__wrap_aws_credentials_provider_new_chain_default(aws_allocator *alloc,
                                                  const aws_credentials_provider_chain_default_options *chain)
{
    if (!std::getenv("TEST_AWS"))
        std::abort();
    aws_credentials_provider_static_options keys{};
    keys.shutdown_options  = chain->shutdown_options;
    keys.access_key_id     = aws_byte_cursor_from_c_str("DummyAWS");
    keys.secret_access_key = aws_byte_cursor_from_c_str("DummyAWSSecret");
    return aws_credentials_provider_new_static(alloc, &keys);
}

aws_http_connection_manager *__real_aws_http_connection_manager_new(aws_allocator *,
                                                                    const aws_http_connection_manager_options *);
aws_http_connection_manager *
__wrap_aws_http_connection_manager_new(aws_allocator *alloc, const aws_http_connection_manager_options *opts)
{
    const char *host = std::getenv("TEST_HOST");
    const auto *tls  = opts->tls_connection_options;
    if (!host || !aws_byte_cursor_eq_c_str(&opts->host, host) || opts->port != 443 || !tls ||
        !tls->server_name || !aws_string_eq_c_str(tls->server_name, host) || opts->proxy_options ||
        (!std::getenv("TEST_AWS") &&
         (!opts->proxy_ev_settings || opts->proxy_ev_settings->env_var_type != AWS_HPEV_DISABLE)))
        std::abort();
    auto local = *opts;
    local.host = aws_byte_cursor_from_c_str("127.0.0.1");
    local.port = std::atoi(std::getenv("TEST_PORT"));
    std::fputs("test: manager\n", stderr);
    return __real_aws_http_connection_manager_new(alloc, &local);
}
}
