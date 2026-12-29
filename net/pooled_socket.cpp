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

#include "socket.h"
#include <netinet/tcp.h>
#include <algorithm>
#include <vector>
#include <unordered_set>
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/string_view.h>
#include <photon/io/fd-events.h>
#include <photon/thread/thread11.h>
#include <photon/thread/timer.h>
#include <photon/net/basic_socket.h>
#include <photon/net/utils.h>
#include "base_socket.h"

namespace photon {
namespace net {

class TCPSocketPool;
struct StreamListHead;

class PooledTCPSocketStream : public ForwardSocketStream {
public:
    TCPSocketPool* pool;
    StreamListHead* head;
    bool drop = false;

    PooledTCPSocketStream(ISocketStream* stream, TCPSocketPool* pool, StreamListHead* head)
            : ForwardSocketStream(stream, false), pool(pool), head(head) { }
    // release socket back to pool when dtor
    ~PooledTCPSocketStream() override;
    // forwarding all actions
    int shutdown(ShutdownHow how) override {
        drop = true;
        return m_underlay->shutdown(how);
    }

#define FORWARD_SOCK_ACT(pred, action, count) \
    if (count == 0) return 0;                 \
    auto ret = m_underlay->action;            \
    drop = std::pred<ssize_t>()(ret, 0);      \
    return ret

    int close() override {
        drop = true;
        m_underlay->close();
        return 0;
    }
    ssize_t read(void* buf, size_t count) override {
        FORWARD_SOCK_ACT(less_equal, read(buf, count), count);
    }
    ssize_t write(const void* buf, size_t count) override {
        FORWARD_SOCK_ACT(less, write(buf, count), count);
    }
    ssize_t readv(const struct iovec* iov, int iovcnt) override {
        FORWARD_SOCK_ACT(less_equal, readv(iov, iovcnt),
                         iovector_view((struct iovec*)iov, iovcnt).sum());
    }
    ssize_t readv_mutable(struct iovec* iov, int iovcnt) override {
        FORWARD_SOCK_ACT(less_equal, readv_mutable(iov, iovcnt),
                         iovector_view((struct iovec*)iov, iovcnt).sum());
    }
    ssize_t writev(const struct iovec* iov, int iovcnt) override {
        FORWARD_SOCK_ACT(less, writev(iov, iovcnt),
                         iovector_view((struct iovec*)iov, iovcnt).sum());
    }
    ssize_t writev_mutable(struct iovec* iov, int iovcnt) override {
        FORWARD_SOCK_ACT(less, writev_mutable(iov, iovcnt),
                         iovector_view((struct iovec*)iov, iovcnt).sum());
    }
    ssize_t recv(void* buf, size_t count, int flags = 0) override {
        FORWARD_SOCK_ACT(less_equal, recv(buf, count, flags), count);
    }
    ssize_t recv(const struct iovec* iov, int iovcnt, int flags = 0) override {
        // TLS reads only the first iovec, so summing the remaining lengths on each recv is quadratic.
        auto has_data = std::any_of(iov, iov + iovcnt,
            [](const iovec& v) { return v.iov_len != 0; });
        FORWARD_SOCK_ACT(less_equal, recv(iov, iovcnt, flags), has_data);
    }
    ssize_t send(const void* buf, size_t count, int flags = 0) override {
        FORWARD_SOCK_ACT(less, send(buf, count, flags), count);
    }
    ssize_t send(const struct iovec* iov, int iovcnt, int flags = 0) override {
        FORWARD_SOCK_ACT(less, send(iov, iovcnt, flags),
                         iovector_view((struct iovec*)iov, iovcnt).sum());
    }
    ssize_t sendfile(int in_fd, off_t offset, size_t count) override {
        FORWARD_SOCK_ACT(less, sendfile(in_fd, offset, count), count);
    }

#undef FORWARD_SOCK_ACT
};

struct StreamListNode : public intrusive_list_node<StreamListNode> {
    std::unique_ptr<ISocketStream> stream;
    StreamListHead* head;
    Timeout timeout;
    StreamListNode(ISocketStream* stream, StreamListHead* head, uint64_t TTL_us) :
        stream(stream), head(head), timeout(TTL_us) { }
};

struct StreamListHead : public StreamListNode {
    StreamListHead* _key_next = this;
    // References from idle/checked-out streams, connectors and collector pins.
    uint32_t _refcnt = 0;
    uint16_t _key_len;
    char _key[0];

