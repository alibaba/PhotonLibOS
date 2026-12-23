/*
Copyright 2022 The Photon Authors

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

#include <fcntl.h>
#include <time.h>
#include <netinet/tcp.h>
#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

#include <photon/net/socket.h>
#include <photon/net/security-context/tls-stream.h>
#include <photon/common/alog.h>
// Preinclude implementation dependencies so fault injection affects only its
// explicit allocation, not inline allocation helpers in their headers.
#include "../client.h"
#include <bitset>
#include <algorithm>
#include <random>
#include <photon/common/alog-stdstring.h>
#include <photon/common/iovector.h>
#include <photon/common/string_view.h>
#include <photon/net/security-context/tls-stream.h>
#include <photon/net/utils.h>
#include <photon/photon.h>

static bool fail_response_allocation = false;
static int response_allocation_failures = 0;
static void* client_test_malloc(size_t size) {
    if (fail_response_allocation) {
        ++response_allocation_failures;
        errno = ENOMEM;
        return nullptr;
    }
    return ::malloc(size);
}
#define malloc client_test_malloc
#include "../client.cpp"
#undef malloc
#include "../server.h"
#include <photon/io/fd-events.h>
#include <photon/thread/thread11.h>
#include <photon/common/stream.h>
#include <photon/common/memory-stream/memory-stream.h>
#include <photon/fs/localfs.h>
// Both filesystem.h and base_socket.h define UNIMPLEMENTED.
#pragma push_macro("UNIMPLEMENTED")
#undef UNIMPLEMENTED
#include "../../base_socket.h"
#pragma pop_macro("UNIMPLEMENTED")
#include "../../../test/gtest.h"
#include "../../test/cert-key.cpp"
#include "../../security-context/test/test_cert_utils.h"
#include "to_url.h"

using namespace photon::net;
using namespace photon::net::http;

static char socket_buf[] =
    "this is a http_client request body text for socket stream";

int socket_put_cb(void* self, IStream* stream) {
    auto ret = stream->write(socket_buf, sizeof(socket_buf));
    EXPECT_EQ(sizeof(socket_buf), ret);
    return (sizeof(socket_buf) == ret) ? 0 : -1;
}

int socket_get_cb(void* self, IStream* stream) { return 0; }

int timeout_writer(void *self, IStream* stream) {
    photon::thread_usleep(5 * 1000ULL * 1000ULL);
    char c = '1';
    stream->write((void*)&c, 1);
    return 0;
}

class SimpleHandler : public http::HTTPHandler {
public:
    int handle_request(http::Request& req, http::Response& resp, std::string_view) {
        std::string url_path(req.target());
        resp.set_result(200);
        resp.headers.content_length(url_path.size());
        resp.headers.insert("Content-Type", "application/octet-stream");
        auto n = resp.write(url_path.data(), url_path.size());
        if (n != (ssize_t) url_path.size()) {
            LOG_ERRNO_RETURN(0, -1, "send body failed");
        }
        return 0;
    }
};

class ResponseReadStream : public SocketStreamBase {
public:
    std::string_view input;
    size_t scalar_recv_limit = SIZE_MAX;
    int max_iov_count = 0;
    bool check_chunk_bounds = false;
    bool fail_recv = false;
    uint64_t timeout_us = -1ULL;

    uint64_t timeout() const override { return timeout_us; }
    void timeout(uint64_t value) override { timeout_us = value; }

    ssize_t read(void* buf, size_t count) override {
        auto size = std::min(count, input.size());
        memcpy(buf, input.data(), size);
        input.remove_prefix(size);
        return size;
    }

    ssize_t recv(void* buf, size_t count, int) override {
        return read(buf, std::min(count, scalar_recv_limit));
    }

    ssize_t recv(const iovec* iov, int iovcnt, int) override {
        iovector_view dest((struct iovec*)iov, iovcnt);
        auto requested = dest.sum();
        if (check_chunk_bounds) {
            auto chunk_end = input.find("\r\n");
            EXPECT_TRUE(chunk_end != std::string_view::npos);
            EXPECT_LE(requested, chunk_end);
        }
        max_iov_count = std::max(max_iov_count, iovcnt);
        if (fail_recv) {
            input.remove_prefix(dest.memcpy_from(input.data(), 1));
            errno = EIO;
            return -1;
        }
        auto copied = dest.memcpy_from(input.data(), std::min(requested, input.size()));
        input.remove_prefix(copied);
        return copied;
    }
};

class ReadableResponse : public Response {
public:
    using Response::skip_remain;

    char m_header_buf[8192];
    int receive(ISocketStream *stream) {
        reset(m_header_buf, sizeof(m_header_buf), false, stream);
        return receive_header();
    }
};

TEST(http_client, fixed_length_body_readv_preserves_next_response) {
    ResponseReadStream stream;
    stream.input = "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nabc";
    ReadableResponse resp;
    ASSERT_EQ(0, resp.receive(&stream));

    stream.input = "defghiHTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n";
    char first[2], second[3], third[3], last[] = "xxxx";
    const iovec iov[] = {{first, sizeof(first)}, {second, sizeof(second)},
                         {third, sizeof(third)}, {last, sizeof(last) - 1}};
    ASSERT_EQ(9, resp.readv(iov, 4));
    EXPECT_EQ("ab", std::string_view(first, sizeof(first)));
    EXPECT_EQ("cde", std::string_view(second, sizeof(second)));
    EXPECT_EQ("fgh", std::string_view(third, sizeof(third)));
    EXPECT_STREQ("ixxx", last);
    EXPECT_GT(stream.max_iov_count, 1);
    EXPECT_EQ(0, resp.readv(iov, 4));

    ASSERT_EQ(0, resp.receive(&stream));
    EXPECT_EQ(204, resp.status_code());
}

TEST(http_client, response_readv_skips_empty_iovecs) {
    struct ResponseParts {
        std::string_view prefetched;
        std::string_view remaining;
    };
    const ResponseParts responses[] = {
        {"HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nab", "c"},
        {"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nab", "c\r\n0\r\n\r\n"},
    };
    for (const auto& response : responses) {
        for (bool use_mutable : {false, true}) {
            SCOPED_TRACE(use_mutable);
            ResponseReadStream stream;
            stream.input = response.prefetched;
            ReadableResponse resp;
            ASSERT_EQ(0, resp.receive(&stream));
            stream.input = response.remaining;

            iovec empty[2] = {};
            ASSERT_EQ(0, use_mutable ? resp.readv_mutable(empty, 2) : resp.readv(empty, 2));
            EXPECT_EQ(response.remaining, stream.input);

            char first, last[] = "xxx";
            iovec iov[] = {{nullptr, 0}, {&first, 1}, {nullptr, 0},
                           {last, sizeof(last) - 1}, {nullptr, 0}};
            ASSERT_EQ(3, use_mutable ? resp.readv_mutable(iov, 5) : resp.readv(iov, 5));
            EXPECT_EQ('a', first);
            EXPECT_STREQ("bcx", last);
            if (use_mutable) {
                EXPECT_EQ(last + 2, iov[1].iov_base);
                EXPECT_EQ(1, iov[1].iov_len);
            } else {
                EXPECT_EQ(0, iov[0].iov_len);
                EXPECT_EQ(&first, iov[1].iov_base);
                EXPECT_EQ(1, iov[1].iov_len);
                EXPECT_EQ(last, iov[3].iov_base);
                EXPECT_EQ(sizeof(last) - 1, iov[3].iov_len);
            }
        }
    }
}

TEST(http_client, fixed_length_body_readv_returns_partial_data_at_eof) {
    ResponseReadStream stream;
    stream.input = "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nab";
    ReadableResponse resp;
    ASSERT_EQ(0, resp.receive(&stream));

    stream.input = "cd";
    char first[2], second[] = "xxx", third[] = "xxx";
    const iovec iov[] = {{first, sizeof(first)}, {second, sizeof(second) - 1},
                         {third, sizeof(third) - 1}};
    ASSERT_EQ(4, resp.readv(iov, 3));
    EXPECT_EQ("ab", std::string_view(first, sizeof(first)));
    EXPECT_STREQ("cdx", second);
    EXPECT_STREQ("xxx", third);
    EXPECT_EQ(0, resp.readv(iov, 3));
}

TEST(http_client, fixed_length_body_readv_does_not_drain_after_error) {
    ResponseReadStream stream;
    stream.input = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n";
    ReadableResponse resp;
    ASSERT_EQ(0, resp.receive(&stream));

    stream.input = "abHTTP/1.1 204 No Content\r\n\r\n";
    stream.fail_recv = true;
    char first, second;
    const iovec iov[] = {{&first, 1}, {&second, 1}};
    ASSERT_EQ(-1, resp.readv(iov, 2));
    EXPECT_EQ(EIO, errno);
    EXPECT_EQ('a', first);
    errno = 0;
    EXPECT_EQ(-1, resp.read(&second, 1));
    EXPECT_EQ(EIO, errno);
    EXPECT_EQ(-1, resp.skip_remain());
    EXPECT_EQ("bHTTP/1.1 204 No Content\r\n\r\n", stream.input);
}

TEST(http_client, response_readv_stops_on_error_in_second_iovec) {
    struct TimeoutStream : ResponseReadStream {
        using ResponseReadStream::recv;
        size_t before_timeout = SIZE_MAX;

        ssize_t read(void* buf, size_t count) override {
            auto n = ResponseReadStream::read(buf, std::min(count, before_timeout));
            if (count > before_timeout) {
                before_timeout = SIZE_MAX;
                errno = ETIMEDOUT;
                return -1;
            }
            before_timeout -= n;
            return n;
        }

        ssize_t recv(const iovec* iov, int, int) override {
            return read(iov->iov_base, iov->iov_len);
        }

        // Some streams report only completed iovecs when a later read fails.
        ssize_t readv(const iovec* iov, int iovcnt) override {
            ssize_t received = 0;
            for (int i = 0; i < iovcnt; ++i) {
                auto n = read(iov[i].iov_base, iov[i].iov_len);
                if (n <= 0) return received ? received : n;
                received += n;
            }
            return received;
        }
    };

    for (size_t before_timeout : {2, 3}) {
        SCOPED_TRACE(before_timeout);
        TimeoutStream stream;
        stream.input = "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\n";
        ReadableResponse resp;
        ASSERT_EQ(0, resp.receive(&stream));
        stream.input = "abcdef";
        stream.before_timeout = before_timeout;
        char buf[4];
        const iovec iov[] = {{buf, 2}, {buf + 2, 2}};
        EXPECT_EQ(-1, resp.readv(iov, 2));
        EXPECT_EQ(ETIMEDOUT, errno);
        EXPECT_EQ(std::string_view("abcdef").substr(before_timeout), stream.input);
    }
}

TEST(http_client, chunked_body_readv_decodes_chunk_boundaries) {
    ResponseReadStream stream;
    stream.input = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n7\r\nab";
    ReadableResponse resp;
    ASSERT_EQ(0, resp.receive(&stream));

    stream.input = "cdefg\r\n6\r\nhijklm\r\n0\r\n\r\n";
    stream.scalar_recv_limit = 5;
    stream.check_chunk_bounds = true;
    char first[3], second[3], third[3], fourth[3], last[] = "xxxx";
    const iovec iov[] = {{first, sizeof(first)}, {second, sizeof(second)},
                         {third, sizeof(third)}, {fourth, sizeof(fourth)},
                         {last, sizeof(last) - 1}};
    ASSERT_EQ(13, resp.readv(iov, 5));
    EXPECT_EQ("abc", std::string_view(first, sizeof(first)));
    EXPECT_EQ("def", std::string_view(second, sizeof(second)));
    EXPECT_EQ("ghi", std::string_view(third, sizeof(third)));
    EXPECT_EQ("jkl", std::string_view(fourth, sizeof(fourth)));
    EXPECT_STREQ("mxxx", last);
    EXPECT_EQ(0, resp.readv(iov, 5));
    EXPECT_TRUE(stream.input.empty());
    EXPECT_GT(stream.max_iov_count, 1);
}

TEST(http_client, response_allocation_failure_closes_connection) {
    std::unique_ptr<ISocketServer> tcp(new_tcp_socket_server());
    ASSERT_EQ(0, tcp->bind_v4localhost());
    ASSERT_EQ(0, tcp->listen());
    std::unique_ptr<HTTPServer> server(new_http_server());
    server->add_handler(new SimpleHandler, true, "/simple");
    auto handler = server->get_connection_handler();
    int connections = 0;
    auto counted = [&](ISocketStream* stream) {
        ++connections;
        return handler(stream);
    };
    tcp->set_handler(counted);
    ASSERT_EQ(0, tcp->start_loop());
    std::unique_ptr<Client> client(new_http_client());
    client->timeout(5'000'000);
    auto target = std::string("http://127.0.0.1:") +
        std::to_string(tcp->getsockname().port) + "/simple";
    Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
    ASSERT_EQ(0, op.req.headers.content_length(0));
    op.retry = 0;
    response_allocation_failures = 0;
    fail_response_allocation = true;
    DEFER(fail_response_allocation = false);
    errno = 0;
    EXPECT_EQ(-1, op.call());
    EXPECT_EQ(ENOMEM, errno);
    EXPECT_EQ(1, response_allocation_failures);
    fail_response_allocation = false;
    ASSERT_EQ(0, op.call());
    EXPECT_EQ(200, op.resp.status_code());
    EXPECT_EQ(2, connections); // the abandoned response cannot poison pool reuse
}

TEST(http_client, connection_idle_expiration_expires_pooled_connection) {
    std::unique_ptr<ISocketServer> tcp(new_tcp_socket_server());
    ASSERT_EQ(0, tcp->bind_v4localhost());
    ASSERT_EQ(0, tcp->listen());
    std::unique_ptr<HTTPServer> server(new_http_server());
    server->add_handler(new SimpleHandler, true, "/simple");
    auto handler = server->get_connection_handler();
    int connections = 0;
    auto counted = [&](ISocketStream* stream) {
        ++connections;
        return handler(stream);
    };
    tcp->set_handler(counted);
    ASSERT_EQ(0, tcp->start_loop());

    std::unique_ptr<Client> client(new_http_client());
    client->timeout(5'000'000);
    client->set_connection_idle_expiration(300'000);
    EXPECT_EQ(300'000, client->connection_idle_expiration());
    auto target = std::string("http://127.0.0.1:") +
        std::to_string(tcp->getsockname().port) + "/simple";
    auto request = [&] {
        Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
        ASSERT_EQ(0, op.req.headers.content_length(0));
        op.retry = 0;
        ASSERT_EQ(0, op.call());
        EXPECT_EQ(200, op.resp.status_code());
        char buf[64];
        while (op.resp.read(buf, sizeof(buf)) > 0) {}  // drain for pool reuse
    };

    request();
    EXPECT_EQ(1, connections);
    request();
    EXPECT_EQ(1, connections); // reused while idle within the timeout
    photon::thread_usleep(4 * 300'000);
    request();
    EXPECT_EQ(2, connections); // the expired connection is not reused
}

TEST(http_client, zero_connection_idle_expiration_never_expires) {
    std::unique_ptr<ISocketServer> tcp(new_tcp_socket_server());
    ASSERT_EQ(0, tcp->bind_v4localhost());
    ASSERT_EQ(0, tcp->listen());
    std::unique_ptr<HTTPServer> server(new_http_server());
    server->add_handler(new SimpleHandler, true, "/simple");
    auto handler = server->get_connection_handler();
    int connections = 0;
    auto counted = [&](ISocketStream* stream) {
        ++connections;
        return handler(stream);
    };
    tcp->set_handler(counted);
    ASSERT_EQ(0, tcp->start_loop());

    std::unique_ptr<Client> client(new_http_client());
    client->timeout(5'000'000);
    client->set_connection_idle_expiration(0);  // rejected as -1ULL, see client.h
    auto target = std::string("http://127.0.0.1:") +
        std::to_string(tcp->getsockname().port) + "/simple";
    auto request = [&] {
        Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
        ASSERT_EQ(0, op.req.headers.content_length(0));
        op.retry = 0;
        ASSERT_EQ(0, op.call());
        EXPECT_EQ(200, op.resp.status_code());
        char buf[64];
        while (op.resp.read(buf, sizeof(buf)) > 0) {}  // drain for pool reuse
    };

    request();
    EXPECT_EQ(1, connections);
    photon::thread_usleep(500'000);
    EXPECT_EQ(1, connections); // still reusable: 0 must not expire anything
    request();
    EXPECT_EQ(1, connections);
}

// A local listener whose accept queue is kept full: the kernel drops new
// SYNs, so connecting stalls until timeout instead of being refused.
struct StalledListener {
    int fd = -1;
    uint16_t port = 0;
    bool stalled = false;
    std::vector<std::unique_ptr<ISocketStream>> fillers;
    StalledListener() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(fd, (sockaddr*)&addr, sizeof(addr)) < 0) return;
        socklen_t len = sizeof(addr);
        if (::getsockname(fd, (sockaddr*)&addr, &len) < 0) return;
        port = ntohs(addr.sin_port);
        if (::listen(fd, 1) < 0) return;
        std::unique_ptr<ISocketClient> cli(new_tcp_socket_client());
        cli->timeout(300'000);
        for (int i = 0; i < 8 && !stalled; i++) {
            auto s = cli->connect(EndPoint(IPAddr("127.0.0.1"), port));
            if (s) fillers.emplace_back(s);
            else stalled = (errno == ETIMEDOUT);
        }
    }
    ~StalledListener() {
        if (fd >= 0) ::close(fd);
    }
};

TEST(http_client, dial_timeout_caps_connection_attempt) {
    StalledListener l;
    if (!l.stalled) {
        // Notice-and-return rather than GTEST_SKIP: the gtest some CI hosts
        // find (1.8) does not have it.
        fprintf(stderr, "  [ SKIPPED ] cannot stall connects (kernel may RST on accept-queue overflow)\n");
        return;
    }
    std::unique_ptr<Client> client(new_http_client());
    client->timeout(5'000'000);
    client->dial_timeout(300'000);
    EXPECT_EQ(300'000, client->dial_timeout());
    auto target = std::string("http://127.0.0.1:") + std::to_string(l.port) + "/";
    Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
    ASSERT_EQ(0, op.req.headers.content_length(0));
    op.retry = 0;
    errno = 0;
    auto start = photon::now;
    EXPECT_EQ(-1, op.call());
    auto elapsed = photon::now - start;
    EXPECT_EQ(ETIMEDOUT, errno);
    EXPECT_GE(elapsed, 300'000);
    EXPECT_LT(elapsed, 2'000'000); // died on the dial cap, not the overall timeout
}

TEST(http_client, dial_timeout_bounded_by_overall_timeout) {
    StalledListener l;
    if (!l.stalled) {
        // Notice-and-return rather than GTEST_SKIP: the gtest some CI hosts
        // find (1.8) does not have it.
        fprintf(stderr, "  [ SKIPPED ] cannot stall connects (kernel may RST on accept-queue overflow)\n");
        return;
    }
    std::unique_ptr<Client> client(new_http_client());
    client->timeout(300'000);
    client->dial_timeout(5'000'000);
    auto target = std::string("http://127.0.0.1:") + std::to_string(l.port) + "/";
    Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
    ASSERT_EQ(0, op.req.headers.content_length(0));
    op.retry = 0;
    errno = 0;
    auto start = photon::now;
    EXPECT_EQ(-1, op.call());
    auto elapsed = photon::now - start;
    EXPECT_EQ(ETIMEDOUT, errno);
    EXPECT_GE(elapsed, 300'000);
    EXPECT_LT(elapsed, 2'000'000); // the smaller overall timeout won
}

TEST(http_client, zero_dial_timeout_adds_no_cap) {
    StalledListener l;
    if (!l.stalled) {
        // Notice-and-return rather than GTEST_SKIP: the gtest some CI hosts
        // find (1.8) does not have it.
        fprintf(stderr, "  [ SKIPPED ] cannot stall connects (kernel may RST on accept-queue overflow)\n");
        return;
    }
    std::unique_ptr<Client> client(new_http_client());
    client->timeout(300'000);
    client->dial_timeout(0); // normalized to -1ULL when set, see client.h
    EXPECT_EQ(-1ULL, client->dial_timeout());
    auto target = std::string("http://127.0.0.1:") + std::to_string(l.port) + "/";
    Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
    ASSERT_EQ(0, op.req.headers.content_length(0));
    op.retry = 0;
    auto start = photon::now;
    EXPECT_EQ(-1, op.call());
    auto elapsed = photon::now - start;
    EXPECT_GE(elapsed, 300'000); // without the clamp the dial would fail instantly
    EXPECT_LT(elapsed, 2'000'000);
}

class SlowHandler : public http::HTTPHandler {
public:
    int handle_request(http::Request&, http::Response& resp, std::string_view) {
        photon::thread_usleep(500'000);
        resp.set_result(200);
        resp.headers.content_length(0);
        return 0;
    }
};

TEST(http_client, dial_timeout_does_not_cap_response_transfer) {
    std::unique_ptr<ISocketServer> tcp(new_tcp_socket_server());
    ASSERT_EQ(0, tcp->bind_v4localhost());
    ASSERT_EQ(0, tcp->listen());
    std::unique_ptr<HTTPServer> server(new_http_server());
    server->add_handler(new SlowHandler, true, "/slow");
    tcp->set_handler(server->get_connection_handler());
    ASSERT_EQ(0, tcp->start_loop());
    std::unique_ptr<Client> client(new_http_client());
    client->timeout(5'000'000);
    client->dial_timeout(200'000);
    auto target = std::string("http://127.0.0.1:") +
        std::to_string(tcp->getsockname().port) + "/slow";
    Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
    ASSERT_EQ(0, op.req.headers.content_length(0));
    op.retry = 0;
    auto start = photon::now;
    ASSERT_EQ(0, op.call());
    EXPECT_EQ(200, op.resp.status_code());
    EXPECT_GE(photon::now - start, 500'000); // response waited past the dial cap
}

TEST(http_client, dial_timeout_does_not_cap_tls_handshake) {
    // A server that accepts but never answers the handshake: the client TLS
    // handshake runs on first I/O and must obey the overall timeout.
    std::unique_ptr<ISocketServer> tcp(new_tcp_socket_server());
    ASSERT_EQ(0, tcp->bind_v4localhost());
    ASSERT_EQ(0, tcp->listen());
    auto hold = [](ISocketStream*) {
        photon::thread_usleep(1'200'000);
        return 0;
    };
    tcp->set_handler(hold);
    ASSERT_EQ(0, tcp->start_loop());
    std::unique_ptr<Client> client(new_http_client());
    client->timeout(800'000);
    client->dial_timeout(200'000);
    auto target = std::string("https://127.0.0.1:") +
        std::to_string(tcp->getsockname().port) + "/";
    Client::OperationOnStack<1024> op(client.get(), Verb::GET, target);
    ASSERT_EQ(0, op.req.headers.content_length(0));
    op.retry = 0;
    errno = 0;
    auto start = photon::now;
    EXPECT_EQ(-1, op.call());
    auto elapsed = photon::now - start;
    EXPECT_EQ(ETIMEDOUT, errno);
    EXPECT_GE(elapsed, 800'000); // the handshake waited on the overall timeout
    EXPECT_LT(elapsed, 2'500'000);
    photon::thread_usleep(500'000); // let the holding handler finish before teardown
}

TEST(http_client, get) {
    system("mkdir -p /tmp/ease_ut/http_test/");
    system("echo \"this is a http_client request body text for socket stream\" > /tmp/ease_ut/http_test/ease-httpclient-gettestfile");
    auto tcpserver = new_tcp_socket_server();
    tcpserver->setsockopt<int>(IPPROTO_TCP, TCP_NODELAY, 1);
    tcpserver->bind_v4any();
    tcpserver->listen();
    DEFER(delete tcpserver);
    auto server = new_http_server();
    DEFER(delete server);
    auto fs = photon::fs::new_localfs_adaptor("/tmp/ease_ut/http_test/");
    DEFER(delete fs);
    auto fs_handler = new_fs_handler(fs);
    DEFER(delete fs_handler);
    server->add_handler(fs_handler);
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();
    auto target = to_url(tcpserver, "/ease-httpclient-gettestfile");
    auto client = new_http_client();
    DEFER(delete client);
    auto op2 = client->new_operation(Verb::GET, target);
    DEFER(client->destroy_operation(op2));
    op2->req.headers.content_length(0);
    int ret = client->call(op2);
    GTEST_ASSERT_EQ(0, ret);

    char resp_body_buf[1024];
    EXPECT_EQ(sizeof(socket_buf), op2->resp.resource_size());
    ret = op2->resp.read(resp_body_buf, sizeof(socket_buf));
    EXPECT_EQ(sizeof(socket_buf), ret);
    resp_body_buf[sizeof(socket_buf) - 1] = '\0';
    LOG_DEBUG(resp_body_buf);
    EXPECT_EQ(0, strcmp(resp_body_buf, socket_buf));

    auto op3 = client->new_operation(Verb::GET, target);
    DEFER(client->destroy_operation(op3));
    op3->req.headers.content_length(0);
    op3->req.headers.range(10, 19);
    client->call(op3);
    char resp_body_buf_range[1024];
    ret = op3->resp.read(resp_body_buf_range, op3->resp.headers.content_length());
    resp_body_buf_range[10] = '\0';
    EXPECT_EQ(0, strcmp("http_clien", resp_body_buf_range));
    LOG_DEBUG(resp_body_buf_range);

    auto op4 = client->new_operation(Verb::GET, target);
    DEFER(client->destroy_operation(op4));
    op4->req.headers.content_length(0);
    op4->call();
    EXPECT_EQ(sizeof(socket_buf), op4->resp.resource_size());
    ret =  op4->resp.read(resp_body_buf, 10);
    EXPECT_EQ(10, ret);
    resp_body_buf[10] = '\0';
    EXPECT_EQ(0, strcmp("this is a ", resp_body_buf));
    LOG_DEBUG(resp_body_buf);
    ret =  op4->resp.read(resp_body_buf, 10);
    EXPECT_EQ(10, ret);
    resp_body_buf[10] = '\0';
    LOG_DEBUG(resp_body_buf);
    EXPECT_EQ(0, strcmp("http_clien", resp_body_buf));

    static const char target_tb[] = "http://www.taobao.com?x";
    auto op5 = client->new_operation(Verb::GET, target_tb);
    DEFER(client->destroy_operation(op5));
    op5->req.headers.content_length(0);
    op5->call();
    EXPECT_EQ(op5->resp.status_code(), 200);
}

int body_check_handler(void*, Request &req, Response &resp, std::string_view) {
    auto fs = photon::fs::new_localfs_adaptor("/tmp/ease_ut/http_test/");
    DEFER(delete fs);

    char buf[4096];
    auto len_body = req.read(buf, 4096);
    char buf_file[4096];
    auto file = fs->open("ease-httpclient-posttestfile", O_RDONLY);
    DEFER(delete file);
    auto len_file = file->read(buf_file, 4096);
    EXPECT_EQ(len_body, len_file);
    EXPECT_EQ(0, strncmp(buf, buf_file, len_body));

    resp.set_result(200);
    std::string str = "success";
    resp.headers.content_length(7);

    resp.write((void*)str.data(), str.size());
    return 0;
}

TEST(http_client, post) {
    system("mkdir -p /tmp/ease_ut/http_test/");
    system("echo \"this is a http_client request body text for socket stream\" > /tmp/ease_ut/http_test/ease-httpclient-posttestfile");
    auto tcpserver = new_tcp_socket_server();
    tcpserver->timeout(1000ULL*1000);
    tcpserver->bind_v4localhost(0);
    tcpserver->listen();
    DEFER(delete tcpserver);
    auto server = new_http_server();
    DEFER(delete server);
    server->add_handler({nullptr, &body_check_handler});
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();


    auto fs = photon::fs::new_localfs_adaptor("/tmp/ease_ut/http_test/");
    DEFER(delete fs);
    auto target = to_url(tcpserver, "/ease-httpclient-posttestfile");
    auto client = new_http_client();
    DEFER(delete client);

    auto file = fs->open("ease-httpclient-posttestfile", O_RDONLY);
    DEFER(delete file);

    // body stream test
    auto op1 = client->new_operation(Verb::POST, target);
    DEFER(client->destroy_operation(op1));
    struct stat st;
    EXPECT_EQ(0, file->fstat(&st));
    op1->req.headers.content_length(st.st_size);
    op1->body_stream = file;
    client->call(op1);
    EXPECT_EQ(200, op1->resp.status_code());
    char buf[4096];
    auto ret = op1->resp.read(buf, 4096);
    EXPECT_EQ(ret, 7);
    EXPECT_EQ(0, strncmp(buf, "success", ret));

    // body writer test
    auto op2 = client->new_operation(Verb::POST, target);
    DEFER(client->destroy_operation(op2));
    op2->req.headers.content_length(st.st_size);
    auto writer = [&](Request *req)-> ssize_t {
        file->lseek(0, SEEK_SET);
        return req->write_stream(file, st.st_size);
    };
    op2->body_writer = writer;
    client->call(op2);
    EXPECT_EQ(200, op2->resp.status_code());
    ret = op2->resp.read(buf, 4096);
    EXPECT_EQ(ret, 7);
    EXPECT_EQ(0, strncmp(buf, "success", ret));

    // body buffer test
    auto op3 = client->new_operation(Verb::POST, target);
    DEFER(client->destroy_operation(op3));
    void *body_buf = malloc(st.st_size);
    EXPECT_EQ(st.st_size, file->pread(body_buf, st.st_size, 0));
    op3->set_body(body_buf, st.st_size);
    client->call(op3);
    EXPECT_EQ(200, op3->resp.status_code());
    ret = op3->resp.read(buf, 4096);
    EXPECT_EQ(ret, 7);
    EXPECT_EQ(0, strncmp(buf, "success", ret));
}



#define RETURN_IF_FAILED(func)                             \
    if (0 != (func)) {                                     \
        status = Status::failure;                          \
        LOG_ERROR_RETURN(0, , "Failed to perform " #func); \
    }
constexpr char http_response_data[] = "HTTP/1.1 200 4TEST\r\n"
                                      "Transfer-Encoding: chunked\r\n"
                                    //   "Content-Length: 5\r\n"
                                      "\r\n"
                                      "C\r\n"
                                      "first chunk \r\n"
                                      "D\r\n"
                                      "second chunk \r\n"
                                      "0\r\n"
                                      "\r\n";
int chunked_handler(void*, ISocketStream* sock) {
    EXPECT_NE(nullptr, sock);
    LOG_DEBUG("Accepted");
    char recv[4096];
    sock->recv(recv, 4096);
    LOG_DEBUG("RECV `", recv);
    sock->write(http_response_data, sizeof(http_response_data) - 1);
    LOG_DEBUG("SEND `", http_response_data);
    return 0;
}
constexpr char header_data[] = "HTTP/1.1 200 ok\r\n"
                               "Transfer-Encoding: chunked\r\n"
                               "\r\n";
int chunked_handler_complict(void*, ISocketStream* sock) {
    EXPECT_NE(nullptr, sock);
    LOG_DEBUG("Accepted");
    char recv[4096];
    sock->recv(recv, 4096);
    LOG_DEBUG("RECV `", recv);
    auto ret = sock->write(header_data, sizeof(header_data) - 1);
    EXPECT_EQ(sizeof(header_data) - 1, ret);
    //-----------------------
    ret = sock->write("2710\r\n", 6);
    char space_buf[10000];
    memset(space_buf, 'a', sizeof(space_buf));
    ret = sock->write(space_buf, 10000);
    EXPECT_EQ(ret, 10000);
    sock->write("\r\n", 2);
    sock->write("FFA\r\n", 5);
    ret = sock->write(space_buf, 4090);
    EXPECT_EQ(ret, 4090);
    sock->write("\r\n", 2);
    sock->write("FF6\r\n", 5);
    ret = sock->write(space_buf, 4086);
    EXPECT_EQ(ret, 4086);
    sock->write("\r\n", 2);
    sock->write("400\r\n", 5);
    ret = sock->write(space_buf, 1024);
    EXPECT_EQ(ret, 1024);
    sock->write("\r\n", 2);
    sock->write("0\r\n\r\n", 5);
    return 0;
}

std::string std_data;
const size_t std_data_size = 64 * 1024;
/*
static int digtal_num(int n) {
    int ret = 0;
    do {
        ++ret;
        n /= 10;
    } while (n);
    return ret;
}
*/
void chunked_send(int offset, int size, ISocketStream* sock) {
    char s[10];
    auto len = snprintf(s, sizeof(s), "%x\r\n", size);
    sock->write(s, len);
    auto ret = sock->write(std_data.data() + offset, size);
    EXPECT_EQ(ret, size);
    sock->write("\r\n", 2);
}
std::vector<int> rec;
int chunked_handler_pt(void*, ISocketStream* sock) {
    EXPECT_NE(nullptr, sock);
    char recv[4096];
    auto len = sock->recv(recv, 4096);
    if (len < 0)
        LOG_ERRNO_RETURN(0, -1, "failed to read from socket ");
    LOG_DEBUG("Accepted");
    EXPECT_GT(len, 0);
    auto ret = sock->write(header_data, sizeof(header_data) - 1);
    EXPECT_EQ(sizeof(header_data) - 1, ret);
    size_t offset = 0;
    rec.clear();
    while (offset < std_data_size) {
        auto remain = std_data_size - offset;
        if (remain <= 1024) {
            rec.push_back(remain);
            chunked_send(offset, remain, sock);
            break;
        }
        auto max_seg = std::min<uint64_t>(remain - 1024, 2 * 4 * 1024);
        auto seg = 1024 + rand() % max_seg;
        chunked_send(offset, seg, sock);
        rec.push_back(seg);
        offset += seg;
    }
    sock->write("0\r\n\r\n", 5);
    return 0;
}

