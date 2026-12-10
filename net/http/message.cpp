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

#include "message.h"
#include <photon/common/utility.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/stream.h>
#include <photon/common/timeout.h>
#include <photon/net/socket.h>
#include "headers.h"
#include "url.h"
#include "parser.h"
#include "body.h"

namespace photon {
namespace net {
namespace http {

static ssize_t constexpr MAX_TRANSFER_BYTES = 4 * 1024;
static ssize_t constexpr RESERVED_INDEX_SIZE = 1024;

Message::~Message() {
    if (m_stream_ownership && m_stream) {
        if (m_abandon || (m_body_stream && m_body_stream->close() < 0) ) {
            LOG_DEBUG("close sockstream");
            m_stream->close();
        }
        delete m_stream;
    }

    if (m_buf_ownership)
        free(m_buf);
}

void Message::reset() {
    if (m_stream && m_stream_ownership) {
        delete m_stream;
    }
    headers.reset();
    m_buf_size = 0;
    m_body_stream.reset();
    m_stream = nullptr;
    m_stream_ownership = false;
    reset_status();
}

int Message::receive_header(uint64_t timeout) {
    auto tmo = Timeout(timeout);
    int ret = 0;
    while (1) {
        m_stream->timeout(tmo.timeout());
        ret = receive_bytes(m_stream);
        if (ret < 0) {
            if (m_stream_ownership) m_stream->close();
            return ret;
        }
        if (ret == 1)
            return 1;
        if (ret != 2)
            break;
    }
    return prepare_body_read_stream();
}


int Message::receive_bytes(net::ISocketStream* stream) {
    if (m_buf_capacity - m_buf_size <= MAX_TRANSFER_BYTES + RESERVED_INDEX_SIZE)
        LOG_ERROR_RETURN(ENOBUFS, -1, "no buffer");

    auto rc = stream->recv(m_buf + m_buf_size, MAX_TRANSFER_BYTES);
    if (rc < 0) {
        LOG_ERRNO_RETURN(0, rc, "failed to receive data ", VALUE(rc));
    }
    if (message_status == INIT && rc == 0) {
        return 1;
    }
    auto ret = append_bytes((uint16_t)rc);
    if (ret != 0 && rc == 0)
        LOG_ERROR_RETURN(0, -1, "Peer closed"); // unexpected end of stream
    return ret;
}

int Message::append_bytes(uint16_t size) {
    if (message_status == HEADER_PARSED)
        LOG_ERROR_RETURN(0, -1, "double parse");
    if(m_buf_size + size >= (uint64_t)m_buf_capacity)
        LOG_ERROR_RETURN(0, -1, "no buffer");
    std::string_view sv(m_buf + m_buf_size, size);
    auto income = m_buf + m_buf_size;
    auto left = income - 3;
    if (left < m_buf) left = m_buf;
    m_buf_size += size;
    std::string_view whole(left, m_buf + m_buf_size - left);
    auto pos = whole.find("\r\n\r\n");
    if (pos == whole.npos) return 2;

    pos += 4 - (income - left);
    auto body_begin = sv.begin() + pos - m_buf;
    m_body = {(uint16_t)body_begin, uint16_t(sv.size() - pos)};
    Parser p({m_buf, m_buf_size});

    auto parse_res = parse_start_line(p);
    if (parse_res < 0) {
        return parse_res;
    }

    auto buf_cap = m_buf + m_buf_capacity - p.cur();
    auto buf_size = m_buf + m_buf_size - p.cur();
    LOG_DEBUG("add headers: ", VALUE(buf_cap), VALUE(buf_size));
    if (headers.reset(p.cur(), buf_cap, buf_size) < 0)
        LOG_ERRNO_RETURN(0, -1, "failed to parse headers");

    m_abandon = (headers["Connection"] == "close" ||
                !headers["Trailer"].empty() ||
                ((std::string_view{m_buf, m_buf_size} | m_version) == "1.0" &&
                 headers["Connection"] != "keep-alive"));
    message_status = HEADER_PARSED;
    LOG_DEBUG("header parsed");
    return 0;
}

int Message::send_header(net::ISocketStream* stream) {
    if (stream != nullptr) m_stream = stream; // update stream if needed

    using SV = std::string_view;
    headers.insert("Connection", m_keep_alive ? SV("keep-alive") :
                                                SV("close"));
    if (headers.space_remain() < 2)
        LOG_ERROR_RETURN(ENOBUFS, -1, "no buffer");

    memcpy(m_buf + m_buf_size + headers.size(), "\r\n", 2);
    std::string_view sv = {m_buf, size_t(m_buf_size) + headers.size() + 2};

    ssize_t ret = m_stream->write(sv.data(), sv.size());
    if (ret < (ssize_t)sv.size())
        LOG_ERRNO_RETURN(0, -1, "send header failed ");
    message_status = HEADER_SENT;
    return prepare_body_write_stream();
}

ssize_t Message::read(void *buf, size_t count) {
    if (!m_body_stream)
        LOG_ERROR_RETURN(EIO, -1, "body not readable");
    return m_body_stream->read(buf, count);
}

ssize_t Message::readv(const struct iovec *iov, int iovcnt) {
    if (!m_body_stream)
        LOG_ERROR_RETURN(EIO, -1, "body not readable");
    return m_body_stream->readv(iov, iovcnt);
}

ssize_t Message::readv_mutable(struct iovec *iov, int iovcnt) {
    if (!m_body_stream)
        LOG_ERROR_RETURN(EIO, -1, "body not readable");
    return m_body_stream->readv_mutable(iov, iovcnt);
}

ssize_t Message::write(const void *buf, size_t count) {
    if (message_status < HEADER_SENT && send_header() < 0)
        return -1;
    message_status = BODY_SENT;
    if (!m_body_stream)
        LOG_ERROR_RETURN(EIO, -1, "body not writable");
    return m_body_stream->write(buf, count);
}

ssize_t Message::writev(const struct iovec *iov, int iovcnt) {
    if (message_status < HEADER_SENT && send_header() < 0)
        return -1;
    message_status = BODY_SENT;
    if (!m_body_stream)
        LOG_ERROR_RETURN(EIO, -1, "body not writable");
    return m_body_stream->writev(iov, iovcnt);
}

ssize_t Message::write_stream(IStream *input, size_t size_limit) {
    if (message_status < HEADER_SENT && send_header() < 0)
        return -1;
    message_status = BODY_SENT;
    if (input == nullptr)
        return 0;

    const size_t buf_size = 65536;
    char seg_buf[buf_size + 4096];
    char *aligned_buf = (char*) (((uint64_t)(&seg_buf[0]) + 4095) / 4096 * 4096);
    size_t ret = 0;
    while (ret < size_limit) {
        size_t count = (size_limit-ret < buf_size) ? size_limit-ret : buf_size;
        ssize_t rc = input->read(aligned_buf, count);
        if (rc == 0) break; // end of stream
        if (rc < 0) {
            LOG_ERROR_RETURN(0, -1, "read stream failed");
        }
        ssize_t wc = write(aligned_buf, rc);
        if (wc != rc)
            LOG_ERRNO_RETURN(0, -1, "send body failed", VALUE(wc), VALUE(rc));
        ret += wc;
    }

    return ret;
}

int Message::skip_remain() {
    if (m_body_stream && m_body_stream->close() == 0) {
        if (m_stream_ownership)
            safe_delete(m_stream);
        return 0;
    }
    return -1;
}

int Message::send() {
    if (message_status < HEADER_SENT && send_header() < 0) {
        LOG_ERROR_RETURN(0, -1, "send response header failed");
    }
    m_body_stream.reset();
    return 0;
}

static constexpr size_t LINE_BUFFER_SIZE = 4 * 1024;

int Message::prepare_body_read_stream() {
    if (headers.chunked()) {
        if (headers.space_remain() < LINE_BUFFER_SIZE)
            LOG_ERROR_RETURN(ENOBUFS, -1, "no buffer");
        m_body_stream.reset(new_chunked_body_read_stream(m_stream, partial_body()));
    } else {
        m_body_stream.reset(new_body_read_stream(m_stream, partial_body(), body_size()));
    }
    return 0;
}

int Message::prepare_body_write_stream() {
    if (headers.chunked()) {
        m_body_stream.reset(new_chunked_body_write_stream(m_stream));
    } else {
        m_body_stream.reset(new_body_write_stream(m_stream, body_size()));
    }
    return 0;
}

ssize_t Message::resource_size() const {
    std::string_view ret;
    auto content_range = headers["Content-Range"];
    if (content_range.empty()) {
        ret = headers["Content-Length"];
        if (ret.empty()) return -1;
    } else {
        auto lenstr = content_range.find_first_of('/');
        if (lenstr == std::string_view::npos) return -1;
        ret = content_range.substr(lenstr + 1);
        if (ret.find_first_of('*') != std::string_view::npos) return -1;
    }
    return estring_view(ret).to_uint64();
}

size_t Message::body_size() const {
    if (m_verb == Verb::HEAD) return 0;
    auto it = headers.find("Content-Length");
    if (it != headers.end()) return estring_view(it.second()).to_uint64();
    // or calc from Content-Range
    it = headers.find("Content-Range");
    if (it != headers.end()) {
        size_t start, end;
        if (sscanf(it.second().data(), "bytes %zu-%zu", &start, &end) == 2) {
            return end-start+1;
        }
        if (sscanf(it.second().data(), "bytes */%zu", &end) == 1) {
            return end;
        }
    }
    // No Content-Length and no Content-Range. If the connection will be closed
    // (Connection: close, Trailer, or HTTP/1.0 implicit close) and the response
    // is not chunked, this is RFC 7230 §3.3.3 close-delimited framing: read
    // body until peer closes the connection.
    if (m_abandon && !headers.chunked()) return SIZE_MAX;
    return 0;
}

Verb string_to_verb(std::string_view v) {
    for (auto i = Verb::UNKNOWN; i <= Verb::UNLINK; i = Verb((int)i + 1)) {
        if (verbstr[i] == v) return i;
    }
    return Verb::UNKNOWN;
}

inline size_t full_url_size(const URL& u) {
    return u.target().size() + u.host_port().size() +
           (u.secure() ? sizeof(https_url_scheme) : sizeof(http_url_scheme)) - 1;
}

inline size_t decimal_size(uint16_t value) {
    size_t size = 1;
    while (value >= 10) {
        value /= 10;
        ++size;
    }
    return size;
}

inline size_t authority_size(const URL& u) {
    return u.host().size() + 1 + decimal_size(u.port());
}

inline void append_authority(char*& buf, const URL& u) {
    buf_append(buf, u.host());
    buf_append(buf, ":");
    buf_append(buf, u.port());
}

// A request to a TLS origin through a proxy travels inside a CONNECT tunnel, so
// it is written in origin-form like any direct request; only a plaintext origin
// is reached by handing the proxy an absolute-URI request to forward.
inline bool use_absolute_uri(const URL& u, bool enable_proxy) {
    return enable_proxy && !u.secure();
}

inline size_t request_line_size(Verb verb, const URL& url, bool enable_proxy) {
    auto target_size = verb == Verb::CONNECT ? authority_size(url) :
        (use_absolute_uri(url, enable_proxy) ? full_url_size(url) : url.target().size());
    return verbstr[verb].size() + target_size + sizeof(" HTTP/1.1\r\n");
}

void Request::make_request_line(Verb v, const URL& u, bool enable_proxy) {
    m_secure = u.secure();
    m_port = u.port();
    m_verb = v;
    char* buf = m_buf;
    buf_append(buf, verbstr[v]);
    buf_append(buf, " ");
    uint16_t target_disp = buf - m_buf;
    // CONNECT names its target in authority-form: only the host and the port,
    // neither scheme nor path -- it asks for a tunnel, not for a resource
    if (v == Verb::CONNECT) {
        m_target = {target_disp, authority_size(u)};
        append_authority(buf, u);
        m_path = m_query = {uint16_t(buf - m_buf), 0};
        buf_append(buf, " HTTP/1.1\r\n");
        m_buf_size = buf - m_buf;
        return;
    }
    m_target = {uint16_t(buf - m_buf), u.target().size()};
    if (use_absolute_uri(u, enable_proxy)) {
        m_target = {uint16_t(buf - m_buf), full_url_size(u)};
        buf_append(buf, u.secure() ? https_url_scheme : http_url_scheme);
        buf_append(buf, u.host_port());
    }
    buf_append(buf, u.target());
    uint16_t path_offset = (uint16_t)(u.path().data() - u.target().data()) + target_disp;
    m_path = {path_offset, u.path().size()};
    uint16_t query_offset = (uint16_t)(u.query().data() - u.target().data()) + target_disp;
    m_query = {query_offset, u.query().size()};
    buf_append(buf, " HTTP/1.1\r\n");
    m_buf_size = buf - m_buf;
}

Request::Request(void* buf, uint16_t buf_capacity, Verb v,
                std::string_view url, bool enable_proxy) : Message(buf, buf_capacity) {
    auto ret = reset(v, url, enable_proxy);
    if (ret != 0) assert(false);
}

int Request::reset(Verb v, std::string_view url, bool enable_proxy) {
    URL u(url);
    if (request_line_size(v, u, enable_proxy) > m_buf_capacity)
        LOG_ERROR_RETURN(ENOBUFS, -1, "out of buffer");

    LOG_DEBUG("request reset ", VALUE(u.host()), VALUE(enable_proxy));

    Message::reset();
    make_request_line(v, u, enable_proxy);
    headers.reset(m_buf + m_buf_size, m_buf_capacity - m_buf_size);

    // Host is always the first header. CONNECT uses the exact authority-form
    // target, including the port even when it is the scheme default.
    auto host = v == Verb::CONNECT ? target() : u.host_port();
    if (headers.insert("Host", host) < 0)
        LOG_ERRNO_RETURN(0, -1, "failed to set Host");
    return 0;
}

int Request::redirect(Verb v, estring_view location, bool enable_proxy) {
    estring full_location;
    if (!location.starts_with(http_url_scheme) &&
        !location.starts_with(https_url_scheme)) {
        full_location.appends(secure() ? https_url_scheme : http_url_scheme,
                             host(), location);
        location = full_location;
    }
    StoredURL u(location);
    auto new_request_line_size = request_line_size(v, u, enable_proxy);
    if (new_request_line_size > m_buf_capacity)
        LOG_ERROR_RETURN(ENOBUFS, -1, "out of buffer");

    estring authority;
    std::string_view host = u.host_port();
    if (v == Verb::CONNECT) {
        authority.appends(u.host(), ":", u.port());
        host = authority;
    }

    int delta = (int)new_request_line_size - m_buf_size;
    LOG_DEBUG(VALUE(delta));
    if (headers.reset_host(delta, host) < 0)
        LOG_ERROR_RETURN(0, -1, "failed to move header data");

    m_buf_size = new_request_line_size;
    make_request_line(v, u, enable_proxy);
    return 0;
}

int Request::copy_request_line(const Request& source) {
    if (source.m_buf_size > m_buf_capacity)
        LOG_ERROR_RETURN(ENOBUFS, -1, "request line does not fit outgoing buffer");
    Message::reset();
    memcpy(m_buf, source.m_buf, source.m_buf_size);
    m_buf_size = source.m_buf_size;
    m_verb = source.m_verb;
    m_version = source.m_version;
    m_target = source.m_target;
    m_path = source.m_path;
    m_query = source.m_query;
    m_port = source.m_port;
    m_secure = source.m_secure;
    m_keep_alive = source.m_keep_alive;
    headers.reset(m_buf + m_buf_size, m_buf_capacity - m_buf_size);
    return 0;
}

int Request::parse_request_line(Parser &p) {
    auto verb_str = p.extract_until_char(' ');
    m_verb = string_to_verb(m_buf | verb_str);
    if (verb() == Verb::UNKNOWN)
        LOG_ERROR_RETURN(0, -1, "invalid http method");
    auto target = p.extract_until_char(' ');
    m_target = target;
    p.skip_string("HTTP/");
    m_version = p.extract_until_char('\r');
    if (m_version.size() >= 6)
        LOG_ERROR_RETURN(0, -1, "invalid scheme");
    p.skip_chars('\n');
    return 0;
}

int Response::parse_status_line(Parser &p) {
    p.skip_string("HTTP/");
    m_version = p.extract_until_char(' ');
    if (m_version.size() >= 6)
        LOG_ERROR_RETURN(0, -1, "invalid scheme");
    auto code = p.extract_integer();
    if (code <= 0 || code >= 1000)
        LOG_ERROR_RETURN(0, -1, "invalid status code ", code);
    m_status_code = (uint16_t)code;
    p.skip_chars(' ');
    m_status_message = p.extract_until_char('\r');
    p.skip_chars('\n');
    return 0;
}

int Response::set_result(int code, std::string_view reason) {
    char* buf = m_buf;
    m_status_code = code;
    buf_append(buf, "HTTP/1.1 ");
    buf_append(buf, code);
    buf_append(buf, " ");
    buf_append(buf, reason.size() ? reason : obsolete_reason(code));
    buf_append(buf, "\r\n");
    m_buf_size = buf - m_buf;
    headers.reset(m_buf + m_buf_size, m_buf_capacity - m_buf_size);
    return 0;
}


} // namespace http
} // namespace net
} // namespace photon
