#include <gtest/gtest.h>
#include <photon/common/alog.h>
#include <photon/common/utility.h>
#include <photon/net/socket.h>
#include <photon/photon.h>
#include <photon/thread/thread.h>
#include <photon/thread/thread11.h>
<<<<<<< HEAD
=======
#ifndef _WIN32
#include <poll.h>
#endif
#include <memory>
#include "../../test/gtest.h"
>>>>>>> 657142e ([Backport][0.9 to 0.8] | | fix(net): prevent reuse of pooled TCP connections with unread data (#1829) (#1869) (#1873) (#1883))

void task(photon::net::ISocketClient* client, photon::net::EndPoint ep) {
    photon::net::ISocketStream* st = nullptr;
    for (int i = 0; i < 100; i++) {
        st = client->connect(ep);
        ASSERT_NE(st, nullptr);
        ssize_t ret = 0;
        while (ret != 4) {
            ret = st->write("TEST", 4);
            if (ret < 0) {
                LOG_DEBUG(VALUE(ret), VALUE(errno));
                delete st;
                st = client->connect(ep);
            }
        }
        st->skip_read(4);
        photon::thread_yield();
        delete st;
    }
}

TEST(Socket, pooled) {
    auto server = photon::net::new_tcp_socket_server();
    int conncount = 0;
    server->bind();
    server->listen();
    auto ep = photon::net::EndPoint(photon::net::IPAddr("127.0.0.1"),
                                    server->getsockname().port);
    auto handler = [&](photon::net::ISocketStream* stream) {
        LOG_INFO("Accept new connection `", stream);
        DEFER(LOG_INFO("Done connection `", stream));
        conncount++;
        char buf[4];
        while (stream->read(buf, 4) > 0) stream->write("TEST", 4);
        return 0;
    };
    server->set_handler(handler);
    server->start_loop();
    DEFER(delete server);
    auto client =
        photon::net::new_tcp_socket_pool(photon::net::new_tcp_socket_client(), -1, true);
    DEFER(delete client);
    task(client, ep);
    EXPECT_EQ(1, conncount);
}

#ifndef _WIN32
class CountingClient : public photon::net::ISocketClient {
public:
    int connects = 0;
    explicit CountingClient(photon::net::ISocketClient* client) : client(client) {}
    ~CountingClient() override { delete client; }

    int setsockopt(int level, int option_name, const void* option_value,
                   socklen_t option_len) override {
        return client->setsockopt(level, option_name, option_value, option_len);
    }
    int getsockopt(int level, int option_name, void* option_value,
                   socklen_t* option_len) override {
        return client->getsockopt(level, option_name, option_value, option_len);
    }
    Object* get_underlay_object(uint64_t recursion = 0) override {
        return client->get_underlay_object(recursion);
    }
    uint64_t timeout() const override { return client->timeout(); }
    void timeout(uint64_t tm) override { client->timeout(tm); }
    photon::net::ISocketStream* connect(const photon::net::EndPoint& remote,
                                        const photon::net::EndPoint* local = nullptr) override {
        connects++;
        return client->connect(remote, local);
    }
    photon::net::ISocketStream* connect(const char* path, size_t count = 0) override {
        return client->connect(path, count);
    }

private:
    photon::net::ISocketClient* client;
};

TEST(Socket, pooled_unread_before_checkout) {
    auto server = photon::net::new_tcp_socket_server();
    ASSERT_EQ(0, server->bind_v4localhost());
    ASSERT_EQ(0, server->listen());
    DEFER(delete server);
    auto counting = new CountingClient(photon::net::new_tcp_socket_client());
    auto pool = photon::net::new_tcp_socket_pool(counting, -1, true);
    DEFER(delete pool);
    auto ep = server->getsockname();

    // Wait for the byte without yielding to the collector.
    auto make_readable = [](photon::net::ISocketStream* peer, int fd) {
        ASSERT_EQ(1, peer->write("x", 1));
        pollfd pfd{fd, POLLIN, 0};
        ASSERT_EQ(1, ::poll(&pfd, 1, 1000));
        ASSERT_TRUE(pfd.revents & POLLIN);
    };

    // More than one batch of idle connections, all for the same endpoint.
    constexpr int count = 17;
    std::unique_ptr<photon::net::ISocketStream> streams[count], peers[count];
    int fds[count];
    for (int i = 0; i < count; ++i) {
        streams[i].reset(pool->connect(ep));
        ASSERT_NE(nullptr, streams[i]);
        fds[i] = streams[i]->get_underlay_fd();
        peers[i].reset(server->accept());
        ASSERT_NE(nullptr, peers[i]);
    }
    EXPECT_EQ(count, counting->connects);
    for (auto& stream : streams) stream.reset();
    for (int i = 0; i < count; ++i) make_readable(peers[i].get(), fds[i]);
    std::unique_ptr<photon::net::ISocketStream> next(pool->connect(ep));
    ASSERT_NE(nullptr, next);
    ASSERT_EQ(count + 1, counting->connects);
    {
        // The returned connection must not carry the unread data.
        pollfd pfd{next->get_underlay_fd(), POLLIN, 0};
        EXPECT_EQ(0, ::poll(&pfd, 1, 0));
    }

    // Also cover data already pending when the stream is returned.
    std::unique_ptr<photon::net::ISocketStream> peer(server->accept());
    ASSERT_NE(nullptr, peer);
    make_readable(peer.get(), next->get_underlay_fd());
    next.reset();
    next.reset(pool->connect(ep));
    ASSERT_NE(nullptr, next);
    ASSERT_EQ(count + 2, counting->connects);

    // The peer can half-close while the connection is idle.
    peer.reset(server->accept());
    ASSERT_NE(nullptr, peer);
    pollfd pfd{next->get_underlay_fd(), POLLIN, 0};
    next.reset();
    ASSERT_EQ(0, ::shutdown(peer->get_underlay_fd(), SHUT_WR));
    ASSERT_EQ(1, ::poll(&pfd, 1, 1000));
    ASSERT_TRUE(pfd.revents & (POLLIN | POLLHUP));
    next.reset(pool->connect(ep));
    ASSERT_NE(nullptr, next);
    EXPECT_EQ(count + 3, counting->connects);
}
#endif

TEST(Socket, pooled_multisock) {
    auto server = photon::net::new_tcp_socket_server();
    int conncount = 0;
    server->bind();
    server->listen();
    auto ep = photon::net::EndPoint(photon::net::IPAddr("127.0.0.1"),
                                    server->getsockname().port);
    auto handler = [&](photon::net::ISocketStream* stream) {
        LOG_INFO("Accept new connection `", stream);
        DEFER(LOG_INFO("Done connection `", stream));
        conncount++;
        char buf[4];
        while (stream->read(buf, 4) > 0) stream->write("TEST", 4);
        return 0;
    };
    server->set_handler(handler);
    server->start_loop();
    DEFER(delete server);
    auto client =
        photon::net::new_tcp_socket_pool(photon::net::new_tcp_socket_client(), -1, true);
    DEFER(delete client);
    std::vector<photon::join_handle*> jhs;
    for (int i = 0; i < 5; i++) {
        jhs.emplace_back(photon::thread_enable_join(
            photon::thread_create11(task, client, ep)));
    }
    for (auto j : jhs) {
        photon::thread_join(j);
    }
    EXPECT_EQ(5, conncount);
}

TEST(Socket, pooled_multisock_serverclose) {
    auto server = photon::net::new_tcp_socket_server();
    int conncount = 0;
    server->bind();
    server->listen();
    auto ep = photon::net::EndPoint(photon::net::IPAddr("127.0.0.1"),
                                    server->getsockname().port);
    auto handler = [&](photon::net::ISocketStream* stream) {
        LOG_INFO("Accept new connection `", stream);
        DEFER(LOG_INFO("Done connection `", stream));
        conncount++;
        char buf[4];
        size_t cnt = 0;
        ssize_t ret = 0;
        while ((ret = stream->recv(buf, 4)) > 0) {
            stream->write("TEST", 4);
            if (cnt + ret >= 100) {
                break;
            } else
                cnt += ret;
        }
        return 0;
    };
    server->set_handler(handler);
    server->start_loop();
    DEFER(delete server);
    auto client =
        photon::net::new_tcp_socket_pool(photon::net::new_tcp_socket_client(), -1, true);
    DEFER(delete client);
    std::vector<photon::join_handle*> jhs;
    for (int i = 0; i < 1; i++) {
        jhs.emplace_back(photon::thread_enable_join(
            photon::thread_create11(task, client, ep)));
    }
    for (auto j : jhs) {
        photon::thread_join(j);
    }
    EXPECT_EQ(4, conncount);
}

void stask(photon::net::ISocketClient* client, photon::net::EndPoint ep) {
    photon::net::ISocketStream* st = nullptr;
    st = client->connect(ep);
    ASSERT_NE(st, nullptr);
    ssize_t ret = 0;
    while (ret != 4) {
        ret = st->write("TEST", 4);
        if (ret < 0) {
            LOG_DEBUG(VALUE(ret), VALUE(errno));
            delete st;
            st = client->connect(ep);
        }
    }
    st->skip_read(4);
    photon::thread_yield();
    delete st;
}

TEST(Socket, pooled_expiration) {
    DEFER(photon::thread_usleep(100UL * 1000));
    auto server = photon::net::new_tcp_socket_server();
    int conncount = 0;
    server->bind();
    server->listen();
    auto ep = photon::net::EndPoint(photon::net::IPAddr("127.0.0.1"),
                                    server->getsockname().port);
    auto handler = [&](photon::net::ISocketStream* stream) {
        LOG_INFO("Accept new connection `", stream);
        DEFER(LOG_INFO("Done connection `", stream));
        conncount++;
        char buf[4];
        size_t cnt = 0;
        ssize_t ret = 0;
        while ((ret = stream->recv(buf, 4)) > 0) {
            stream->write("TEST", 4);
            if (cnt + ret >= 100) {
                break;
            } else
                cnt += ret;
        }
        conncount--;
        return 0;
    };
    server->set_handler(handler);
    server->start_loop();
    DEFER(delete server);
    auto client = photon::net::new_tcp_socket_pool(
        photon::net::new_tcp_socket_client(),
        1UL * 1000 * 1000, true);  // release every 1 sec
    DEFER(delete client);
    std::vector<photon::join_handle*> jhs;
    for (int i = 0; i < 4; i++) {
        jhs.emplace_back(photon::thread_enable_join(
            photon::thread_create11(stask, client, ep)));
    }
    for (auto j : jhs) {
        photon::thread_join(j);
    }
    EXPECT_EQ(4, conncount);
    photon::thread_usleep(2100 * 1000);
    EXPECT_LT(conncount, 4);
}

int main(int argc, char** arg) {
    photon::init();
    DEFER(photon::fini());

    ::testing::InitGoogleTest(&argc, arg);

    RUN_ALL_TESTS();
}