TEST(http_client, chunked) {
    auto server = new_tcp_socket_server();
    DEFER({ delete server; });
    server->set_handler({nullptr, &chunked_handler});
    auto ret = server->bind_v4localhost();
    if (ret < 0) LOG_ERROR(VALUE(errno));
    ret |= server->listen(100);
    if (ret < 0) LOG_ERROR(VALUE(errno));
    EXPECT_EQ(0, ret);
    LOG_INFO("Bind at `, Ready to accept", server->getsockname());
    server->start_loop();
    photon::thread_sleep(1);
    auto client = new_http_client();
    DEFER(delete client);
    auto url = to_url(server, "/");
    auto op = client->new_operation(Verb::GET, url);
    DEFER(client->destroy_operation(op));
    std::string buf;

    op->call();
    EXPECT_EQ(200, op->status_code);
    buf.resize(30);
    ret = op->resp.read((void*)buf.data(), 30);
    EXPECT_EQ(25, ret);
    buf.resize(25);
    EXPECT_EQ(true, buf == "first chunk second chunk ");
    LOG_DEBUG(VALUE(buf));

    server->set_handler({nullptr, &chunked_handler_complict});
    auto opc = client->new_operation(Verb::GET, url);
    DEFER(client->destroy_operation(opc));
    opc->call();
    EXPECT_EQ(200, opc->status_code);
    buf.resize(20000);
    ret = opc->resp.read((void*)buf.data(), 20000);
    EXPECT_EQ(10000 + 4090 + 4086 + 1024, ret);
    size_t i, cnt;
    for (i = cnt = 0; i < 10000 + 4090 + 4086 + 1024; i++)
        cnt += (buf[i] == 'a');
    EXPECT_EQ(i, cnt);

    std_data.resize(std_data_size);
    int num = 0;
    for (auto &c : std_data) {
        c = '0' + ((++num) % 10);
    }
    srand(time(0));
    server->set_handler({nullptr, &chunked_handler_pt});
    for (auto tmp = 0; tmp < 20; tmp++) {
        auto op_test = client->new_operation(Verb::GET, url);
        DEFER(client->destroy_operation(op_test));
        op_test->call();
        EXPECT_EQ(200, op_test->status_code);
        buf.resize(std_data_size);
        memset((void*)buf.data(), '0', std_data_size);
        ret = op_test->resp.read((void*)buf.data(), std_data_size);
        EXPECT_EQ(std_data_size, ret);
        EXPECT_EQ(true, buf == std_data);
        if (std_data_size != ret || buf != std_data) {
            std::cout << std::endl;
            std::cout << "n=" << rec.size() << std::endl;
            for (auto &a : rec) {
                std::cout << a << ",";
                std::cout << std::endl;
            }
            std::cout << std::endl;
            std::cout << "buffer = \n" << buf << std::endl;
            break;
        }
        op_test->resp.close();
        LOG_INFO("random chunked test ` passed", tmp);
    }
}

