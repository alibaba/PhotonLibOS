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

#pragma once

#include <memory>
#include <photon/net/http/dialer.h>
#include <photon/net/http/verb.h>
#include <photon/net/http/message.h>
#include <photon/net/http/url.h>
#include <photon/common/object.h>
#include <photon/common/string_view.h>
#include <photon/common/stream.h>
#include <photon/common/timeout.h>
#include <photon/net/socket.h>
#include <photon/thread/thread.h>
#include <vector>

namespace photon {
namespace net {
namespace http {

class IWebSocketStream;  // Forward declaration for websocket_connect

class ICookieJar : public Object {
public:
    virtual int get_cookies_from_headers(std::string_view host, Message* message) = 0;
    virtual int set_cookies_to_headers(Request* request) = 0;
};

class Client : public Object {
public:
    class Operation;
    Operation* new_operation(Verb v, std::string_view url, uint16_t buf_size = UINT16_MAX) {
        return Operation::create(this, v, url, buf_size);
    }
    Operation* new_operation(uint16_t buf_size = UINT16_MAX) {
        return Operation::create(this, buf_size);
    }
    void destroy_operation(Operation* op) {
        op->destroy();
    }

    class Operation {
    public:
        // Caller headers are not overwritten with common/default fields: each
        // hop uses a separate outgoing buffer and restores configuration after
        // body transmission. Following a redirect rewrites req's request line,
        // target and Host; later calls use that redirected request.
        // Proxy-Authorization here is proxy input, never an origin header.
        // During body_writer, req exposes the actual outgoing message.
        Request req;
        Timeout timeout = {-1ULL};                 // default timeout: unlimited
        uint16_t follow = 8;                      // default follow: 8 at most
        uint16_t retry = 5;                       // default retry: 5 at most
        Response resp;                            // response
        int status_code = -1;                     // status code in response
        bool enable_proxy = false;
        std::string_view uds_path;                // If set, Unix Domain Socket will be used instead of TCP.
                                                  // URL should still be the format of http://localhost/xxx

        IStream* body_stream = nullptr;           // priority: set_body > body_stream > body_writer
        using BodyWriter = Delegate<ssize_t, Request*>;
        BodyWriter body_writer = {};

        static Operation* create(Client* c, Verb v, std::string_view url,
                            uint16_t buf_size = 64 * 1024 - 1) {
            auto ptr = malloc(sizeof(Operation) + buf_size);
            return new (ptr) Operation(c, v, url, buf_size);
        }
        static Operation* create(Client* c, uint16_t buf_size = 64 * 1024 - 1) {
            auto ptr = malloc(sizeof(Operation) + buf_size);
            return new (ptr) Operation(c, buf_size);
        }
        void destroy() {
            this->~Operation();
            free(this);
        }
        void set_enable_proxy(bool enable) {
            enable_proxy = enable;
        }
        // Set per-operation proxy URL, takes precedence over client-level proxy.
        // Automatically enables proxy and rebuilds request line to absolute URI format.
        void set_proxy(std::string_view proxy) {
            proxy_url.from_string(proxy);
            if (!enable_proxy) {
                // redirect() handles scheme+host completion and absolute URI rebuild
                req.redirect(req.verb(), req.target(), true);
                enable_proxy = true;
            }
        }
        const StoredURL* get_proxy() {
            return &proxy_url;
        }
        // Clear per-operation proxy, fall back to client-level proxy.
        // Does not change enable_proxy or request line format.
        void clear_proxy() {
            proxy_url.clear();
        }
        int call() {
            if (!_client) return -1;
            return _client->call(this);
        }
        int call(std::string_view unix_socket_path) {
            if (!_client) return -1;
            uds_path = unix_socket_path;
            return _client->call(this);
        }
        // set body buffer and set content length automatically
        void set_body(const void *buf, size_t size) {
            body_buffer = buf;
            body_buffer_size = size;
            req.headers.content_length(size);
        }
        void set_body(std::string_view buf) {
            set_body(buf.data(), buf.length());
        }


    protected:
        Client* _client;
        StoredURL proxy_url; // Per-operation proxy URL (takes precedence over
                             // client-level proxy)
        const void *body_buffer = nullptr;
        size_t body_buffer_size = 0;

        char _buf[0];
        Operation(Client* c, Verb v, std::string_view url, uint16_t buf_size)
            : req(_buf, buf_size, v, url, c->has_proxy()),
              enable_proxy(c->has_proxy()),
              _client(c) {}
        Operation(Client* c, uint16_t buf_size)
            : req(_buf, buf_size),
              enable_proxy(c->has_proxy()),
              _client(c) {}
        explicit Operation(uint16_t buf_size) : req(_buf, buf_size), _client(nullptr) {}
        Operation() = delete;
        ~Operation() = default;

        friend class ClientImpl;
    };

    template<uint16_t BufferSize = UINT16_MAX>
    class OperationOnStack : public Operation {
        char _buf[BufferSize];
    public:
        OperationOnStack(Client* c, Verb v, std::string_view url):
            Operation(c, v, url, BufferSize) {}
        explicit OperationOnStack(Client* c): Operation(c, BufferSize) {};
        OperationOnStack(): Operation(BufferSize) {}
    };

    virtual int call(Operation* /*IN, OUT*/ op) = 0;
    // get common headers, to manipulate
    virtual Headers* common_headers() = 0;