    StreamListHead(std::string_view k) : StreamListNode(0, 0, 0) {
        assert(k.size() < UINT16_MAX);
        memcpy(_key, k.data(), k.size());
        _key[_key_len = k.size()] = '\0';
    }
    std::string_view key() const { return {_key, _key_len}; }
    static StreamListHead* create(std::string_view key) {
        auto buf = malloc(sizeof(StreamListHead) + key.size() + 1);
        return new (buf) StreamListHead(key);
    }
    void destroy() {
        this->~StreamListHead();
        free(this);
    }
};

struct StreamList : intrusive_list<StreamListNode> {
    StreamList(const StreamList&) = delete;
    StreamList(StreamList&& rhs) {
        node = rhs.node;
        rhs.node = nullptr;
    }
    StreamList(std::string_view key)  {
        auto head = StreamListHead::create(key);
        push_back(head);
    }
    ~StreamList() {
        auto h = head();
        assert(h);
        if (!h->single()) {
            auto ptr = h->remove_from_list();
            intrusive_list<StreamListNode> list(ptr);
            h->_refcnt -= list.delete_all();
        }
        if (h->_refcnt)
            LOG_ERROR("there are still ` living socket stream(s) outside the pool!", h->_refcnt);
        h->destroy();
        node = nullptr;
    }
    StreamListHead* head() const {
        return (StreamListHead*)node;
    }
    void operator=(const StreamList&) = delete;
    void operator=(StreamList&& rhs) {
        if (this == &rhs) return;
        if (node) delete_all();
        node = rhs.node;
        rhs.node = nullptr;
    }
};

struct Hash {
    size_t operator()(const StreamList& list) const {
        return std::hash<std::string_view>()(list.head()->key());
    }
};

struct Equal {
    bool operator()(const StreamList& a, const StreamList& b) const {
        return a.head()->key() == b.head()->key();
    }
    bool operator()(const StreamList& a, std::string_view b) const {
        return a.head()->key() == b;
    }
};

class TCPSocketPool : public ISocketPool {
public:
    SocketPoolArgs args;
    std::unordered_set<StreamList, Hash, Equal> sockmap;
    StreamListHead *_key_head = nullptr;
    CascadingEventEngine* ev = new_default_cascading_engine();
    join_handle* collector = thread_enable_join(
        thread_create11(&TCPSocketPool::collect, this));

    TCPSocketPool(const SocketPoolArgs& args) : args(args) {
        // 0 is treated as no expiration
        if (this->args.expiration == 0)
            this->args.expiration = -1ULL;
    }

    ~TCPSocketPool() override {
        auto th = collector;
        collector = nullptr;
        thread_interrupt((thread*)th);
        thread_join(th);
        delete ev;
        if (args.client_ownership)
            delete args.sockclient;
    }

    __attribute__((noinline))
    static void logerr_no_client() {
        LOG_ERROR_RETURN(ENOSYS, , "a socket client must be provided when socket pool was constructed");
    }
    int setsockopt(int level, int option_name, const void* option_value, socklen_t option_len) override {
        if (!args.sockclient) return logerr_no_client(), -1;
        return args.sockclient->setsockopt(level, option_name, option_value, option_len);
    }
    int getsockopt(int level, int option_name, void* option_value, socklen_t* option_len) override {
        if (!args.sockclient) return logerr_no_client(), -1;
        return args.sockclient->getsockopt(level, option_name, option_value, option_len);
    }
    uint64_t timeout() const override {
        if (!args.sockclient) return logerr_no_client(), -1;
        return args.sockclient->timeout();
    }
    void timeout(uint64_t tm) override {
        if (!args.sockclient) return logerr_no_client();
        args.sockclient->timeout(tm);
    }
    Object* get_underlay_object(uint64_t recursion = 0) override {
        return (recursion == 0) ? args.sockclient :
                                  args.sockclient->get_underlay_object(recursion - 1);
    }

    int add_watch(StreamListNode* node) {
        auto fd = node->stream->get_underlay_fd();
        return fd < 0 ? 0 : ev->add_interest({fd, EVENT_READ, node});
    }

    int rm_watch(StreamListNode* node) {
        auto fd = node->stream->get_underlay_fd();
        if (fd >= 0) ev->rm_interest({fd, EVENT_READ, node});
        return fd;
    }