int chunked_handler_te(void* te, ISocketStream* sock) {
    char recv[4096];
    auto len = sock->recv(recv, sizeof(recv));
    EXPECT_GT(len, 0);
    auto resp = estring().appends("HTTP/1.1 200 ok\r\nTransfer-Encoding: ", (const char*)te,
                                 "\r\nConnection: keep-alive\r\n\r\n5\r\nhello\r\n0\r\n\r\n");
    auto ret = sock->write(resp.data(), resp.size());
    EXPECT_EQ(resp.size(), ret);
    return 0;
}

TEST(http_client, chunked_transfer_coding) {
    for (auto te : {"chunked", "Chunked", "CHUNKED", "chunked \t", "\tChunked \t",
                    ", chunked,, \t", "chunked\r\nTransfer-Encoding: \t,"}) {
        auto server = new_tcp_socket_server();
        DEFER(delete server);
        server->set_handler({(void*)te, &chunked_handler_te});
        ASSERT_EQ(0, server->bind_v4localhost());
        ASSERT_EQ(0, server->listen(100));
        server->start_loop();
        auto client = new_http_client();
        DEFER(delete client);
        auto op = client->new_operation(Verb::GET, to_url(server, "/"));
        DEFER(client->destroy_operation(op));
        ASSERT_EQ(0, op->call());
        EXPECT_EQ(200, op->status_code);
        EXPECT_TRUE(op->resp.headers.chunked()) << "[" << te << "]";
        char buf[16] = {};
        EXPECT_EQ(5, op->resp.read(buf, sizeof(buf))) << "[" << te << "]";
        EXPECT_STREQ("hello", buf) << "[" << te << "]";
    }
}

int wa_test[] = {5265,
6392,
4623,
7688,
7533,
4084,
8560,
7043,
7374,
4487,
2195,
292};

int chunked_handler_debug(void*, ISocketStream* sock) {
    EXPECT_NE(nullptr, sock);
    LOG_DEBUG("Accepted");
    char recv[4096];
    auto len = sock->recv(recv, 4096);
    EXPECT_GT(len, 0);
    auto ret = sock->write(header_data, sizeof(header_data) - 1);
    EXPECT_EQ(sizeof(header_data) - 1, ret);
    auto offset = 0;
    for (auto &a : wa_test) {
        chunked_send(offset, a, sock);
        offset += a;
    }
    sock->write("0\r\n\r\n", 5);
    return 0;
}

TEST(http_client, debug) {
    auto server = new_tcp_socket_server();
    DEFER({ delete server; });
    server->set_handler({nullptr, &chunked_handler_debug});
    auto ret = server->bind_v4localhost();
    // auto ret = server->bind(ep.port, ep.addr);
    if (ret < 0) LOG_ERROR(ERRNO());
    ret |= server->listen(100);
    if (ret < 0) LOG_ERROR(ERRNO());
    EXPECT_EQ(0, ret);
    LOG_INFO("Ready to accept");
    server->start_loop();
    photon::thread_sleep(1);

    std_data.resize(std_data_size);
    int num = 0;
    for (auto &c : std_data) {
        c = '0' + ((++num) % 10);
    }

    auto client = new_http_client();
    DEFER(delete client);
    auto op_test = client->new_operation(Verb::GET, to_url(server, "/"));
    DEFER(client->destroy_operation(op_test));
    op_test->call();
    EXPECT_EQ(200, op_test->status_code);
    std::string buf;
    buf.resize(std_data_size);
    memset((void*)buf.data(), '0', std_data_size);
    ret = op_test->resp.read((void*)buf.data(), std_data_size);
    EXPECT_EQ(std_data_size, ret);
    EXPECT_TRUE(buf == std_data);
    for (auto i: xrange(buf.size())) {
        if (buf[i] != std_data[i]) {
            LOG_ERROR("first occurrence of difference at: ", i);
            break;
        }
    }
}
int sleep_handler(void*, ISocketStream* sock) {
    photon::thread_sleep(3);
    return 0;
}
int dummy_body_writer(void* self, IStream* stream) { return 0; }

TEST(http_client, server_no_resp) {
    auto server = new_tcp_socket_server();
    DEFER(delete server);
    server->set_handler({nullptr, &sleep_handler});
    server->bind_v4localhost();
    server->listen();
    server->start_loop();

    auto client = new_http_client();
    DEFER(delete client);
    auto op = client->new_operation(Verb::GET, to_url(server, "/wtf"));
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    client->call(op);
    EXPECT_EQ(-1, op->status_code);
}

TEST(http_client, partial_body) {
    system("mkdir -p /tmp/photon-http-client-test/");
    system("echo \"this is a http_client request body text for socket stream\" > /tmp/photon-http-client-test/file");
    DEFER(system("rm -rf /tmp/photon-http-client-test/"));

    auto tcpserver = new_tcp_socket_server();
    DEFER(delete tcpserver);
    tcpserver->bind_v4localhost();
    tcpserver->listen();
    auto server = new_http_server();
    DEFER(delete server);
    auto fs = photon::fs::new_localfs_adaptor("/tmp/photon-http-client-test/");
    DEFER(delete fs);
    auto fs_handler = new_fs_handler(fs);
    DEFER(delete fs_handler);
    server->add_handler(fs_handler);
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();

    auto target_get = to_url(tcpserver, "/file");
    auto client = new_http_client();
    DEFER(delete client);
    auto op = client->new_operation(Verb::GET, target_get);
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    client->call(op);
    EXPECT_EQ(sizeof(socket_buf), op->resp.resource_size());
    std::string buf;
    buf.resize(10);
    op->resp.read((void*)buf.data(), 10);
    LOG_DEBUG(VALUE(buf));
    EXPECT_EQ(true, buf == "this is a ");
    op->resp.read((void*)buf.data(), 10);
    LOG_DEBUG(VALUE(buf));
    EXPECT_EQ(true, buf == "http_clien");
}


TEST(http_client, vcpu) {
    system("mkdir -p /tmp/ease_ut/http_test/");
    system("echo \"this is a http_client request body text for socket stream\" > /tmp/ease_ut/http_test/ease-httpclient-gettestfile");
    auto tcpserver = new_tcp_socket_server();
    tcpserver->setsockopt<int>(IPPROTO_TCP, TCP_NODELAY, 1);
    tcpserver->bind_v4localhost();
    tcpserver->listen();
    DEFER(delete tcpserver);
    auto server = new_http_server();
    DEFER(delete server);
    auto fs = photon::fs::new_localfs_adaptor("/tmp/ease_ut/http_test/");
    DEFER(delete fs);
    auto fs_handler = new_fs_handler(fs);
    DEFER(delete fs_handler);
    server->add_handler(fs_handler);
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();
    auto target = to_url(tcpserver, "/ease-httpclient-gettestfile");
    auto client = new_http_client();
    DEFER(delete client);

    photon::semaphore sem(0);
    constexpr int vcpu_num = 16;
    std::thread th[vcpu_num];
    for (int i = 0; i < vcpu_num; i++) {
        th[i] = std::thread([&] {
            photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE);
            DEFER({
                photon::fini();
                sem.signal(1);
            });

            for (int round = 0; round < 10; round++) {
                auto op = client->new_operation(Verb::GET, target);
                DEFER(client->destroy_operation(op));
                op->req.headers.content_length(0);
                int ret = client->call(op);
                GTEST_ASSERT_EQ(0, ret);

                char resp_body_buf[1024];
                EXPECT_EQ(sizeof(socket_buf), op->resp.resource_size());
                ret = op->resp.read(resp_body_buf, sizeof(socket_buf));
                EXPECT_EQ(sizeof(socket_buf), ret);
                resp_body_buf[sizeof(socket_buf) - 1] = '\0';
                LOG_DEBUG(resp_body_buf);
                EXPECT_EQ(0, strcmp(resp_body_buf, socket_buf));
            }
        });
    }

    sem.wait(vcpu_num);
    for (int i = 0; i < vcpu_num; i++)
        th[i].join();
}

TEST(DISABLED_http_client, ipv6) {  // make sure runing in a ipv6-ready environment
    auto client = new_http_client();
    DEFER(delete client);
    // here is an ipv6-only website
    auto op = client->new_operation(Verb::GET, "http://test6.ustc.edu.cn");
    DEFER(client->destroy_operation(op));
    op->call();
    EXPECT_EQ(200, op->resp.status_code());
}

TEST(http_client, unix_socket) {
    const char* uds_path = "test-http-client.sock";

    auto http_server = new_http_server();
    DEFER(delete http_server);
    http_server->add_handler(new SimpleHandler, true, "/simple-api");

    auto socket_server = new_uds_server(true);
    DEFER(delete socket_server);

    socket_server->set_handler(http_server->get_connection_handler());
    ASSERT_EQ(0, socket_server->bind(uds_path));
    ASSERT_EQ(0, socket_server->listen());
    ASSERT_EQ(0, socket_server->start_loop(false));

    auto client = new_http_client();
    DEFER(delete client);

    Client::OperationOnStack<> op(client, Verb::GET, "http://localhost/simple-api");
    int ret = op.call(uds_path);
    ASSERT_EQ(0, ret);
    ASSERT_EQ(200, op.resp.status_code());

    char buf[UINT16_MAX];
    ssize_t n = op.resp.read(buf, op.resp.body_size());
    ASSERT_EQ(n, (ssize_t) op.resp.body_size());
    LOG_INFO(buf);

    // The same logical route reuses the pooled UDS connection.
    Client::OperationOnStack<> repeated(
        client, Verb::GET, "http://localhost/simple-api");
    ASSERT_EQ(0, repeated.call(uds_path));
    ASSERT_EQ(200, repeated.resp.status_code());
    ASSERT_EQ((ssize_t)repeated.resp.body_size(),
              repeated.resp.read(buf, repeated.resp.body_size()));

    // A wrong hostname or HTTPS doesn't have effect on unix socket
    Client::OperationOnStack<> op2(client, Verb::GET, "https://www.wrong.hostname/simple-api");
    ret = op2.call(uds_path);
    ASSERT_EQ(0, ret);
    ASSERT_EQ(200, op2.resp.status_code());
}

TEST(http_client, abstract_unix_socket_path_length) {
#ifndef __linux__
    GTEST_SKIP() << "Abstract Unix-domain sockets are Linux-specific";
#else
    static const char uds_path[] = "\0photon-http-client-abstract";

    auto http_server = new_http_server();
    DEFER(delete http_server);
    http_server->add_handler(new SimpleHandler, true, "/simple-api");

    auto socket_server = new_uds_server();
    DEFER(delete socket_server);
    socket_server->set_handler(http_server->get_connection_handler());
    ASSERT_EQ(0, socket_server->bind(uds_path, sizeof(uds_path) - 1));
    ASSERT_EQ(0, socket_server->listen());
    ASSERT_EQ(0, socket_server->start_loop(false));

    auto client = new_http_client();
    DEFER(delete client);
    Client::OperationOnStack<> op(
        client, Verb::GET, "http://localhost/simple-api");
    ASSERT_EQ(0, op.call(std::string_view(uds_path, sizeof(uds_path) - 1)));
    ASSERT_EQ(200, op.resp.status_code());
#endif
}

int ua_check_handler(void*, Request &req, Response &resp, std::string_view) {
    auto ua = req.headers["User-Agent"];
    LOG_DEBUG(VALUE(ua));
    EXPECT_EQ(ua, "TEST_UA");
    resp.set_result(200);
    std::string str = "success";
    resp.headers.content_length(7);
    resp.write((void*)str.data(), str.size());
    return 0;
}

TEST(http_client, user_agent) {
    auto tcpserver = new_tcp_socket_server();
    DEFER(delete tcpserver);
    tcpserver->bind(18731);
    tcpserver->listen();
    auto server = new_http_server();
    DEFER(delete server);
    server->add_handler({nullptr, &ua_check_handler});
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();

    std::string target_get = "http://localhost:18731/file";
    auto client = new_http_client();
    client->set_user_agent("TEST_UA");
    DEFER(delete client);
    auto op = client->new_operation(Verb::GET, target_get);
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    client->call(op);
    EXPECT_EQ(op->status_code, 200);
    std::string buf;
    buf.resize(op->resp.headers.content_length());
    op->resp.read((void*)buf.data(), op->resp.headers.content_length());
    LOG_DEBUG(VALUE(buf));
    EXPECT_EQ(true, buf == "success");
}

TEST(url, url_escape_unescape) {
    EXPECT_EQ(
        url_escape("?a=x:b&b=cd&c= feg&d=2/1[+]@alibaba.com&e='!bad';"),
        "%3Fa%3Dx%3Ab%26b%3Dcd%26c%3D%20feg%26d%3D2%2F1%5B%2B%5D%40alibaba.com%26e%3D%27%21bad%27%3B"
    );
    auto x = url_unescape("%3Fa%3Dx%3Ab%26b%3Dcd%26c%3D%20feg%26d%3D2%2F1%5B%2B%5D%40alibaba.com%26e%3D%27%21bad%27%3B");
    EXPECT_EQ(
        url_unescape("%3Fa%3Dx%3Ab%26b%3Dcd%26c%3D%20feg%26d%3D2%2F1%5B%2B%5D%40alibaba.com%26e%3D%27%21bad%27%3B"),
        "?a=x:b&b=cd&c= feg&d=2/1[+]@alibaba.com&e='!bad';"
    );
}