    void set_proxy(std::string_view proxy);
    // Take over the headers sent to the proxy, and the pooling of the connections
    // they authenticate. Not owned. See ProxyAuthenticator above.
    void set_proxy_authenticator(ProxyAuthenticator authenticator) {
        m_proxy_authenticator = authenticator;
    }
    void set_user_agent(std::string_view user_agent) {
        m_user_agent = std::string(user_agent);
    }
    void set_bind_ips(std::vector<IPAddr> &ips) {
        m_bind_ips = ips;
    }
    StoredURL* get_proxy() {
        return &m_proxy_url;
    }
    void enable_proxy() {
        m_proxy = true;
    }
    void disable_proxy() {
        m_proxy = false;
    }
    bool has_proxy() {
        return m_proxy;
    }
    void timeout(uint64_t timeout) { m_timeout = timeout; }
    void timeout_ms(uint64_t tmo) { timeout(tmo * 1000ULL); }
    void timeout_s(uint64_t tmo) { timeout(tmo * 1000ULL * 1000ULL); }

    // Per-attempt cap in microseconds on connection establishment, further
    // capped by the remaining overall timeout. -1ULL (default) adds no cap;
    // 0 is treated as -1ULL. Does not cover DNS resolution or the origin TLS
    // handshake, which happens on first I/O under the overall timeout.
    void dial_timeout(uint64_t timeout_us) { m_dial_timeout = timeout_us ? timeout_us : -1ULL; }
    void dial_timeout_ms(uint64_t tmo) { dial_timeout(tmo * 1000ULL); }
    void dial_timeout_s(uint64_t tmo) { dial_timeout(tmo * 1000ULL * 1000ULL); }
    uint64_t dial_timeout() const { return m_dial_timeout; }

    // Max idle time in microseconds before a pooled connection is closed.
    // -1ULL (default) keeps idle connections until the peer closes them; 0 is
    // treated as -1ULL. Captured by each vCPU's built-in dialer on its first
    // dial; later changes do not update an existing dialer. No effect on a
    // dialer set by set_dialer().
    void set_connection_idle_expiration(uint64_t timeout_us) { m_connection_idle_expiration = timeout_us; }
    uint64_t connection_idle_expiration() const { return m_connection_idle_expiration; }

    // Inject a dialer to take over connection establishment (and pooling, if
    // any), replacing the built-in per-vCPU pooled dialer. Not owned; must
    // outlive the client, and must be safe for concurrent use across vCPUs.
    void set_dialer(IDialer* dialer) { m_dialer = dialer; }

    // Concurrent calls may use this client from different vCPUs, with a separate
    // Operation per call. Configure before use: setters and mutation through
    // common_headers()/get_proxy() must not race calls, except
    // set_resolver. Built-in dialers capture bind IPs on each vCPU's first dial
    // and later changes do not update an existing dialer. Supplied cookie jars,
    // proxy authenticators and custom dialers must support concurrent access;
    // new_simple_cookie_jar() does not provide cross-vCPU synchronization.
    //
    // Inject a DNS resolver, replacing the process-wide default one that the
    // built-in dialers of this client would otherwise share. It may be replaced
    // while requests are in flight. The resolver must support concurrent calls;
    // a borrowed resolver must outlive the client. Reinstalling the currently
    // configured pointer is a no-op and preserves its original ownership. No
    // effect on a dialer set by set_dialer(). Register an owned vCPU-bound
    // resolver on its creating vCPU: final reclamation is dispatched there, and
    // that vCPU's fini waits for all client/request leases to be released. With
    // no Photon context at registration, an owned resolver must support
    // destruction on any thread. With no Photon context at final release,
    // vCPU-bound reclamation is deferred until its owner's fini.
    void set_resolver(Resolver* resolver, bool ownership = false);

    virtual ISocketStream* native_connect(std::string_view host, uint16_t port,
                                          bool secure = false, uint64_t timeout = -1ULL) = 0;

    /**
     * @brief Connect to a WebSocket server
     * 
     * @param url Full URL for the WebSocket endpoint (e.g., "http://example.com/ws")
     * @param timeout Timeout in microseconds (-1 for infinite)
     * @return Pointer to IWebSocketStream on success, nullptr on failure
     */
    IWebSocketStream* websocket_connect(std::string_view url, uint64_t timeout = -1ULL);

protected:
    StoredURL m_proxy_url;
    std::string m_proxy_auth;
    ProxyAuthenticator m_proxy_authenticator;
    std::string m_user_agent;
    uint64_t m_timeout = -1ULL;
    uint64_t m_dial_timeout = -1ULL;
    uint64_t m_connection_idle_expiration = -1ULL;
    bool m_proxy = false;
    std::vector<IPAddr> m_bind_ips;
    IDialer* m_dialer = nullptr;
    std::shared_ptr<Resolver> m_resolver;
    photon::spinlock m_resolver_lock;
};

// Create an HTTP client. Without cookie_jar, "Set-Cookies" headers are ignored.
// Each client owns its connection pools (created lazily, one per vCPU used),
// which retire with the client or at the respective vCPU's fini. Returned
// responses, native connections and WebSockets keep their pool alive until
// released; use/release them on their creating vCPU before its fini. A borrowed
// tls_ctx must outlive them too. DNS caches are shared by the whole process.
Client* new_http_client(ICookieJar *cookie_jar = nullptr, TLSContext *tls_ctx = nullptr);

ICookieJar* new_simple_cookie_jar();

} // namespace http
} // namespace net
} // namespace photon