    ISocketStream* connect(const char* path, size_t count) override {
        LOG_ERROR_RETURN(ENOSYS, nullptr,
                         "Socket pool supports TCP-like socket only");
    }
    ISocketStream* connect(const EndPoint& remote,
                           const EndPoint* local) override {
        std::string_view key{(char*)&remote, sizeof(remote)};
        return connect(key, remote, local);
    }
    ISocketStream* connect(std::string_view key, const EndPoint& remote, const EndPoint* local = nullptr) override {
        return connect(key, [&]() -> ISocketStream* {
            if (!args.sockclient) return logerr_no_client(), nullptr;
            return args.sockclient->connect(remote, local);
        });
    }
    ISocketStream* connect(std::string_view domain_name, uint16_t port, const EndPoint* local = nullptr) override {
        return connect(domain_name, domain_name, port, local);
    }
    ISocketStream* connect(std::string_view key, std::string_view domain_name, uint16_t port, const EndPoint* local = nullptr) override {
        return connect(key, [&]() -> ISocketStream* {
            if (!args.sockclient) return logerr_no_client(), nullptr;
            std::vector<IPAddr> addrs;
            int ret = gethostbyname_nb(domain_name, addrs);
            if (ret < 0 || addrs.empty())
                LOG_ERRNO_RETURN(0, nullptr, "failed to resolve ", VALUE(domain_name));
            EndPoint ep{addrs[rand() % addrs.size()], port};
            return args.sockclient->connect(ep, local);
        });
    }
    ISocketStream* connect(std::string_view key, TempDelegate<ISocketStream*> connector) override {
        if (!collector || !ev)
            LOG_ERROR_RETURN(EBADF, nullptr, "socket pool is unavailable");
        // The collector may not have run yet. Stream destructors can reenter
        // connect(), so drain pending events before looking up the key.
        if (check_fd_state(0) < 0) return nullptr;
        auto ret = sockmap.emplace(key);
        auto head = ret.first->head();
        if (ret.second) { // new entry, prepend to key list
            head->_key_next = _key_head;
            _key_head = head;
        }
        ISocketStream* stream;
        auto node = head->next();
        // Streams past the heartbeat marker are still available for checkout.
        if (node != head && !node->stream) node = node->next();
        if (node == head) {
            head->_refcnt++;
            stream = connector();
            if (!stream) {
                if (--head->_refcnt == 0) {
                    // Connectors may yield and other calls can prepend keys or
                    // pin this head. Unlink only after its final reference drops.
                    ERRNO err;
                    auto link = &_key_head;
                    while (*link != head) link = &(*link)->_key_next;
                    *link = head->_key_next;
                    // Erase by key: a rehash during connector() invalidates
                    // iterators. This builds a temporary key, as emplace() did.
                    sockmap.erase(head->key());
                    errno = err.no;
                }
                return nullptr;
            }
            if (args.enable_tcp_keepalive)
                set_keepalive(stream);
        } else {
            node->remove_from_list();
            rm_watch(node);
            stream = node->stream.release();
            delete node;
        }
        return new PooledTCPSocketStream(stream, this, head);
    }

    void set_keepalive(ISocketStream* stream) {
        stream->setsockopt<int>(SOL_SOCKET, SO_KEEPALIVE, 1);
#ifndef _WIN32
#ifdef __APPLE__
#define TCP_KEEPIDLE  TCP_KEEPALIVE
#define SOL_TCP       IPPROTO_TCP
#endif
        stream->setsockopt<int>(SOL_TCP, TCP_KEEPIDLE, args.tcp_keepalive_time);
        stream->setsockopt<int>(SOL_TCP, TCP_KEEPINTVL, args.tcp_keepalive_intvl);
        stream->setsockopt<int>(SOL_TCP, TCP_KEEPCNT, args.tcp_keepalive_probes);
#else
        struct tcp_keepalive {
            u_long onoff;
            u_long keepalivetime;
            u_long keepaliveinterval;
        } keepalive_params;
        keepalive_params.onoff = 1;
        keepalive_params.keepalivetime = args.tcp_keepalive_time * 1000;
        keepalive_params.keepaliveinterval = args.tcp_keepalive_intvl * 1000;
        DWORD bytes_returned = 0;
        SOCKET s = (SOCKET)(intptr_t)stream->get_underlay_fd();
        WSAIoctl(s, SIO_KEEPALIVE_VALS,
                    &keepalive_params, sizeof(keepalive_params),
                    nullptr, 0, &bytes_returned, nullptr, nullptr);
#endif
    }