TEST(url, path_fix) {
    static const char url0[] = "http://xxx.com/yyy?a=b&c=d";
    URL u0(url0);
    EXPECT_EQ(u0.target(), "/yyy?a=b&c=d");
    EXPECT_EQ(u0.path(), "/yyy");
    EXPECT_EQ(u0.query(), "a=b&c=d");

    static const char url1[] = "http://xxx.com";
    URL u1(url1);
    EXPECT_EQ(u1.target(), "/");
    EXPECT_EQ(u1.path(), "/");
    EXPECT_EQ(u1.query(), "");

    static const char url2[] = "http://xxx.com?a=b";
    URL u2(url2);
    EXPECT_EQ(u2.target(), "/?a=b");
    EXPECT_EQ(u2.path(), "/");
    EXPECT_EQ(u2.query(), "a=b");
}

TEST(url, no_scheme) {
    // Relative paths
    URL u0("/");
    EXPECT_EQ(u0.path(), "/");
    EXPECT_EQ(u0.target(), "/");

    URL u1("/echo");
    EXPECT_EQ(u1.path(), "/echo");
    EXPECT_EQ(u1.target(), "/echo");
    EXPECT_EQ(u1.host(), "");

    URL u2("/path?query=1");
    EXPECT_EQ(u2.path(), "/path");
    EXPECT_EQ(u2.target(), "/path?query=1");
    EXPECT_EQ(u2.query(), "query=1");
    EXPECT_EQ(u2.host(), "");

    // Bare hostnames (no scheme)
    URL u3("example.com");
    EXPECT_EQ(u3.host(), "example.com");
    EXPECT_EQ(u3.port(), 80);
    EXPECT_EQ(u3.path(), "/");

    URL u4("example.com:8080");
    EXPECT_EQ(u4.host(), "example.com");
    EXPECT_EQ(u4.port(), 8080);
    EXPECT_EQ(u4.path(), "/");

    URL u5("example.com/path");
    EXPECT_EQ(u5.host(), "example.com");
    EXPECT_EQ(u5.path(), "/path");
    EXPECT_EQ(u5.target(), "/path");

    URL u6("example.com:8080/path?q=1");
    EXPECT_EQ(u6.host(), "example.com");
    EXPECT_EQ(u6.port(), 8080);
    EXPECT_EQ(u6.path(), "/path");
    EXPECT_EQ(u6.query(), "q=1");
    EXPECT_EQ(u6.target(), "/path?q=1");
}

TEST(url, utils) {
    estring_view u1 = "http://www.taobao.com", u2 = "https://www.taobao.com";
    estring_view u3 = "HTTPS://www.taobao.com/", u4 = "www.taobao.com";
    ASSERT_EQ(1, what_protocol(u1));
    ASSERT_EQ(2, what_protocol(u2));
    ASSERT_EQ(2, what_protocol(u3));
    ASSERT_EQ(0, what_protocol(u4));
    URL url1("http://www.taobao.com:80"), url2("https://www.taobao.com:443");
    URL url3("http://www.taobao.com:8080"), url4("https://www.taobao.com:4443");
    ASSERT_EQ(false, need_optional_port(url1));
    ASSERT_EQ(false, need_optional_port(url2));
    ASSERT_EQ(true, need_optional_port(url3));
    ASSERT_EQ(true, need_optional_port(url4));
    estring_view ul1 = "http://www.taobao.com?a=1&b=2";
    estring_view ul2 = "http%3A%2F%2Fwww.taobao.com%3Fa%3D1%26b%3D2";
    ASSERT_EQ(0, url_escape(ul1).compare(ul2));
    ASSERT_EQ(0, url_unescape(ul2).compare(ul1));
}

TEST(url, user_passwd) {
    static const char url0[] = "http://root:password@123.123.1.1:3123/path";
    URL u0(url0);
    EXPECT_EQ(u0.user_passwd(), "root:password");
    EXPECT_EQ(u0.user(), "root");
    EXPECT_EQ(u0.passwd(), "password");
    EXPECT_EQ(u0.host(), "123.123.1.1");
    EXPECT_EQ(u0.port(), 3123);
    EXPECT_EQ(u0.path(), "/path");

    static const char url1[] = "http://user:pass@example.com";
    URL u1(url1);
    EXPECT_EQ(u1.user_passwd(), "user:pass");
    EXPECT_EQ(u1.user(), "user");
    EXPECT_EQ(u1.passwd(), "pass");
    EXPECT_EQ(u1.host(), "example.com");
    EXPECT_EQ(u1.port(), 80);

    static const char url2[] = "https://admin:s3cret@proxy.host:8080/";
    URL u2(url2);
    EXPECT_EQ(u2.user_passwd(), "admin:s3cret");
    EXPECT_EQ(u2.user(), "admin");
    EXPECT_EQ(u2.passwd(), "s3cret");
    EXPECT_EQ(u2.host(), "proxy.host");
    EXPECT_EQ(u2.port(), 8080);
    EXPECT_EQ(u2.secure(), true);

    // no user_passwd at all
    static const char url3[] = "http://example.com:8080/path";
    URL u3(url3);
    EXPECT_EQ(u3.user_passwd(), "");
    EXPECT_EQ(u3.user(), "");
    EXPECT_EQ(u3.passwd(), "");
    EXPECT_EQ(u3.host(), "example.com");
    EXPECT_EQ(u3.port(), 8080);

    // user only, no colon, no password
    static const char url5[] = "http://onlyuser@example.com:8080/path";
    URL u5(url5);
    EXPECT_EQ(u5.user_passwd(), "onlyuser");
    EXPECT_EQ(u5.user(), "onlyuser");
    EXPECT_EQ(u5.passwd(), "");
    EXPECT_EQ(u5.host(), "example.com");

    // user with colon but empty password: user:@host
    static const char url6[] = "http://user:@example.com:8080/path";
    URL u6(url6);
    EXPECT_EQ(u6.user_passwd(), "user:");
    EXPECT_EQ(u6.user(), "user");
    EXPECT_EQ(u6.passwd(), "");
    EXPECT_EQ(u6.host(), "example.com");
    EXPECT_EQ(u6.port(), 8080);

    // @ in query string should not be treated as delimiter
    static const char url4[] = "http://example.com/path?email=a@b.com";
    URL u4(url4);
    EXPECT_EQ(u4.user_passwd(), "");
    EXPECT_EQ(u4.host(), "example.com");
    EXPECT_EQ(u4.query(), "email=a@b.com");
}

TEST(http_client, set_proxy_with_auth) {
    auto client = new_http_client();
    DEFER(delete client);
    client->set_proxy("http://root:password@123.123.1.1:3123");
    EXPECT_TRUE(client->has_proxy());
    auto proxy = client->get_proxy();
    EXPECT_EQ(proxy->host(), "123.123.1.1");
    EXPECT_EQ(proxy->port(), 3123);

    // set_proxy without userinfo should clear auth
    client->set_proxy("http://10.0.0.1:8080");
    EXPECT_TRUE(client->has_proxy());
    EXPECT_EQ(client->get_proxy()->host(), "10.0.0.1");
    EXPECT_EQ(client->get_proxy()->port(), 8080);
}

// Verify that Operation::set_proxy/clear_proxy manage operation-level proxy state
TEST(http_client, operation_set_clear_proxy) {
    // Client without proxy
    auto client = new_http_client();
    DEFER(delete client);

    auto op = client->new_operation(Verb::GET, "http://example.com/path");
    DEFER(client->destroy_operation(op));

    EXPECT_TRUE(op->get_proxy()->empty());
    EXPECT_FALSE(op->enable_proxy);

    // Operation::set_proxy should enable proxy at operation level
    op->set_proxy("http://proxy1:8080");
    EXPECT_FALSE(op->get_proxy()->empty());
    EXPECT_EQ(op->get_proxy()->host(), "proxy1");
    EXPECT_EQ(op->get_proxy()->port(), 8080);
    EXPECT_TRUE(op->enable_proxy);

    // clear_proxy should clear operation-level proxy but keep enable_proxy
    op->clear_proxy();
    EXPECT_TRUE(op->get_proxy()->empty());
    EXPECT_TRUE(op->enable_proxy);
}

// Verify set_proxy/clear_proxy keep request line unchanged when enable_proxy is already true
TEST(http_client, operation_set_clear_proxy_no_rebuild) {
    auto client = new_http_client();
    DEFER(delete client);
    client->set_proxy("http://default-proxy:8080");

    auto op = client->new_operation(Verb::GET, "http://example.com/path");
    DEFER(client->destroy_operation(op));

    // Client-level proxy is set, so enable_proxy is already true
    EXPECT_TRUE(op->enable_proxy);
    auto target_before = std::string(op->req.target());

    // Set operation-level proxy; should not rebuild request line
    op->set_proxy("http://op-proxy:9090");
    EXPECT_EQ(op->req.target(), target_before);
    EXPECT_FALSE(op->get_proxy()->empty());
    EXPECT_EQ(op->get_proxy()->host(), "op-proxy");
    EXPECT_EQ(op->get_proxy()->port(), 9090);

    // Clear operation-level proxy; request line still unchanged
    op->clear_proxy();
    EXPECT_TRUE(op->get_proxy()->empty());
    EXPECT_EQ(op->req.target(), target_before);
    EXPECT_TRUE(op->enable_proxy);
}

// Verify set_proxy/clear_proxy rebuild request line between relative and absolute URI
TEST(http_client, operation_set_proxy_rebuilds_request_line) {
    auto client = new_http_client();
    DEFER(delete client);
    // No client-level proxy

    auto op = client->new_operation(Verb::GET, "http://example.com/path?query=1");
    DEFER(client->destroy_operation(op));

    // Before set_proxy: request line should be relative path
    EXPECT_FALSE(op->enable_proxy);
    EXPECT_EQ(op->req.target(), "/path?query=1");

    // After set_proxy: request line should be absolute URI
    op->set_proxy("http://myproxy:3128");
    EXPECT_TRUE(op->enable_proxy);
    EXPECT_EQ(op->req.target(), "http://example.com/path?query=1");

    // After clear_proxy: enable_proxy still true (request line unchanged),
    // but no proxy is configured
    op->clear_proxy();
    EXPECT_TRUE(op->enable_proxy);
    EXPECT_EQ(op->req.target(), "http://example.com/path?query=1");
    EXPECT_TRUE(op->get_proxy()->empty());
}

// E2E test: different operations use different proxies through the same client
namespace {
int op_proxy_director(void* src_, Request& src, Request& dst) {
    auto source_server = (ISocketServer*)src_;
    // src.target() may be absolute URI (via proxy) or relative path (direct)
    // Parse it to extract the path portion for forwarding
    URL src_url(src.target());
    auto url = to_url(source_server, src_url.path());
    dst.reset(src.verb(), url);
    for (auto kv = src.headers.begin(); kv != src.headers.end(); kv++) {
        if (kv.first() != "Host")
            dst.headers.insert(kv.first(), kv.second(), 1);
    }
    return 0;
}
int op_proxy_modifier(void* ctx, Response& src, Response& dst) {
    dst.set_result(src.status_code());
    for (auto kv : src.headers) {
        dst.headers.insert(kv.first, kv.second);
    }
    // Add X-Via header to identify which proxy handled the request
    if (ctx) {
        dst.headers.insert("X-Via", static_cast<const char*>(ctx));
    }
    return 0;
}
int op_proxy_echo_handler(void*, Request& req, Response& resp, std::string_view) {
    // Verify the request path was correctly forwarded
    EXPECT_EQ(req.target(), "/echo");
    // Echo: read the request body and send it back as-is
    auto body_len = req.headers.content_length();
    resp.set_result(200);
    resp.headers.content_length(body_len);
    char buf[4096];
    ssize_t n;
    while ((n = req.read(buf, sizeof(buf))) > 0) {
        resp.write(buf, n);
    }
    return 0;
}
} // anonymous namespace

TEST(http_client, operation_level_proxy_e2e) {
    //--------start source server ------------
    auto source_server = new_tcp_socket_server();
    source_server->timeout(1000ULL*1000);
    source_server->bind_v4localhost();
    source_server->listen();
    DEFER(delete source_server);
    auto source_http_server = new_http_server();
    DEFER(delete source_http_server);
    source_http_server->add_handler({nullptr, &op_proxy_echo_handler});
    source_server->set_handler(source_http_server->get_connection_handler());
    source_server->start_loop();

    photon::thread_sleep(1);

    //--------start proxy server A ------------
    auto proxy_client_a = new_http_client();
    DEFER(delete proxy_client_a);
    auto proxy_server_a_tcp = new_tcp_socket_server();
    proxy_server_a_tcp->timeout(1000ULL*1000);
    proxy_server_a_tcp->bind_v4localhost();
    proxy_server_a_tcp->listen();
    DEFER(delete proxy_server_a_tcp);
    auto proxy_server_a = new_http_server();
    DEFER(delete proxy_server_a);
    auto proxy_handler_a = new_proxy_handler(
        {source_server, &op_proxy_director},
        {(void*)"proxy-a", &op_proxy_modifier}, proxy_client_a);
    proxy_server_a->add_handler(proxy_handler_a);
    proxy_server_a_tcp->set_handler(proxy_server_a->get_connection_handler());
    proxy_server_a_tcp->start_loop();

    //--------start proxy server B ------------
    auto proxy_client_b = new_http_client();
    DEFER(delete proxy_client_b);
    auto proxy_server_b_tcp = new_tcp_socket_server();
    proxy_server_b_tcp->timeout(1000ULL*1000);
    proxy_server_b_tcp->bind_v4localhost();
    proxy_server_b_tcp->listen();
    DEFER(delete proxy_server_b_tcp);
    auto proxy_server_b = new_http_server();
    DEFER(delete proxy_server_b);
    auto proxy_handler_b = new_proxy_handler(
        {source_server, &op_proxy_director},
        {(void*)"proxy-b", &op_proxy_modifier}, proxy_client_b);
    proxy_server_b->add_handler(proxy_handler_b);
    proxy_server_b_tcp->set_handler(proxy_server_b->get_connection_handler());
    proxy_server_b_tcp->start_loop();

    //--------client with no default proxy --------
    auto client = new_http_client();
    DEFER(delete client);

    // Operation 1: use proxy A
    auto op1 = client->new_operation(Verb::POST, to_url(source_server, "/echo"));
    DEFER(client->destroy_operation(op1));
    op1->set_proxy(to_url(proxy_server_a_tcp, "/"));
    std::string body1 = "1234567890";
    op1->req.headers.content_length(body1.size());
    auto writer1 = [&](Request* req) -> ssize_t {
        return req->write(body1.data(), body1.size());
    };
    op1->body_writer = writer1;
    int ret1 = op1->call();
    EXPECT_EQ(0, ret1);
    // Verify request went through proxy A
    EXPECT_EQ(op1->resp.headers["X-Via"], "proxy-a");
    // Verify echo body matches request body
    char buf1[4096] = {};
    ret1 = op1->resp.read(buf1, sizeof(buf1));
    EXPECT_EQ(ret1, (ssize_t)body1.size());
    EXPECT_EQ(std::string_view(buf1, ret1), body1);

    // Operation 2: use proxy B
    auto op2 = client->new_operation(Verb::POST, to_url(source_server, "/echo"));
    DEFER(client->destroy_operation(op2));
    op2->set_proxy(to_url(proxy_server_b_tcp, "/"));
    std::string body2 = "abcdefghij";
    op2->req.headers.content_length(body2.size());
    auto writer2 = [&](Request* req) -> ssize_t {
        return req->write(body2.data(), body2.size());
    };
    op2->body_writer = writer2;
    int ret2 = op2->call();
    EXPECT_EQ(0, ret2);
    // Verify request went through proxy B
    EXPECT_EQ(op2->resp.headers["X-Via"], "proxy-b");
    // Verify echo body matches request body
    char buf2[4096] = {};
    ret2 = op2->resp.read(buf2, sizeof(buf2));
    EXPECT_EQ(ret2, (ssize_t)body2.size());
    EXPECT_EQ(std::string_view(buf2, ret2), body2);

    // Operation 3: direct connection (no proxy)
    auto op3 = client->new_operation(Verb::POST, to_url(source_server, "/echo"));
    DEFER(client->destroy_operation(op3));
    std::string body3 = "ABCDEFGHIJ";
    op3->req.headers.content_length(body3.size());
    auto writer3 = [&](Request* req) -> ssize_t {
        return req->write(body3.data(), body3.size());
    };
    op3->body_writer = writer3;
    int ret3 = op3->call();
    EXPECT_EQ(0, ret3);
    // Verify request went directly (no X-Via header)
    EXPECT_TRUE(op3->resp.headers["X-Via"].empty());
    EXPECT_EQ(200, op3->resp.status_code());
    // Verify echo body matches request body
    char buf3[4096] = {};
    ret3 = op3->resp.read(buf3, sizeof(buf3));
    EXPECT_EQ(ret3, (ssize_t)body3.size());
    EXPECT_EQ(std::string_view(buf3, ret3), body3);
}

