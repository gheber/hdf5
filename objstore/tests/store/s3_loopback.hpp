#pragma once

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <exception>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "store_test_common.hpp"

namespace objstore_test {

// A synchronous, anonymous HTTP fixture. Configure the responder before start(),
// and inspect its observations only after stop() has joined the worker.
struct s3_loopback_t {
    struct socket_t {
        int fd;
        ~socket_t()
        {
            ::close(fd);
        }
    };

    socket_t                 listener{::socket(AF_INET, SOCK_STREAM, 0)};
    unsigned                 port;
    std::vector<std::string> requests;
    unsigned                 early_closes = 0;
    std::exception_ptr       failure;
    std::jthread             worker;

    s3_loopback_t()
    {
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size       = sizeof(addr);
        CHECK(listener.fd >= 0);
        CHECK(::bind(listener.fd, reinterpret_cast<sockaddr *>(&addr), size) == 0);
        CHECK(::getsockname(listener.fd, reinterpret_cast<sockaddr *>(&addr), &size) == 0);
        port = ntohs(addr.sin_port);
        CHECK(port != 0 && ::listen(listener.fd, 8) == 0);
    }

    void
    start(auto respond)
    {
        worker = std::jthread([this, respond](std::stop_token stop) {
            try {
                while (!stop.stop_requested()) {
                    socket_t client{::accept(listener.fd, nullptr, nullptr)};
                    if (stop.stop_requested())
                        break;
                    CHECK(client.fd >= 0);
                    std::string request;
                    while (!request.contains("\r\n\r\n")) {
                        char buf[4096];
                        auto n = ::recv(client.fd, buf, sizeof(buf), 0);
                        CHECK(n > 0 && request.size() < 16384);
                        request.append(buf, n);
                    }
                    std::istringstream input(request);
                    std::string        method, path, line, range;
                    CHECK(input >> method >> path);
                    requests.push_back(method + " " + path);
                    CHECK(method == "HEAD" || method == "GET");
                    while (std::getline(input, line)) {
                        for (auto &c : line)
                            c = std::tolower(static_cast<unsigned char>(c));
                        CHECK(!line.starts_with("authorization:") &&
                              !line.starts_with("x-amz-security-token:"));
                        if (line.starts_with("range:"))
                            range = line.substr(line.find_first_not_of(" \t", 6));
                    }
                    auto             reply = respond(method, path, range);
                    std::string_view remaining(reply);
                    while (!remaining.empty()) {
                        auto n = ::send(client.fd, remaining.data(), remaining.size(), MSG_NOSIGNAL);
                        CHECK(n > 0);
                        remaining.remove_prefix(n);
                    }
                    if (request.starts_with("GET /bucket/external/fault/oversized-")) {
                        // Withhold the rest. A streaming client cancels without waiting for EOF.
                        timeval timeout{5, 0};
                        CHECK(::setsockopt(client.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ==
                              0);
                        char byte;
                        auto n = ::recv(client.fd, &byte, 1, 0);
                        CHECK(n == 0 || (n < 0 && errno == ECONNRESET));
                        ++early_closes;
                    }
                }
            }
            catch (...) {
                failure = std::current_exception();
                ::shutdown(listener.fd, SHUT_RDWR);
            }
        });
    }

    void
    stop()
    {
        if (worker.joinable()) {
            worker.request_stop();
            ::shutdown(listener.fd, SHUT_RDWR);
            worker.join();
        }
    }
    ~s3_loopback_t()
    {
        stop();
    }
};

} // namespace objstore_test