    void release(StreamListHead* head, ISocketStream* stream) {
        ERRNO err;
        DEFER(errno = err.no);
        auto node = new StreamListNode(stream, head, args.expiration);
        if (add_watch(node) < 0) {
            assert(head->_refcnt > 0);
            head->_refcnt--;
            delete node;
            return;
        }
        head->insert_before(node);
        assert(head->prev() == node);
    }

    Timeout check_expire_heartbeat() {
        Timeout near_expire(args.expiration);
        for (auto h = _key_head; h; h = h->_key_next) {
            // Stream destructors and heartbeats can yield or reenter connect().
            // Pin the head and always restart expiration from its first node,
            // so a destructor may remove another node without invalidating a
            // retained traversal pointer.
            ++h->_refcnt;
            while (!h->single()) {
                auto ptr = h->next();
                if (now < ptr->timeout.expiration()) {
                    near_expire = std::min(near_expire, ptr->timeout);
                    break;
                }
                ptr->remove_from_list();
                rm_watch(ptr);
                assert(h->_refcnt > 1); // the node and the pin
                h->_refcnt--;
                delete ptr;
            }
            if (args.heartbeater) {
                // Mark the first successful return so we never revisit it,
                // even if a callback borrows or drops the remaining streams.
                StreamListNode marker(nullptr, h, 0);
                DEFER(marker.remove_from_list());
                // Bound the round even if callbacks keep failing and adding streams.
                uint32_t budget = 0;
                for (auto p = h->next(); p != h; p = p->next()) ++budget;
                while (budget-- && !h->single()) {
                    // A callback can return a readable stream to this list.
                    if (check_fd_state(0) < 0) break;
                    auto ptr = h->next();
                    if (ptr == h || ptr == &marker) break;
                    ptr->remove_from_list();
                    rm_watch(ptr);
                    near_expire = std::min(near_expire, ptr->timeout);
                    if (args.heartbeater(ptr->stream.get()) == 0 && add_watch(ptr) == 0) {
                        if (marker.single()) h->insert_before(&marker);
                        h->insert_before(ptr);
                        continue;
                    }
                    assert(h->_refcnt > 1); // the node and the pin
                    h->_refcnt--;
                    delete ptr;
                }
            }
            --h->_refcnt;
        }
        // Erase empty entries, unlinking from key list as we go
        auto *prev_next = &_key_head;
        for (auto h = _key_head; h; ) {
            if (h->_refcnt) {
                prev_next = &h->_key_next;
                h = h->_key_next;
            } else {
                auto next = h->_key_next;
                *prev_next = next;
                sockmap.erase(h->key()); // frees h via StreamList destructor
                h = next;
            }
        }
        assert(near_expire.expiration() > now);
        return near_expire;
    }

    int check_fd_state(Timeout timeout) {
    again:
        StreamListNode* nodes[16];
        auto ret = ev->wait_for_events((void**)nodes, LEN(nodes), timeout);
        if (ret <= 0) return ret;
        // Unlink the entire batch before any stream destructor can reenter.
        for (int i = 0; i < ret; i++) {
            assert(!nodes[i]->single());
            assert(nodes[i] != nodes[i]->head);
            assert(nodes[i]->head->_refcnt > 0);
            nodes[i]->head->_refcnt--;
            nodes[i]->remove_from_list();
            rm_watch(nodes[i]);
        }
        for (int i = 0; i < ret; i++) delete nodes[i];
        // A short batch can still leave events pending.
        timeout = Timeout(0);
        goto again;
    }

    void collect() {
        auto interval = std::min(args.heartbeat_interval,
                                 args.expiration);
        Timeout timeout(interval);
        while (collector && ev) {
            check_fd_state(timeout);
            auto next = check_expire_heartbeat();
            timeout.timeout(interval);
            if (timeout > next)
                timeout = next;
        }
    }
};

inline PooledTCPSocketStream::~PooledTCPSocketStream() {
    if (drop) {
        delete m_underlay;
        head->_refcnt--;
    } else {
        pool->release(head, m_underlay);
    }
}

extern "C" ISocketPool* new_tcp_socket_pool(const SocketPoolArgs& args) {
    return new TCPSocketPool(args);
}

}
}