// Only for manual test
// TEST(http_client, proxy) {
//     auto client = new_http_client();
//     DEFER(delete client);
//     client->set_proxy("http://localhost:8899/");
//     auto op = client->new_operation(Verb::delete_, "https://domain:1234/targetName");
//     DEFER(op->destroy());
//     LOG_DEBUG(VALUE(op->req.whole()));
//     op->req.redirect(Verb::GET, "baidu.com", true);
//     LOG_DEBUG(VALUE(op->req.whole()));
//     op->call();
//     EXPECT_EQ(200, op->status_code);
// }

// Helpers/tests for issue #1256 -- HTTP/1.0 close-delimited responses
static std::string g_close_delim_payload;
static int close_delimited_handler(void*, ISocketStream* sock) {
    EXPECT_NE(nullptr, sock);
    // Drain the request (request line + headers ending with \r\n\r\n).
    char buf[4096];
    size_t got = 0;
    while (got < sizeof(buf)) {
        auto r = sock->recv(buf + got, sizeof(buf) - got);
        if (r <= 0) break;
        got += r;
        if (std::string_view(buf, got).find("\r\n\r\n") != std::string_view::npos) break;
    }
    static const char hdr[] =
        "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\n\r\n";
    auto wr = sock->write(hdr, sizeof(hdr) - 1);
    EXPECT_EQ((ssize_t)(sizeof(hdr) - 1), wr);
    if (!g_close_delim_payload.empty()) {
        wr = sock->write(g_close_delim_payload.data(), g_close_delim_payload.size());
        EXPECT_EQ((ssize_t)g_close_delim_payload.size(), wr);
    }
    // Returning lets the server framework close the connection, signalling EOF
    // to the client (RFC 7230 §3.3.3 close-delimited framing).
    return 0;
}

// Same as close_delimited_handler but uses HTTP/1.1 with explicit
// "Connection: close" instead of HTTP/1.0 implicit close.
static int close_delimited_http11_handler(void*, ISocketStream* sock) {
    EXPECT_NE(nullptr, sock);
    char buf[4096];
    size_t got = 0;
    while (got < sizeof(buf)) {
        auto r = sock->recv(buf + got, sizeof(buf) - got);
        if (r <= 0) break;
        got += r;
        if (std::string_view(buf, got).find("\r\n\r\n") != std::string_view::npos) break;
    }
    static const char hdr[] =
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
        "Connection: close\r\n\r\n";
    auto wr = sock->write(hdr, sizeof(hdr) - 1);
    EXPECT_EQ((ssize_t)(sizeof(hdr) - 1), wr);
    if (!g_close_delim_payload.empty()) {
        wr = sock->write(g_close_delim_payload.data(), g_close_delim_payload.size());
        EXPECT_EQ((ssize_t)g_close_delim_payload.size(), wr);
    }
    return 0;
}

TEST(http_client, http10_close_delimited) {
    g_close_delim_payload.assign(8000, 'A');
    g_close_delim_payload.append(8000, 'B');

    auto server = new_tcp_socket_server();
    DEFER(delete server);
    server->set_handler({nullptr, &close_delimited_handler});
    EXPECT_EQ(0, server->bind_v4localhost());
    EXPECT_EQ(0, server->listen(100));
    server->start_loop();
    photon::thread_sleep(1);

    auto client = new_http_client();
    DEFER(delete client);
    auto op = client->new_operation(Verb::GET, to_url(server, "/cd"));
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    int ret = op->call();
    EXPECT_EQ(0, ret);
    EXPECT_EQ(200, op->resp.status_code());

    std::string out;
    out.resize(g_close_delim_payload.size() + 1024);
    size_t total = 0;
    while (total < out.size()) {
        auto r = op->resp.read((char*)out.data() + total, out.size() - total);
        ASSERT_GE(r, 0);
        if (r == 0) break;
        total += r;
    }
    out.resize(total);
    EXPECT_EQ(g_close_delim_payload.size(), out.size());
    EXPECT_EQ(g_close_delim_payload, out);
}

TEST(http_client, http11_connection_close_no_content_length) {
    // RFC 7230 §3.3.3: HTTP/1.1 with explicit "Connection: close" and neither
    // Content-Length nor Transfer-Encoding is also close-delimited.
    g_close_delim_payload.assign(6000, 'C');
    g_close_delim_payload.append(6000, 'D');

    auto server = new_tcp_socket_server();
    DEFER(delete server);
    server->set_handler({nullptr, &close_delimited_http11_handler});
    EXPECT_EQ(0, server->bind_v4localhost());
    EXPECT_EQ(0, server->listen(100));
    server->start_loop();
    photon::thread_sleep(1);

    auto client = new_http_client();
    DEFER(delete client);
    auto op = client->new_operation(Verb::GET, to_url(server, "/cd11"));
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    int ret = op->call();
    EXPECT_EQ(0, ret);
    EXPECT_EQ(200, op->resp.status_code());
    EXPECT_EQ("close", op->resp.headers["Connection"]);

    std::string out(g_close_delim_payload.size() + 1024, '\0');
    const size_t split = out.size() / 2;
    const iovec iov[] = {{&out[0], split},
                         {&out[split], out.size() - split}};
    auto total = op->resp.readv(iov, 2);
    ASSERT_EQ(g_close_delim_payload.size(), total);
    EXPECT_EQ(0, op->resp.readv(iov, 2));
    out.resize(total);
    EXPECT_EQ(g_close_delim_payload, out);
}

TEST(http_server, forward_proxy_close_delimited) {
    g_close_delim_payload.assign(5000, 'X');
    g_close_delim_payload.append(5000, 'Y');

    // Upstream: raw TCP server returning HTTP/1.0 close-delimited body.
    auto upstream = new_tcp_socket_server();
    DEFER(delete upstream);
    upstream->set_handler({nullptr, &close_delimited_handler});
    EXPECT_EQ(0, upstream->bind_v4localhost());
    EXPECT_EQ(0, upstream->listen(100));
    upstream->start_loop();

    // Photon forward proxy in front of the upstream.
    auto proxy_tcp = new_tcp_socket_server();
    DEFER(delete proxy_tcp);
    EXPECT_EQ(0, proxy_tcp->bind_v4localhost());
    EXPECT_EQ(0, proxy_tcp->listen(100));
    auto proxy_http = new_http_server();
    DEFER(delete proxy_http);
    auto proxy_handler = new_default_forward_proxy_handler(30 * 1000 * 1000);
    proxy_http->add_handler(proxy_handler, true);
    proxy_tcp->set_handler(proxy_http->get_connection_handler());
    proxy_tcp->start_loop();
    photon::thread_sleep(1);

    auto client = new_http_client();
    DEFER(delete client);
    auto op = client->new_operation(Verb::GET, to_url(upstream, "/cd"));
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    op->set_proxy(to_url(proxy_tcp, "/"));
    int ret = op->call();
    EXPECT_EQ(0, ret);
    EXPECT_EQ(200, op->resp.status_code());
    // The default forward proxy modifier must re-frame close-delimited
    // upstream responses as Transfer-Encoding: chunked downstream.
    EXPECT_EQ("chunked", op->resp.headers["Transfer-Encoding"]);

    std::string out;
    out.resize(g_close_delim_payload.size() + 1024);
    size_t total = 0;
    while (total < out.size()) {
        auto r = op->resp.read((char*)out.data() + total, out.size() - total);
        ASSERT_GE(r, 0);
        if (r == 0) break;
        total += r;
    }
    out.resize(total);
    EXPECT_EQ(g_close_delim_payload.size(), out.size());
    EXPECT_EQ(g_close_delim_payload, out);
}

// Helpers/tests for client dialer and resolver injection.
static void simple_get(Client* client, std::string_view target) {
    Client::OperationOnStack<> op(client, Verb::GET, target);
    op.req.headers.content_length(0);
    int ret = op.call();
    EXPECT_EQ(0, ret);
    if (ret != 0) return;
    EXPECT_EQ(200, op.resp.status_code());
    char buf[4096];
    auto n = op.resp.read(buf, op.resp.body_size());
    EXPECT_EQ((ssize_t)op.resp.body_size(), n);
}

class HeaderCaptureDialer : public IDialer {
public:
    std::vector<std::string> responses;
    std::vector<std::string> auth;
    int calls = 0;
    StringSocketStream* last = nullptr;
    ISocketStream* dial(const DialTarget& target, photon::Timeout) override {
        auth.emplace_back(target.proxy_auth);
        last = new_string_socket_stream();
        last->set_input(calls < (int)responses.size() ? responses[calls] :
            "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        ++calls;
        return last;
    }
};

struct BodyCleanupState {
    bool closed = false;
    bool cleanupWhileAlive = false;
    bool destroyed = false;
};

class BodyCleanupStream : public ISocketStream {
public:
    std::unique_ptr<StringSocketStream> inner;
    BodyCleanupState* state;

    explicit BodyCleanupStream(BodyCleanupState* state)
        : inner(new_string_socket_stream()), state(state) {}
    ~BodyCleanupStream() override { state->destroyed = true; }
    int close() override {
        state->closed = true;
        return 0;
    }
    ssize_t writev(const iovec* iov, int count) override {
        if (state->closed) {
            state->cleanupWhileAlive = true;
            errno = ECANCELED;
            return -1;
        }
        return inner->writev(iov, count);
    }
    ssize_t read(void* buffer, size_t count) override {
        return inner->read(buffer, count);
    }
    ssize_t readv(const iovec* iov, int count) override {
        return inner->readv(iov, count);
    }
    ssize_t write(const void* buffer, size_t count) override {
        return inner->write(buffer, count);
    }
    ssize_t recv(void* buffer, size_t count, int flags = 0) override {
        return inner->recv(buffer, count, flags);
    }
    ssize_t recv(const iovec* iov, int count, int flags = 0) override {
        return inner->recv(iov, count, flags);
    }
    ssize_t send(const void* buffer, size_t count, int flags = 0) override {
        return inner->send(buffer, count, flags);
    }
    ssize_t send(const iovec* iov, int count, int flags = 0) override {
        return inner->send(iov, count, flags);
    }
    ssize_t sendfile(int fd, off_t offset, size_t count) override {
        return inner->sendfile(fd, offset, count);
    }
    uint64_t timeout() const override { return inner->timeout(); }
    void timeout(uint64_t value) override { inner->timeout(value); }
    Object* get_underlay_object(uint64_t recursion = 0) override {
        return inner->get_underlay_object(recursion);
    }
    int setsockopt(int level, int name, const void* value,
                   socklen_t length) override {
        return inner->setsockopt(level, name, value, length);
    }
    int getsockopt(int level, int name, void* value,
                   socklen_t* length) override {
        return inner->getsockopt(level, name, value, length);
    }
    int getsockname(EndPoint& address) override {
        return inner->getsockname(address);
    }
    int getpeername(EndPoint& address) override {
        return inner->getpeername(address);
    }
    int getsockname(char* path, size_t count) override {
        return inner->getsockname(path, count);
    }
    int getpeername(char* path, size_t count) override {
        return inner->getpeername(path, count);
    }
};

class BodyCleanupDialer : public IDialer {
public:
    BodyCleanupState* state;

    explicit BodyCleanupDialer(BodyCleanupState* state) : state(state) {}
    ISocketStream* dial(const DialTarget&, photon::Timeout) override {
        return new BodyCleanupStream(state);
    }
};

TEST(http_client, per_hop_headers_preserve_configuration_and_body_callback) {
    for (int route = 0; route < 3; ++route) {
        for (bool tightBuffer : {false, true}) {
            HeaderCaptureDialer dialer;
            std::unique_ptr<Client> client(new_http_client());
            client->set_dialer(&dialer);
            client->set_user_agent("staged-agent");
            if (route != 0) client->set_proxy("http://url:credentials@proxy.example:8080");
            ASSERT_EQ(0, client->common_headers()->insert("X-Priority", "common"));
            ASSERT_EQ(0, client->common_headers()->content_length(7));
            ASSERT_EQ(0, client->common_headers()->insert("Proxy-Authorization", "Basic common"));
            auto authenticate = [](const DialTarget&, ProxyAuth& auth) -> int {
                return auth.headers.insert("X-Priority", "proxy");
            };
            client->set_proxy_authenticator(authenticate);
            auto target = route == 2 ? "https://origin.example/body" : "http://origin.example/body";
            auto op = client->new_operation(Verb::POST, target, tightBuffer ? 4096 : UINT16_MAX);
            DEFER(client->destroy_operation(op));
            ASSERT_EQ(0, op->req.headers.insert("X-Priority", "caller"));
            ASSERT_EQ(0, op->req.headers.insert("Proxy-Authorization", "Basic manual"));
            std::string padding(tightBuffer ? 2500 : 0, 'p');
            if (!padding.empty()) {
                ASSERT_EQ(0, op->req.headers.insert("X-Padding", padding));
            }
            auto before = std::string(op->req.headers.serialized());
            auto commonBefore = std::string(client->common_headers()->serialized());
            auto freeRegion = op->req.get_remain_space();
            int writes = 0;
            auto writer = [&](Request* request) -> ssize_t {
                EXPECT_EQ(&op->req, request);
                EXPECT_EQ(7U, request->headers.content_length());
                EXPECT_EQ("staged-agent", request->headers["User-Agent"]);
                EXPECT_EQ(route == 1 ? "proxy" : "caller", request->headers["X-Priority"]);
                auto address = uintptr_t(request->headers.serialized().data());
                if (!tightBuffer) {
                    EXPECT_GE(address, uintptr_t(freeRegion.first));
                    EXPECT_LT(address, uintptr_t(freeRegion.first) + freeRegion.second);
                }
                ++writes;
                return request->write("payload", 7) == 7 ? 0 : -1;
            };
            op->body_writer = writer;
            op->retry = 0;
            ASSERT_EQ(0, op->call());
            EXPECT_EQ(1, writes);
            EXPECT_EQ(before, op->req.headers.serialized());
            EXPECT_EQ(commonBefore, client->common_headers()->serialized());
            EXPECT_EQ(route == 0 ? "" : "Basic manual", dialer.auth.back());
            auto sentAuth = dialer.last->output().find("Proxy-Authorization:");
            if (route == 1) {
                EXPECT_NE(std::string::npos, sentAuth);
                EXPECT_EQ(std::string::npos, dialer.last->output().find("Proxy-Authorization:", sentAuth + 1));
            } else {
                EXPECT_EQ(std::string::npos, sentAuth);
            }
            EXPECT_EQ("payload", dialer.last->output().substr(dialer.last->output().size() - 7));
        }
    }
}

TEST(http_client, outgoing_buffer_grows_for_common_headers_and_cookies) {
    struct CookieJar : ICookieJar {
        int calls = 0;
        std::string value = std::string(4096, 'c');
        int set_cookies_to_headers(Request* request) override {
            ++calls;
            return request->headers.insert("Cookie", value);
        }
        int get_cookies_from_headers(std::string_view, Message*) override { return 0; }
    };
    for (bool useCookies : {false, true}) {
        HeaderCaptureDialer dialer;
        CookieJar jar;
        std::unique_ptr<Client> client(new_http_client(useCookies ? &jar : nullptr));
        client->set_dialer(&dialer);
        std::string value(4096, 'h');
        ASSERT_EQ(0, client->common_headers()->insert("X-Common", value));
        Client::OperationOnStack<512> op(client.get(), Verb::GET, "http://origin.example/");
        ASSERT_EQ(0, op.req.headers.content_length(0));
        auto configured = std::string(op.req.headers.serialized());
        ASSERT_EQ(0, op.call());
        EXPECT_EQ(1, dialer.calls);
        EXPECT_NE(std::string::npos, dialer.last->output().find("X-Common: " + value));
        if (useCookies) {
            EXPECT_EQ(1, jar.calls);
            EXPECT_NE(std::string::npos, dialer.last->output().find("Cookie: " + jar.value));
        }
        EXPECT_EQ(configured, op.req.headers.serialized());
    }
}

TEST(http_client, outgoing_buffer_limit_applies_to_composed_headers) {
    for (bool duplicate : {false, true}) {
        HeaderCaptureDialer dialer;
        std::unique_ptr<Client> client(new_http_client());
        client->set_dialer(&dialer);
        std::string value(40000, 'h');
        ASSERT_EQ(0, client->common_headers()->insert(duplicate ? "X-Large" : "X-Other", value));
        Client::OperationOnStack<> op(client.get(), Verb::GET, "http://origin.example/");
        ASSERT_EQ(0, op.req.headers.insert("X-Large", value));
        ASSERT_EQ(0, op.req.headers.content_length(0));
        auto configured = std::string(op.req.headers.serialized());
        errno = 0;
        if (duplicate) {
            ASSERT_EQ(0, op.call()); // estimate exceeds UINT16_MAX, actual message fits
            EXPECT_EQ(1, dialer.calls);
        } else {
            EXPECT_EQ(-1, op.call());
            EXPECT_EQ(ENOBUFS, errno);
            EXPECT_EQ(0, dialer.calls);
        }
        EXPECT_EQ(configured, op.req.headers.serialized());
    }
}

TEST(http_client, per_hop_headers_are_rebuilt_on_retry_and_redirect) {
    for (bool redirect : {false, true}) {
        HeaderCaptureDialer dialer;
        dialer.responses = {redirect ?
            "HTTP/1.1 302 Found\r\nLocation: https://other.example/next\r\nContent-Length: 0\r\n\r\n" : "",
            "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"};
        std::unique_ptr<Client> client(new_http_client());
        client->set_dialer(&dialer);
        client->set_proxy("http://proxy.example:8080");
        ASSERT_EQ(0, client->common_headers()->insert("X-Common", "retained"));
        Client::OperationOnStack<> op(client.get(), Verb::GET, "http://origin.example/first");
        ASSERT_EQ(0, op.req.headers.content_length(0));
        ASSERT_EQ(0, op.req.headers.insert("Proxy-Authorization", "Basic manual"));
        auto before = std::string(op.req.headers.serialized());
        op.retry = 1;
        ASSERT_EQ(0, op.call());
        EXPECT_EQ(2, dialer.calls);
        EXPECT_EQ("Basic manual", dialer.auth[0]);
        EXPECT_EQ("Basic manual", dialer.auth[1]);
        EXPECT_EQ("Basic manual", op.req.headers["Proxy-Authorization"]);
        EXPECT_EQ(std::string::npos, op.req.headers.serialized().find("X-Common"));
        EXPECT_NE(std::string::npos, dialer.last->output().find("X-Common: retained\r\n"));
        if (redirect) {
            EXPECT_EQ("other.example", op.req.host());
            EXPECT_EQ(std::string::npos, dialer.last->output().find("Proxy-Authorization:"));
        } else {
            EXPECT_EQ(before, op.req.headers.serialized());
            EXPECT_NE(std::string::npos, dialer.last->output().find("Proxy-Authorization: Basic manual\r\n"));
        }
    }
}

TEST(http_client, per_hop_headers_keep_duplicate_order_and_common_proxy_auth) {
    HeaderCaptureDialer dialer;
    std::unique_ptr<Client> client(new_http_client());
    client->set_dialer(&dialer);
    client->set_proxy("http://url:credentials@proxy.example:8080");
    ASSERT_EQ(0, client->common_headers()->insert("Proxy-Authorization", "Basic common"));
    ASSERT_EQ(0, client->common_headers()->insert("X-Repeated", "common"));
    Client::OperationOnStack<> op(client.get(), Verb::GET, "http://origin.example/");
    ASSERT_EQ(0, op.req.headers.content_length(0));
    ASSERT_EQ(0, op.req.headers.insert("X-Repeated", "first", 1));
    ASSERT_EQ(0, op.req.headers.insert("x-repeated", "second", 1));
    auto configured = std::string(op.req.headers.serialized());
    ASSERT_EQ(0, op.call());
    EXPECT_EQ(configured, op.req.headers.serialized());
    EXPECT_EQ("Basic common", dialer.auth.back());
    auto& wire = dialer.last->output();
    auto first = wire.find("X-Repeated: first\r\n");
    auto second = wire.find("x-repeated: second\r\n");
    EXPECT_NE(std::string::npos, first);
    EXPECT_NE(std::string::npos, second);
    EXPECT_LT(first, second);
    EXPECT_EQ(std::string::npos, wire.find("X-Repeated: common\r\n"));
    EXPECT_NE(std::string::npos, wire.find("Proxy-Authorization: Basic common\r\n"));
}

TEST(http_client, empty_proxy_authorization_overrides_url_credentials) {
    for (bool callerHeader : {false, true}) {
        HeaderCaptureDialer dialer;
        std::unique_ptr<Client> client(new_http_client());
        client->set_dialer(&dialer);
        client->set_proxy("http://url:credentials@proxy.example:8080");
        ASSERT_EQ(0, client->common_headers()->insert(
                         "Proxy-Authorization",
                         callerHeader ? "Basic common" : ""));
        Client::OperationOnStack<> op(client.get(), Verb::GET,
                                      "http://origin.example/");
        ASSERT_EQ(0, op.req.headers.content_length(0));
        if (callerHeader) {
            ASSERT_EQ(0, op.req.headers.insert("Proxy-Authorization", ""));
        }
        auto configured = std::string(op.req.headers.serialized());
        auto common = std::string(client->common_headers()->serialized());
        ASSERT_EQ(0, op.call());
        ASSERT_EQ(1U, dialer.auth.size());
        EXPECT_TRUE(dialer.auth[0].empty());
        EXPECT_EQ(std::string::npos,
                  dialer.last->output().find("Proxy-Authorization:"));
        EXPECT_EQ(configured, op.req.headers.serialized());
        EXPECT_EQ(common, client->common_headers()->serialized());
    }
}

TEST(http_client, per_hop_headers_restore_configuration_on_body_failure) {
    HeaderCaptureDialer dialer;
    std::unique_ptr<Client> client(new_http_client());
    client->set_dialer(&dialer);
    ASSERT_EQ(0, client->common_headers()->content_length(7));
    Client::OperationOnStack<> op(client.get(), Verb::POST, "http://origin.example/");
    ASSERT_EQ(0, op.req.headers.insert("X-Configured", "retained"));
    auto configured = std::string(op.req.headers.serialized());
    auto writer = [&](Request* request) -> ssize_t {
        EXPECT_EQ(7U, request->headers.content_length());
        errno = EIO;
        return -1;
    };
    op.body_writer = writer;
    op.retry = 0;
    EXPECT_NE(0, op.call());
    EXPECT_EQ(configured, op.req.headers.serialized());
    auto retryWriter = [](Request* request) -> ssize_t {
        return request->write("payload", 7) == 7 ? 0 : -1;
    };
    op.body_writer = retryWriter;
    ASSERT_EQ(0, op.call());
    EXPECT_EQ(configured, op.req.headers.serialized());
}

TEST(http_client, chunked_body_cleanup_precedes_failed_socket_destruction) {
    BodyCleanupState state;
    BodyCleanupDialer dialer(&state);
    std::unique_ptr<Client> client(new_http_client());
    client->set_dialer(&dialer);
    Client::OperationOnStack<> op(client.get(), Verb::POST,
                                  "http://origin.example/");
    ASSERT_EQ(0, op.req.headers.insert("Transfer-Encoding", "chunked"));
    auto configured = std::string(op.req.headers.serialized());
    auto writer = [](Request*) -> ssize_t {
        errno = EIO;
        return -1;
    };
    op.body_writer = writer;
    op.retry = 0;
    EXPECT_NE(0, op.call());
    EXPECT_TRUE(state.closed);
    EXPECT_TRUE(state.cleanupWhileAlive);
    EXPECT_TRUE(state.destroyed);
    EXPECT_EQ(configured, op.req.headers.serialized());
}

TEST(http_client, per_hop_headers_validate_merged_body_framing) {
    HeaderCaptureDialer dialer;
    std::unique_ptr<Client> client(new_http_client());
    client->set_dialer(&dialer);
    ASSERT_EQ(0, client->common_headers()->content_length(7));
    Client::OperationOnStack<> op(client.get(), Verb::POST, "http://origin.example/");
    ASSERT_EQ(0, op.req.headers.insert("Transfer-Encoding", "chunked"));
    auto configured = std::string(op.req.headers.serialized());
    errno = 0;
    EXPECT_NE(0, op.call());
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(0, dialer.calls);
    EXPECT_EQ(configured, op.req.headers.serialized());
}

TEST(http_client, per_hop_headers_preserve_explicit_cookie_precedence) {
    for (int source = 0; source < 3; ++source) {
        for (auto value : {"manual=value", ""}) {
            HeaderCaptureDialer dialer;
            std::unique_ptr<ICookieJar> cookies(new_simple_cookie_jar());
            std::unique_ptr<Client> client(new_http_client(cookies.get()));
            client->set_dialer(&dialer);
            dialer.responses = {
                "HTTP/1.1 200 OK\r\nSet-Cookie: fresh=value; Path=/\r\nContent-Length: 0\r\n\r\n"};
            {
                Client::OperationOnStack<> seed(client.get(), Verb::GET, "http://origin.example/");
                ASSERT_EQ(0, seed.call());
            }
            if (source != 0) {
                ASSERT_EQ(0, client->common_headers()->insert("Cookie", source == 1 ? value : "common=value"));
            }
            Client::OperationOnStack<> op(client.get(), Verb::GET, "http://origin.example/");
            if (source != 1) {
                ASSERT_EQ(0, op.req.headers.insert("cOoKiE", value));
            }
            auto configured = std::string(op.req.headers.serialized());
            auto common = std::string(client->common_headers()->serialized());
            ASSERT_EQ(0, op.call());
            auto expected = std::string(source == 1 ? "Cookie: " : "cOoKiE: ") + value + "\r\n";
            EXPECT_NE(std::string::npos, dialer.last->output().find(expected));
            EXPECT_NE(std::string::npos, dialer.last->output().find("Connection: keep-alive\r\n"));
            EXPECT_EQ(std::string::npos, dialer.last->output().find("fresh=value"));
            EXPECT_EQ(configured, op.req.headers.serialized());
            EXPECT_EQ(common, client->common_headers()->serialized());
        }
    }
}

TEST(http_client, per_hop_headers_refresh_cookies_after_redirect) {
    HeaderCaptureDialer dialer;
    std::unique_ptr<ICookieJar> cookies(new_simple_cookie_jar());
    std::unique_ptr<Client> client(new_http_client(cookies.get()));
    client->set_dialer(&dialer);
    dialer.responses = {
        "HTTP/1.1 302 Found\r\nLocation: /next\r\nSet-Cookie: fresh=value; Path=/\r\nContent-Length: 0\r\n\r\n",
        "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n"};
    Client::OperationOnStack<> op(client.get(), Verb::GET, "http://origin.example/first");
    ASSERT_EQ(0, op.req.headers.content_length(0));
    ASSERT_EQ(0, op.call());
    EXPECT_EQ(2, dialer.calls);
    EXPECT_NE(std::string::npos, dialer.last->output().find("Cookie: fresh=value\r\n"));
    EXPECT_TRUE(op.req.headers["Cookie"].empty());
    EXPECT_EQ("/next", op.req.abs_path());
}

TEST(http_client, dialer_injection) {
    auto tcpserver = new_tcp_socket_server();
    tcpserver->bind_v4localhost();
    tcpserver->listen();
    DEFER(delete tcpserver);
    auto server = new_http_server();
    DEFER(delete server);
    server->add_handler(new SimpleHandler, true, "/simple");
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();

    struct CountingDialer : public IDialer {
        ISocketClient* cli = new_tcp_socket_client();
        int dials = 0;
        bool saw_proxy = false, saw_secure = false;
        ~CountingDialer() override { delete cli; }
        ISocketStream* dial(const DialTarget& t, photon::Timeout timeout) override {
            dials++;
            saw_proxy = t.via_proxy();
            saw_secure = t.secure;
            cli->timeout(timeout.timeout());
            IPAddr addr("127.0.0.1");   // no DNS in this test dialer
            return cli->connect(EndPoint(addr, t.port));
        }
    } dialer;

    auto client = new_http_client();
    DEFER(delete client);
    client->set_dialer(&dialer);
    simple_get(client, to_url(tcpserver, "/simple"));
    EXPECT_GT(dialer.dials, 0);
    EXPECT_FALSE(dialer.saw_proxy);
    EXPECT_FALSE(dialer.saw_secure);
}

static std::vector<IPAddr> g_resolve_filter_seen;
static bool resolve_filter_accept_all(void*, IPAddr addr) {
    g_resolve_filter_seen.push_back(addr);
    return true;
}
static bool resolve_filter_reject_all(void*, IPAddr addr) {
    g_resolve_filter_seen.push_back(addr);
    return false;
}

class TestFilteredResolver : public Resolver {
public:
    Resolver* inner;
    Delegate<bool, IPAddr> filter;
    int* destroyed;
    explicit TestFilteredResolver(Delegate<bool, IPAddr> filter, int* destroyed = nullptr)
        : inner(new_default_resolver()), filter(filter), destroyed(destroyed) {}
    ~TestFilteredResolver() {
        delete inner;
        if (destroyed) ++*destroyed;
    }
    IPAddr resolve(std::string_view host, photon::Timeout timeout = {}) override {
        return inner->resolve_filter(host, filter, timeout);
    }
    IPAddr resolve_filter(std::string_view host, Delegate<bool, IPAddr>,
                          photon::Timeout timeout = {}) override {
        return inner->resolve_filter(host, filter, timeout);
    }
    void discard_cache(std::string_view host, IPAddr ip) override {
        inner->discard_cache(host, ip);
    }
};

TEST(http_client, resolver_injection) {
    auto tcpserver = new_tcp_socket_server();
    tcpserver->bind_v4localhost();
    tcpserver->listen();
    DEFER(delete tcpserver);
    auto server = new_http_server();
    DEFER(delete server);
    server->add_handler(new SimpleHandler, true, "/simple");
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();
    auto target = to_url(tcpserver, "/simple");

    // Borrowed resolvers can be shared by clients. Their dialers are destroyed
    // before the resolver's owner releases it.
    auto resolver = new_default_resolver();
    auto c1 = new_http_client();
    auto c2 = new_http_client();
    c1->set_resolver(resolver);
    c2->set_resolver(resolver);
    simple_get(c1, target);
    simple_get(c2, target);
    delete c1;
    delete c2;
    delete resolver;

    // Changing the resolver after the first request must also affect an existing
    // per-vCPU dialer. The owned resolver is released after that dialer drains.
    int rejected_destroyed = 0;
    {
        auto client = new_http_client();
        DEFER(delete client);
        auto numeric_target = estring().appends(
            "http://127.0.0.1:", tcpserver->getsockname().port, "/simple");
        simple_get(client, numeric_target);   // build this vCPU's dialer first
        client->set_resolver(new TestFilteredResolver(
            {nullptr, &resolve_filter_reject_all}, &rejected_destroyed), true);
        g_resolve_filter_seen.clear();
        auto hostname_target = estring().appends(
            "http://localhost:", tcpserver->getsockname().port, "/simple");
        Client::OperationOnStack<> op(client, Verb::GET, hostname_target);
        op.retry = 0;
        EXPECT_NE(0, op.call());
        EXPECT_EQ(-1, op.status_code);
        EXPECT_FALSE(g_resolve_filter_seen.empty());
    }
    EXPECT_EQ(1, rejected_destroyed);

    // The same owned-resolver path succeeds when the filter accepts addresses.
    int accepted_destroyed = 0;
    {
        auto client = new_http_client();
        DEFER(delete client);
        client->set_resolver(new TestFilteredResolver(
            {nullptr, &resolve_filter_accept_all}, &accepted_destroyed), true);
        g_resolve_filter_seen.clear();
        Client::OperationOnStack<> op(client, Verb::GET, target);
        EXPECT_EQ(0, op.call());
        EXPECT_EQ(200, op.resp.status_code());
        EXPECT_FALSE(g_resolve_filter_seen.empty());
    }
    EXPECT_EQ(1, accepted_destroyed);
}

TEST(http_client, repeated_resolver_registration_preserves_ownership) {
    int owned_destroyed = 0;
    auto client = new_http_client();
    auto owned = new TestFilteredResolver(
        {nullptr, &resolve_filter_accept_all}, &owned_destroyed);
    client->set_resolver(owned, true);
    client->set_resolver(owned, true);
    client->set_resolver(owned, false);
    EXPECT_EQ(0, owned_destroyed);
    delete client;
    EXPECT_EQ(1, owned_destroyed);

    int borrowed_destroyed = 0;
    client = new_http_client();
    auto borrowed = new TestFilteredResolver(
        {nullptr, &resolve_filter_accept_all}, &borrowed_destroyed);
    client->set_resolver(borrowed, false);
    client->set_resolver(borrowed, true);
    delete client;
    EXPECT_EQ(0, borrowed_destroyed);
    delete borrowed;
    EXPECT_EQ(1, borrowed_destroyed);
}

TEST(http_client, resolver_replacement_destroys_outside_setter_lock) {
    struct ReentrantResolver : TestFilteredResolver {
        Client* client;
        ReentrantResolver(Client* client, int* destroyed)
            : TestFilteredResolver({nullptr, &resolve_filter_accept_all}, destroyed),
              client(client) {}
        ~ReentrantResolver() override {
            // Model timer cleanup yielding while another setter runs. Reentry
            // must also be safe while releasing the client's last old lease.
            photon::thread_yield();
            client->set_resolver(nullptr);
        }
    };

    std::unique_ptr<Client> client(new_http_client());
    int old_destroyed = 0, next_destroyed = 0;
    client->set_resolver(new ReentrantResolver(client.get(), &old_destroyed), true);
    client->set_resolver(new TestFilteredResolver(
        {nullptr, &resolve_filter_accept_all}, &next_destroyed), true);
    EXPECT_EQ(1, old_destroyed);
    EXPECT_EQ(1, next_destroyed);
    client.reset();
    EXPECT_EQ(1, old_destroyed);
    EXPECT_EQ(1, next_destroyed);
}

TEST(http_client, owned_resolver_last_request_lease_reclaims_on_owner) {
    auto tcpserver = new_tcp_socket_server();
    DEFER(delete tcpserver);
    ASSERT_EQ(0, tcpserver->bind_v4localhost());
    ASSERT_EQ(0, tcpserver->listen());
    auto server = new_http_server();
    DEFER(delete server);
    server->add_handler(new SimpleHandler, true, "/simple");
    tcpserver->set_handler(server->get_connection_handler());
    ASSERT_EQ(0, tcpserver->start_loop());

    photon::semaphore entered(0), release(0), done(0);
    int destroyed = 0;
    struct BlockingResolver : TestFilteredResolver {
        photon::semaphore *entered, *release;
        photon::vcpu_base* owner = photon::get_vcpu();
        BlockingResolver(int* destroyed, photon::semaphore* entered,
                         photon::semaphore* release)
            : TestFilteredResolver({nullptr, &resolve_filter_accept_all}, destroyed),
              entered(entered), release(release) {}
        ~BlockingResolver() override { EXPECT_EQ(owner, photon::get_vcpu()); }
        IPAddr resolve(std::string_view host, photon::Timeout timeout = {}) override {
            auto result = inner->resolve(host, timeout);
            entered->signal(1);
            release->wait(1);
            return result;
        }
    };
    std::unique_ptr<Client> client(new_http_client());
    client->set_resolver(new BlockingResolver(&destroyed, &entered, &release), true);
    auto target = to_url(tcpserver, "/simple");
    std::thread worker([&] {
        EXPECT_EQ(0, photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE));
        simple_get(client.get(), target);
        done.signal(1);
        EXPECT_EQ(0, photon::fini());
    });
    EXPECT_EQ(0, entered.wait(1, 5ULL * 1000 * 1000));
    client->set_resolver(nullptr);
    EXPECT_EQ(0, destroyed);
    release.signal(1);
    EXPECT_EQ(0, done.wait(1, 5ULL * 1000 * 1000));
    worker.join();
    EXPECT_EQ(1, destroyed);
}

TEST(http_client, owned_resolver_owner_fini_waits_for_last_lease) {
    struct LeaseClient : ClientImpl {
        LeaseClient() : ClientImpl(nullptr, nullptr) {}
        std::shared_ptr<Resolver> lease() { return atomic_load_resolver(&m_resolver); }
    };
    std::unique_ptr<LeaseClient> client(new LeaseClient());
    photon::semaphore ready(0), start_fini(0), done(0);
    std::atomic<int> destroyed{0};
    std::atomic<bool> finished{false};
    std::thread owner([&] {
        EXPECT_EQ(0, photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE));
        struct TrackedResolver : TestFilteredResolver {
            std::atomic<int>* destroyed;
            photon::vcpu_base* built_on = photon::get_vcpu();
            explicit TrackedResolver(std::atomic<int>* destroyed)
                : TestFilteredResolver({nullptr, &resolve_filter_accept_all}),
                  destroyed(destroyed) {}
            ~TrackedResolver() override {
                EXPECT_EQ(built_on, photon::get_vcpu());
                ++*destroyed;
            }
        };
        client->set_resolver(new TrackedResolver(&destroyed), true);
        ready.signal(1);
        start_fini.wait(1);
        EXPECT_EQ(0, photon::fini());
        finished.store(true);
        done.signal(1);
    });
    EXPECT_EQ(0, ready.wait(1, 5ULL * 1000 * 1000));
    auto lease = client->lease();
    client->set_resolver(nullptr);
    start_fini.signal(1);
    photon::thread_usleep(20'000);
    EXPECT_FALSE(finished.load());
    EXPECT_EQ(0, destroyed.load());
    lease.reset();
    EXPECT_EQ(0, done.wait(1, 5ULL * 1000 * 1000));
    owner.join();
    EXPECT_EQ(1, destroyed.load());
}

TEST(http_client, cross_vcpu_client_destruction) {
    std::unique_ptr<ISocketServer> tcpserver(new_tcp_socket_server());
    ASSERT_EQ(0, tcpserver->bind_v4localhost());
    ASSERT_EQ(0, tcpserver->listen());
    std::unique_ptr<HTTPServer> server(new_http_server());
    server->add_handler(new SimpleHandler, true, "/simple");
    tcpserver->set_handler(server->get_connection_handler());
    ASSERT_EQ(0, tcpserver->start_loop());
    auto target = to_url(tcpserver.get(), "/simple");

    std::atomic<int> retired{0}, wrongOwner{0};
    struct TrackedDialer : IDialer {
        std::atomic<int>* retired;
        std::atomic<int>* wrongOwner;
        photon::vcpu_base* owner = photon::get_vcpu();
        std::unique_ptr<IDialer> inner{new_http_dialer()};
        TrackedDialer(std::atomic<int>* retired, std::atomic<int>* wrongOwner)
            : retired(retired), wrongOwner(wrongOwner) {}
        ~TrackedDialer() override {
            if (owner != photon::get_vcpu()) ++*wrongOwner;
            inner.reset();
            ++*retired;
        }
        ISocketStream* dial(const DialTarget& target, photon::Timeout timeout) override {
            return inner->dial(target, timeout);
        }
    };
    auto makeDialer = [&]() -> IDialer* { return new TrackedDialer(&retired, &wrongOwner); };
    std::unique_ptr<ClientImpl> client(static_cast<ClientImpl*>(new_http_client()));
    client->m_builtin_dialer.reset(new_vcpu_local_dialer(makeDialer));
    client->timeout(5'000'000);
    photon::semaphore req_done(0), quit(0), done(0);
    std::thread th([&] {
        DEFER(done.signal(1));
        ASSERT_EQ(0, photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE));
        DEFER(photon::fini());
        simple_get(client.get(), target);
        std::unique_ptr<ISocketStream> native(client->native_connect(
            "127.0.0.1", tcpserver->getsockname().port, false, 5'000'000));
        EXPECT_NE(nullptr, native);
        req_done.signal(1);
        EXPECT_EQ(0, quit.wait(1, 10'000'000));
        if (native) {
            native->timeout(5'000'000);
            const char request[] = "GET /simple HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            EXPECT_EQ(ssize_t(sizeof(request) - 1), native->write(request, sizeof(request) - 1));
            char buffer[8192];
            struct TestResponse : Response { using Response::receive_header; };
            TestResponse response;
            response.reset(buffer, sizeof(buffer), false, native.get(), false, Verb::GET);
            response.reset_status(HEADER_SENT);
            EXPECT_EQ(0, response.receive_header(5'000'000));
            EXPECT_EQ(200, response.status_code());
        }
    });
    DEFER(quit.signal(1); EXPECT_EQ(0, done.wait(1, 10'000'000)); th.join());
    ASSERT_EQ(0, req_done.wait(1, 10'000'000));
    client.reset(); // native remains checked out on its owner until quit
    EXPECT_EQ(1, retired.load());
    EXPECT_EQ(0, wrongOwner.load());
}

TEST(http_client, response_and_native_stream_outlive_client) {
    std::unique_ptr<ISocketServer> tcp(new_tcp_socket_server());
    ASSERT_EQ(0, tcp->bind_v4localhost());
    ASSERT_EQ(0, tcp->listen());
    std::unique_ptr<HTTPServer> server(new_http_server());
    server->add_handler(new SimpleHandler, true, "/simple");
    tcp->set_handler(server->get_connection_handler());
    ASSERT_EQ(0, tcp->start_loop());
    auto url = to_url(tcp.get(), "/simple");

    std::unique_ptr<Client> client(new_http_client());
    Client::OperationOnStack<> op(client.get(), Verb::GET, url);
    ASSERT_EQ(0, op.call());
    std::unique_ptr<ISocketStream> native(client->native_connect(
        "127.0.0.1", tcp->getsockname().port));
    ASSERT_NE(nullptr, native);
    client.reset();

    char body[7];
    ASSERT_EQ(7, op.resp.read(body, sizeof(body)));
    EXPECT_EQ("/simple", std::string(body, sizeof(body)));
    const char request[] = "GET /simple HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ASSERT_EQ(sizeof(request) - 1, native->write(request, sizeof(request) - 1));
    native->timeout(5ULL * 1000 * 1000);
    struct NativeResponse final : Response {
        using Response::Response;
        using Response::receive_header;
    };
    char buffer[8 * 1024];
    NativeResponse response(buffer, sizeof(buffer));
    response.reset(native.get(), false);
    ASSERT_EQ(0, response.receive_header());
    EXPECT_EQ(200, response.status_code());
    ASSERT_EQ(7, response.read(body, sizeof(body)));
    EXPECT_EQ("/simple", std::string(body, sizeof(body)));
}

// A proxy serves a plaintext origin by forwarding an absolute-URI request, but a
// TLS origin is reached through a CONNECT tunnel, inside which the request is
// written in origin-form, exactly as if there were no proxy at all.
TEST(http_client, proxy_request_line) {
    auto client = new_http_client();
    DEFER(delete client);
    client->set_proxy("http://127.0.0.1:8888");

    Client::OperationOnStack<4096> plain(client, Verb::GET, "http://example.com/a?b=c");
    EXPECT_TRUE(plain.req.target() == "http://example.com/a?b=c");
    EXPECT_FALSE(plain.req.secure());

    Client::OperationOnStack<4096> tls(client, Verb::GET, "https://example.com/a?b=c");
    EXPECT_TRUE(tls.req.target() == "/a?b=c");
    EXPECT_TRUE(tls.req.secure());
    EXPECT_TRUE(tls.req.host() == "example.com");   // ...and Host still names the origin
}

// Reports which of the headers meant for the proxy the origin got to see. A
// tunneled request is read by the origin, so none of them may reach it -- unlike
// a forwarded one, which the proxy itself reads.
class ProxyAuthEchoHandler : public http::HTTPHandler {
public:
    int handle_request(http::Request& req, http::Response& resp, std::string_view) {
        estring body;
        if (!req.headers["Proxy-Authorization"].empty()) body.appends("auth ");
        if (!req.headers["X-Tenant"].empty()) body.appends("tenant ");
        if (body.empty()) body = "none";
        resp.set_result(200);
        resp.headers.content_length(body.size());
        if (resp.write(body.data(), body.size()) != (ssize_t)body.size())
            LOG_ERRNO_RETURN(0, -1, "send body failed");
        return 0;
    }
};

// Answers with a redirect to `location`, so that one operation continues on a
// second hop -- which may well be reached in a different way than the first.
class RedirectHandler : public http::HTTPHandler {
public:
    std::string location;
    RedirectHandler(std::string_view loc) : location(loc) { }
    int handle_request(http::Request&, http::Response& resp, std::string_view) {
        resp.set_result(302);
        resp.headers.insert("Location", location);
        resp.headers.content_length(0);
        return 0;
    }
};

static std::string get_body(Client* client, std::string_view target) {
    Client::OperationOnStack<> op(client, Verb::GET, target);
    op.req.headers.content_length(0);
    if (op.call() != 0) return "<call failed>";
    EXPECT_EQ(200, op.resp.status_code());
    std::string body(op.resp.body_size(), '\0');
    if (!body.empty() &&
        op.resp.read(&body[0], body.size()) != (ssize_t)body.size())
        return "<read failed>";
    return body;
}

// A CONNECT proxy: answers the tunnel request, then relays bytes to the origin
// named in the request-target, so that the client's TLS handshake -- and
// everything after it -- reaches the origin instead of the proxy.
struct FakeConnectProxy {
    ISocketServer* srv = new_tcp_socket_server();
    ISocketClient* cli = new_tcp_socket_client();
    std::string want_auth;   // if set, demand this Proxy-Authorization header line
    std::string authority;   // the request-target of the last CONNECT
    std::string redirect_to; // if set, a forwarded request is answered with a 302 to here
    bool serve_forwards = false; // answer forwarded requests with a plain 200
    bool secure = false;
    TLSContext* tls_context = nullptr;
    estring last_head;       // the head of the last request, forwarded or CONNECT
    int connects = 0;        // tunnels established
    int forwards = 0;        // forwarded (non-CONNECT) requests answered
    int denials = 0;         // CONNECTs answered with 407
    int live = 0;            // handlers currently relaying

    ~FakeConnectProxy() {
        delete srv;   // stops accepting; the tunnels in flight are the client's
        photon::thread_yield(); // let already accepted handlers enter live
        for (int i = 0; live > 0 && i < 10000; ++i)
            photon::thread_usleep(1000);
        EXPECT_EQ(0, live);
        delete cli;
    }

    int start(TLSContext* context = nullptr) {
        tls_context = context;
        secure = (context != nullptr);
        srv->set_handler({this, &FakeConnectProxy::handle});
        if (srv->bind_v4localhost() < 0 || srv->listen() < 0) return -1;
        return srv->start_loop();
    }

    estring url(std::string_view user_passwd = {},
                 std::string_view host = "127.0.0.1") {
        return estring().appends(secure ? "https://" : "http://",
            estring::make_conditional_cat_list(!user_passwd.empty(), user_passwd, "@"),
            host, ":", srv->getsockname().port);
    }

    int handle(ISocketStream* s) {
        live++;
        DEFER(live--);
        // Count TLS handshakes too: a failed peer verification can leave an
        // accepted handshake running after the client's call has returned.
        std::unique_ptr<ISocketStream> tls;
        if (tls_context) {
            tls.reset(new_tls_stream(tls_context, s, SecurityRole::Server, false));
            if (!tls) return 0;
            s = tls.get();
        }
        char buf[4096];
        size_t n = 0, end;
        while (true) {
            auto r = s->recv(buf + n, sizeof(buf) - n);
            if (r <= 0) return 0;
            n += (size_t)r;
            end = estring_view(buf, n).find("\r\n\r\n");
            if (end != estring_view::npos) break;
            if (n == sizeof(buf)) return 0;
        }
        estring_view head(buf, end);   // "CONNECT host:port HTTP/1.1\r\n..."
        last_head.assign(head.data(), head.size());
        if (!head.starts_with("CONNECT ")) {
            // A forwarded request, in absolute-URI form. Answering it right here is
            // all a test needs of a forwarding proxy: with a redirect, so that the
            // very same operation carries on as a tunneled one, or with a plain 200.
            if (redirect_to.empty() && !serve_forwards)
                LOG_ERROR_RETURN(0, 0, "not a CONNECT request, ", VALUE(head));
            forwards++;
            estring resp;
            if (!redirect_to.empty())
                resp.appends("HTTP/1.1 302 Found\r\nLocation: ", redirect_to, "\r\n");
            else
                resp.appends("HTTP/1.1 200 OK\r\n");
            resp.appends("Content-Length: 0\r\nConnection: close\r\n\r\n");
            s->write(resp.data(), resp.size());
            return 0;
        }
        auto sp1 = head.find(' ');
        auto sp2 = head.find(' ', sp1 + 1);
        if (sp2 == estring_view::npos)
            LOG_ERROR_RETURN(0, 0, "malformed CONNECT request, ", VALUE(head));
        authority.assign(head.data() + sp1 + 1, sp2 - sp1 - 1);

        if (!want_auth.empty() && head.find(want_auth.c_str()) == estring_view::npos) {
            denials++;
            static const char kDenied[] = "HTTP/1.1 407 Proxy Authentication Required\r\n"
                "Proxy-Authenticate: Basic realm=\"test\"\r\nContent-Length: 0\r\n\r\n";
            s->write(kDenied, sizeof(kDenied) - 1);
            return 0;
        }

        auto colon = estring_view(authority).find_last_of(':');
        EndPoint origin(IPAddr::V4Loopback(),
            (uint16_t)estring_view(authority).substr(colon + 1).to_uint64());
        auto up = cli->connect(origin);
        if (!up) {
            static const char kBadGateway[] = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n";
            s->write(kBadGateway, sizeof(kBadGateway) - 1);
            LOG_ERRNO_RETURN(0, 0, "failed to reach the origin `", origin);
        }
        DEFER(delete up);
        static const char kEstablished[] = "HTTP/1.1 200 Connection Established\r\n\r\n";
        if (s->write(kEstablished, sizeof(kEstablished) - 1) < 0)
            LOG_ERRNO_RETURN(0, 0, "failed to answer CONNECT");
        connects++;
        relay(s, up);
        return 0;
    }

    static void copy(ISocketStream* from, ISocketStream* to) {
        char buf[16 * 1024];
        while (true) {
            auto r = from->recv(buf, sizeof(buf));
            if (r <= 0) break;
            if (to->write(buf, r) != r) break;
        }
    }

    void relay(ISocketStream* down, ISocketStream* up) {
        bool stopped = false;
        auto th = photon::thread_enable_join(photon::thread_create11(
            [&, other = photon::CURRENT] {
                copy(up, down);
                if (!stopped) photon::thread_interrupt(other, ECANCELED);
            }));
        copy(down, up);
        stopped = true;
        photon::thread_interrupt((photon::thread*)th, ECANCELED);
        photon::thread_join(th);
    }
};

// Brings up a TLS origin server on localhost, serving `handler`.
struct TLSOrigin {
    TLSContext* ctx;
    ISocketServer* srv = nullptr;
    HTTPServer* http = new_http_server();
    int live = 0;

    explicit TLSOrigin(TLSContext* context = nullptr)
        : ctx(context ? context : new_tls_context(cert_str, key_str, passphrase_str)) {}

    ~TLSOrigin() {
        delete srv;
        photon::thread_yield();
        while (live > 0) photon::thread_usleep(1000);
        delete http;
        delete ctx;
    }

    int start(HTTPHandler* handler) {
        if (!ctx) return -1;
        srv = new_tcp_socket_server();
        if (!srv) return -1;
        http->add_handler(handler, true, "/simple");
        srv->set_handler({this, &TLSOrigin::handle});
        if (srv->bind_v4localhost() < 0 || srv->listen() < 0) return -1;
        return srv->start_loop();
    }

    int handle(ISocketStream* stream) {
        ++live;
        DEFER(--live);
        std::unique_ptr<ISocketStream> tls(new_tls_stream(
            ctx, stream, SecurityRole::Server, false));
        if (!tls) return 0;
        return http->get_connection_handler().fire(tls.get());
    }

    estring url(std::string_view path) {
        return estring().appends("https://127.0.0.1:", srv->getsockname().port, path);
    }
    estring authority() {
        return estring().appends("127.0.0.1:", srv->getsockname().port);
    }
};

// the test origin is self-signed, so the client must not verify it
static TLSContext* new_unverifying_context() {
    auto ctx = new_tls_context(nullptr, nullptr, nullptr);
    if (ctx) ctx->set_verify_mode(VerifyMode::NONE);
    return ctx;
}

TEST(http_client, connect_tunnel) {
    FakeConnectProxy proxy;      // destroyed last, after the tunnels are gone
    ASSERT_EQ(0, proxy.start());
    TLSOrigin origin;
    ASSERT_EQ(0, origin.start(new SimpleHandler));

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);
    client->set_proxy(proxy.url());

    // SimpleHandler echoes the request-target back, which is how we see that the
    // request travelled through the tunnel in origin-form
    EXPECT_EQ("/simple", get_body(client, origin.url("/simple")));
    EXPECT_EQ(1, proxy.connects);
    EXPECT_EQ(origin.authority(), proxy.authority);

    // the tunnel is pooled, so the next request through it costs no CONNECT
    EXPECT_EQ("/simple", get_body(client, origin.url("/simple")));
    EXPECT_EQ(1, proxy.connects);
}

TEST(http_client, secure_proxy_forwarding_verifies_proxy_hostname) {
    auto chain = generate_ca_signed_cert({"DNS:localhost"}, "localhost");
    std::unique_ptr<TLSContext> proxy_context(new_tls_context(
        chain.cert_pem.c_str(), chain.key_pem.c_str(), nullptr));
    ASSERT_NE(nullptr, proxy_context);
    FakeConnectProxy proxy;
    proxy.serve_forwards = true;
    ASSERT_EQ(0, proxy.start(proxy_context.get()));
    std::unique_ptr<TLSContext> client_context(new_tls_context());
    ASSERT_NE(nullptr, client_context);
    ASSERT_EQ(0, client_context->set_ca_cert(chain.ca_pem.c_str()));
    std::unique_ptr<Client> client(new_http_client(nullptr, client_context.get()));
    client->set_proxy(proxy.url({}, "localhost"));
    // The origin name intentionally differs from the proxy certificate.
    EXPECT_EQ("", get_body(client.get(), "http://origin.invalid/simple"));
    EXPECT_EQ(1, proxy.forwards);
    EXPECT_EQ(0, proxy.connects);
    EXPECT_NE(std::string::npos, proxy.last_head.find(
        "GET http://origin.invalid/simple HTTP/1.1"));

    client->set_proxy(proxy.url({}, "127.0.0.1"));
    Client::OperationOnStack<> mismatch(client.get(), Verb::GET,
                                       "http://localhost/simple");
    mismatch.retry = 0;
    EXPECT_NE(0, mismatch.call()); // proxy cert has no IP SAN
    EXPECT_EQ(1, proxy.forwards);
}

TEST(http_client, secure_proxy_connect_verifies_both_hostnames) {
    auto proxy_chain = generate_ca_signed_cert({"DNS:localhost"}, "localhost",
                                                "ProxyTestCA");
    auto origin_chain = generate_ca_signed_cert({"DNS:origin.test"}, "origin.test",
                                                 "OriginTestCA");
    std::unique_ptr<TLSContext> proxy_context(new_tls_context(
        proxy_chain.cert_pem.c_str(), proxy_chain.key_pem.c_str(), nullptr));
    ASSERT_NE(nullptr, proxy_context);
    FakeConnectProxy proxy;
    ASSERT_EQ(0, proxy.start(proxy_context.get()));
    TLSOrigin origin(new_tls_context(origin_chain.cert_pem.c_str(),
                                     origin_chain.key_pem.c_str(), nullptr));
    ASSERT_EQ(0, origin.start(new SimpleHandler));
    std::unique_ptr<TLSContext> client_context(new_tls_context());
    ASSERT_NE(nullptr, client_context);
    auto roots = proxy_chain.ca_pem + origin_chain.ca_pem;
    ASSERT_EQ(0, client_context->set_ca_cert(roots.c_str()));
    std::unique_ptr<Client> client(new_http_client(nullptr, client_context.get()));
    client->set_proxy(proxy.url({}, "localhost"));
    auto port = origin.srv->getsockname().port;
    auto target = estring().appends("https://origin.test:", port, "/simple");
    EXPECT_EQ("/simple", get_body(client.get(), target));
    EXPECT_EQ(1, proxy.connects); // decrypted CONNECT preceded origin TLS
    EXPECT_EQ(0, proxy.forwards);
    EXPECT_EQ(estring().appends("origin.test:", port), proxy.authority);

    Client::OperationOnStack<> wrong_origin(client.get(), Verb::GET,
        estring().appends("https://wrong-origin.test:", port, "/simple"));
    wrong_origin.retry = 0;
    EXPECT_NE(0, wrong_origin.call());
    EXPECT_EQ(2, proxy.connects); // proxy TLS succeeded; origin identity failed

    client->set_proxy(proxy.url({}, "127.0.0.1"));
    Client::OperationOnStack<> wrong_proxy(client.get(), Verb::GET, target);
    wrong_proxy.retry = 0;
    EXPECT_NE(0, wrong_proxy.call());
    EXPECT_EQ(2, proxy.connects); // rejected before emitting another CONNECT
}

TEST(http_client, connect_tunnel_auth) {
    FakeConnectProxy proxy;
    proxy.want_auth = "Proxy-Authorization: Basic dXNlcjpwYXNz";   // user:pass
    ASSERT_EQ(0, proxy.start());
    TLSOrigin origin;
    ASSERT_EQ(0, origin.start(new ProxyAuthEchoHandler));

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);
    client->set_proxy(proxy.url("user:pass"));

    // the credentials authenticate the CONNECT, and stop at the proxy
    EXPECT_EQ("none", get_body(client, origin.url("/simple")));
    EXPECT_EQ(1, proxy.connects);
    EXPECT_EQ(0, proxy.denials);
}

TEST(http_client, request_proxy_auth_is_consumed_by_connect) {
    FakeConnectProxy proxy;
    proxy.want_auth = "Proxy-Authorization: Basic ZXhwbGljaXQ=";
    ASSERT_EQ(0, proxy.start());
    TLSOrigin origin;
    ASSERT_EQ(0, origin.start(new ProxyAuthEchoHandler));

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);
    client->set_proxy(proxy.url());

    Client::OperationOnStack<> op(client, Verb::GET, origin.url("/simple"));
    op.req.headers.content_length(0);
    ASSERT_EQ(0, op.req.headers.insert("Proxy-Authorization",
                                       "Basic ZXhwbGljaXQ="));
    auto configured = std::string(op.req.headers.serialized());
    ASSERT_EQ(0, op.call());
    EXPECT_EQ(configured, op.req.headers.serialized());
    std::string body(op.resp.body_size(), '\0');
    if (!body.empty()) {
        ASSERT_EQ((ssize_t)body.size(), op.resp.read(&body[0], body.size()));
    }
    EXPECT_EQ("none", body);
    EXPECT_EQ(1, proxy.connects);
    EXPECT_EQ(0, proxy.denials);
}

TEST(http_client, connect_tunnel_refused) {
    FakeConnectProxy proxy;
    proxy.want_auth = "Proxy-Authorization: Basic dXNlcjpwYXNz";
    ASSERT_EQ(0, proxy.start());
    TLSOrigin origin;
    ASSERT_EQ(0, origin.start(new SimpleHandler));

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);
    client->set_proxy(proxy.url());   // no credentials: every CONNECT gets a 407

    Client::OperationOnStack<> op(client, Verb::GET, origin.url("/simple"));
    op.req.headers.content_length(0);
    op.retry = 1;
    EXPECT_EQ(-1, op.call());
    EXPECT_EQ(0, proxy.connects);
    EXPECT_GT(proxy.denials, 0);
}

// A tunnel is authenticated once, by the CONNECT that opened it, so it may only
// be reused by the credentials that authenticated it -- two users of the same
// proxy must not end up sharing one tunnel.
TEST(http_client, connect_tunnel_distinct_credentials) {
    FakeConnectProxy proxy;   // want_auth unset: any credentials are accepted
    ASSERT_EQ(0, proxy.start());
    TLSOrigin origin;
    ASSERT_EQ(0, origin.start(new SimpleHandler));

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);

    auto target = origin.url("/simple");
    for (auto user_passwd : {"alice:pw1", "bob:pw2"}) {
        Client::OperationOnStack<> op(client, Verb::GET, target);
        op.req.headers.content_length(0);
        op.set_proxy(proxy.url(user_passwd));
        ASSERT_EQ(0, op.call());
        EXPECT_EQ(200, op.resp.status_code());
    }
    // one tunnel each, rather than the second borrowing the first
    EXPECT_EQ(2, proxy.connects);
}

// The authenticator decides what the proxy gets to read, and which part of it
// means identity: only that part keys the tunnel pool. Headers that merely vary
// per request must not multiply tunnels, and two identities must not share one.
TEST(http_client, proxy_authenticator_headers_and_pool_key) {
    FakeConnectProxy proxy;
    ASSERT_EQ(0, proxy.start());
    TLSOrigin origin;
    ASSERT_EQ(0, origin.start(new ProxyAuthEchoHandler));

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);
    client->set_proxy(proxy.url());

    estring tenant, trace;
    auto authenticate = [&](const DialTarget& t, ProxyAuth& pa) -> int {
        EXPECT_EQ(origin.authority(), estring().appends(t.host, ":", t.port));
        pa.headers.insert("X-Tenant", tenant);
        pa.headers.insert("X-Trace", trace);   // per-request noise, not an identity...
        pa.pool_key = tenant;                  // ...so only the tenant keys the pool
        return 0;
    };
    client->set_proxy_authenticator(authenticate);

    auto target = origin.url("/simple");
    tenant = "alice";
    trace = "t1";
    // the origin echoes which proxy headers reached it: none may have
    EXPECT_EQ("none", get_body(client, target));
    EXPECT_EQ(1, proxy.connects);
    EXPECT_NE(estring::npos, proxy.last_head.find("X-Tenant: alice"));
    EXPECT_NE(estring::npos, proxy.last_head.find("X-Trace: t1"));

    // a new trace id is no new identity, so the tunnel is reused as it is
    trace = "t2";
    EXPECT_EQ("none", get_body(client, target));
    EXPECT_EQ(1, proxy.connects);
    EXPECT_NE(estring::npos, proxy.last_head.find("X-Trace: t1"));   // still the first CONNECT

    // a new tenant is, and gets a tunnel of its own
    tenant = "bob";
    EXPECT_EQ("none", get_body(client, target));
    EXPECT_EQ(2, proxy.connects);
    EXPECT_NE(estring::npos, proxy.last_head.find("X-Tenant: bob"));
}

// A forwarded request is the one the proxy reads, so it carries the headers meant
// for the proxy. Redirected to a TLS origin, that very operation continues inside
// a CONNECT tunnel, where it is the origin that reads them -- so they must be
// decided per hop, and never be left behind in the caller's request.
TEST(http_client, proxy_headers_do_not_follow_a_redirect_into_a_tunnel) {
    FakeConnectProxy proxy;
    TLSOrigin origin;
    ASSERT_EQ(0, origin.start(new ProxyAuthEchoHandler));
    proxy.redirect_to = origin.url("/simple");
    ASSERT_EQ(0, proxy.start());

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);
    client->set_proxy(proxy.url("user:pass"));

    auto authenticate = [&](const DialTarget&, ProxyAuth& pa) -> int {
        pa.headers.insert("X-Tenant", "alice");
        return 0;
    };
    client->set_proxy_authenticator(authenticate);

    // a plaintext origin is forwarded, and the proxy answers with a redirect to
    // the TLS one, which is reached by tunneling instead
    EXPECT_EQ("none", get_body(client, "http://plaintext.origin/x"));
    EXPECT_EQ(1, proxy.forwards);
    EXPECT_EQ(1, proxy.connects);
    // the proxy did read them on the hop that was its to read
    EXPECT_NE(estring::npos, proxy.last_head.find("X-Tenant: alice"));
    EXPECT_NE(estring::npos, proxy.last_head.find("Proxy-Authorization: Basic"));
}

// And the mirror case: an operation that starts inside a tunnel, where the origin
// is the one reading the headers, and is then redirected to a plaintext origin,
// which is forwarded -- so the proxy reads them again. Deciding by the scheme of
// the first URL leaves this second hop with no credentials at all, and a 407.
TEST(http_client, proxy_headers_come_back_when_a_redirect_leaves_the_tunnel) {
    FakeConnectProxy proxy;
    TLSOrigin origin;
    proxy.serve_forwards = true;
    ASSERT_EQ(0, proxy.start());
    ASSERT_EQ(0, origin.start(new RedirectHandler("http://plaintext.origin/y")));

    auto ctx = new_unverifying_context();
    ASSERT_NE(nullptr, ctx);
    DEFER(delete ctx);
    auto client = new_http_client(nullptr, ctx);
    DEFER(delete client);
    client->set_proxy(proxy.url("user:pass"));

    auto authenticate = [&](const DialTarget&, ProxyAuth& pa) -> int {
        pa.headers.insert("X-Tenant", "alice");
        return 0;
    };
    client->set_proxy_authenticator(authenticate);

    // the TLS origin is tunneled to, and its redirect to a plaintext one is forwarded
    EXPECT_EQ("", get_body(client, origin.url("/simple")));
    EXPECT_EQ(1, proxy.connects);
    EXPECT_EQ(1, proxy.forwards);
    // the forwarded hop is the proxy's to read, so it does carry them
    EXPECT_NE(estring::npos, proxy.last_head.find("X-Tenant: alice"));
    EXPECT_NE(estring::npos, proxy.last_head.find("Proxy-Authorization: Basic"));
}

int main(int argc, char** arg) {
    if (photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_NONE))
        return -1;
    DEFER(photon::fini());
#ifdef __linux__
    if (et_poller_init() < 0) {
        LOG_ERROR("et_poller_init failed");
        exit(EAGAIN);
    }
    DEFER(et_poller_fini());
#endif
    set_log_output_level(ALOG_DEBUG);
    ::testing::InitGoogleTest(&argc, arg);
    return RUN_ALL_TESTS();
}
