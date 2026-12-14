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
#include "body.h"
#include <photon/common/alog.h>
#include <photon/common/alog-stdstring.h>
#include <photon/common/iovector.h>
#include <photon/common/string_view.h>
#include <photon/fs/filesystem.h>
#include <photon/net/socket.h>
#include <photon/common/estring.h>
#include <photon/common/stream.h>
#include <algorithm>
#include <limits>
#include <tuple>
#include <unistd.h>
#include <utility>

namespace photon {
namespace net {
namespace http {

static constexpr size_t SKIP_LIMIT = 4 * 1024;
static constexpr size_t LINE_BUFFER_SIZE = 4 * 1024;

class ROStream: public IStream {
public:
    virtual int close() override {
        return 0;
    }
    UNIMPLEMENTED(ssize_t write(const void *buf, size_t count) override);
    UNIMPLEMENTED(ssize_t writev(const struct iovec *iov, int iovcnt) override);
};

class WOStream: public IStream {
public:
    virtual int close() override {
        return 0;
    }
    UNIMPLEMENTED(ssize_t read(void *buf, size_t count) override);
    UNIMPLEMENTED(ssize_t readv(const struct iovec *iov, int iovcnt) override);
};

class BodyReadStream : public ROStream {
public:
    BodyReadStream(net::ISocketStream *stream, std::string_view body,
                   size_t body_remain) : m_stream(stream),
                   m_partial_body_buf((char*)body.data()),
                   m_partial_body_remain(body.size()),
                   m_body_remain(body_remain) {
        if (body_remain == SIZE_MAX) {
            // Close-delimited mode: read until peer closes the connection.
            // Do not use m_body_remain as a counter; m_close_delim drives the
            // logic in read()/close() instead.
            m_close_delim = true;
        }
    }
    ~BodyReadStream() {
    }
    virtual int close() override {
        if (m_read_error) return -1;
        if (m_close_delim) return 0;
        auto stream_remain = m_body_remain - m_partial_body_remain;
        if (stream_remain > SKIP_LIMIT) return -1;
        if (stream_remain && !m_stream->skip_read(stream_remain)) return -1;
        return 0;
    }

    virtual ssize_t read(void *buf, size_t count) override {
        if (m_read_error) {
            errno = m_read_error;
            return -1;
        }
        ssize_t ret = 0;
        if (!m_close_delim && count > m_body_remain) count = m_body_remain;
        auto read_from_remain = std::min(count, m_partial_body_remain);
        if (read_from_remain > 0) {
            memcpy(buf, m_partial_body_buf, read_from_remain);
            buf = (char*)buf + read_from_remain;
            count -= read_from_remain;
            if (!m_close_delim) m_body_remain -= read_from_remain;
            m_partial_body_remain -= read_from_remain;
            m_partial_body_buf += read_from_remain;
            ret += read_from_remain;
        }
        if (count > 0) {
            auto r = m_stream->read(buf, count);
            if (r < 0)
                return r;
            if (!m_close_delim) m_body_remain -= r;
            ret += r;
        }
        return ret;
    }

    virtual ssize_t readv(const struct iovec *iov, int iovcnt) override {
        if (iovcnt == 0) return 0;
        if (iovcnt == 1) {
            auto dest = *iov;
            return readv_mutable(&dest, 1);
        }

        SmartCloneIOV<32> ciovec(iov, iovcnt);
        return readv_mutable(ciovec.ptr, iovcnt);
    }

    virtual ssize_t readv_mutable(struct iovec *iov, int iovcnt) override {
        iovector_view dest(iov, iovcnt);
        dest.remove_zero_elements();
        if (dest.empty()) return 0;
        if (m_read_error) {
            errno = m_read_error;
            return -1;
        }
        dest.shrink_to(std::numeric_limits<ssize_t>::max());

        ssize_t received = 0;
        // Scatter the body bytes buffered with the header before reading from the socket.
        if (m_partial_body_remain > 0) {
            auto count = std::min(m_partial_body_remain, m_body_remain);
            received = dest.memcpy_from(m_partial_body_buf, count);
            dest.extract_front(received);
            m_partial_body_buf += received;
            m_partial_body_remain -= received;
            if (!m_close_delim) m_body_remain -= received;
        }
        auto remaining = m_body_remain;
        auto ret = read_payload_iov(dest, remaining);
        if (!m_close_delim) m_body_remain = remaining;
        return ret < 0 ? ret : received + ret;
    }

protected:
    ssize_t read_payload_iov(iovector_view &dest, size_t &remaining) {
        static const int max_read_iov = [] {
            const auto saved_errno = errno;
            const auto limit = ::sysconf(_SC_IOV_MAX);
            errno = saved_errno;
            if (limit > 0)
                return static_cast<int>(std::min<long>(limit, std::numeric_limits<int>::max()));
            return 16;  // POSIX minimum IOV_MAX.
        }();
        // Bound each receive to the current body or chunk. Restore the last
        // iovec before advancing dest so its unused tail can be reused.
        auto payload = dest;
        auto excess = payload.shrink_less_than(remaining);
        ssize_t received = 0;
        while (remaining > 0 && !dest.empty()) {
            auto iovcnt = std::min<int>(payload.end() - dest.begin(), max_read_iov);
            payload.back().iov_len -= excess;
            // A stream's readv may hide an error after filling an earlier iovec.
            auto ret = iovcnt == 1 ? m_stream->read(dest.front().iov_base, dest.front().iov_len)
                                   : m_stream->recv(dest.iov, iovcnt);
            payload.back().iov_len += excess;
            if (ret < 0) {
                // A failed read can consume bytes without reporting them.
                m_read_error = errno ? errno : EIO;
                if (errno == 0)
                    LOG_ERROR_RETURN(m_read_error, -1, "HTTP body read failed without errno");
                return -1;
            }
            // Keep reading after a short read so the connection pool sees EOF.
            if (ret == 0) break;
            dest.extract_front(ret);
            remaining -= ret;
            received += ret;
        }
        return received;
    }

    net::ISocketStream *m_stream;
    char* m_partial_body_buf;
    size_t m_partial_body_remain, m_body_remain;
    bool m_close_delim = false;
    int m_read_error = 0;
};

class ChunkedBodyReadStream : public BodyReadStream {
public:
    ChunkedBodyReadStream(net::ISocketStream *stream, std::string_view body) :
                   BodyReadStream(stream, body, 0) {
        m_line_size = body.size();
        m_get_line_buf = (char*)body.data();
    }

    virtual ssize_t readv_mutable(struct iovec *iov, int iovcnt) override {
        iovector_view dest(iov, iovcnt);
        dest.remove_zero_elements();
        if (dest.empty()) return 0;
        if (m_read_error) {
            errno = m_read_error;
            return -1;
        }
        dest.shrink_to(std::numeric_limits<ssize_t>::max());
        if (dest.iovcnt == 1) return read(dest.front().iov_base, dest.front().iov_len);

        ssize_t received = 0;
        while (!dest.empty() && !m_finish) {
            while (!dest.empty() && m_cursor < m_line_size && !m_finish) {
                auto buf = dest.front().iov_base;
                auto count = dest.front().iov_len;
                auto copied = read_from_line_buf(buf, count);
                if (copied == 0) break;
                dest.extract_front(copied);
                received += copied;
            }
            if (m_finish) break;
            if (m_chunked_remain > 0) {
                auto ret = read_payload_iov(dest, m_chunked_remain);
                if (ret < 0) return ret;
                received += ret;
                if (m_chunked_remain > 0) break;
            }
            // Consume the next size or the terminator even when dest is full.
            auto ret = get_new_chunk();
            if (ret < 0) return ret;
        }
        return received;
    }

    int close() override {
        if (!m_finish) return -1;
        return 0;
    }
    bool pos_next_chunk(int pos) {
        estring_view line(m_get_line_buf + pos, m_line_size - pos);
        auto p = line.find("\r\n");
        if (p == std::string_view::npos) return false;
        // Quote from rfc2616#section-3.6.1: The chunk-size field is a string of hex digits
        // indicating the size of the chunk.
        m_chunked_remain = line.substr(0, p).hex_to_uint64();
        m_cursor += p + 2;
        if (m_chunked_remain != 0 || p == 0) {
            return true;
        }
        m_finish = true;
        auto body_remain = pos + p + 4 - m_line_size;
        if (body_remain > 2) {
            close();
            return true;
        }
        if (body_remain > 0) {
            char tmp_buf[4];
            auto ret = m_stream->read(tmp_buf, body_remain);
            if (ret != (ssize_t)body_remain) m_stream->close();
        }
        return true;
    }
    ssize_t read_from_line_buf(void* &buf, size_t &count) {
        //read from line_buf
        ssize_t ret = 0;
        while (count > 0 && m_cursor < m_line_size && !m_finish) {
            //read chunk
            auto read_from_line = std::min(count,
                                           std::min(m_chunked_remain, m_line_size - m_cursor));
            memcpy(buf, m_get_line_buf + m_cursor, read_from_line);
            m_cursor += read_from_line;
            buf = (char*)buf + read_from_line;
            ret += read_from_line;
            count -= read_from_line;
            m_chunked_remain -= read_from_line;
            // get chunk size
            if (m_chunked_remain == 0 && !pos_next_chunk(m_cursor)) {
                memmove(m_get_line_buf,
                        m_get_line_buf + m_cursor, m_line_size - m_cursor);
                m_line_size -= m_cursor;
                m_cursor = 0;
                return ret;
            }
            if (m_cursor == m_line_size) m_cursor = m_line_size = 0;
        }
        return ret;
    }
    ssize_t read_from_stream(void* &buf, size_t &count) {
        LOG_DEBUG("read from stream count ", count);
        auto read_from_chunked_cnt = std::min(count, m_chunked_remain);
        auto r = m_stream->read(buf, read_from_chunked_cnt);
        if (r < 0) return r;
        buf = (char*)buf + r;
        m_chunked_remain -= r;
        count -= r;
        return r;
    }
    int get_new_chunk() {
        if (m_cursor < m_line_size) {
            if (pos_next_chunk(m_cursor))
                return 0;
            else {
                memmove(m_get_line_buf,
                        m_get_line_buf + m_cursor, m_line_size - m_cursor);
                m_line_size -= m_cursor;
                m_cursor = 0;
            }
        } else if (m_cursor == m_line_size) {   // reset
            m_cursor = m_line_size = 0;
        }

        bool get_line_finish = false;
        while (!get_line_finish && !m_finish) {
            assert(m_line_size != LINE_BUFFER_SIZE);
            auto r = m_stream->recv(m_get_line_buf + m_line_size,
                                    LINE_BUFFER_SIZE - m_line_size);
            if (r < 0) return r;
            if (r == 0) {
                LOG_ERROR_RETURN(0, -1, "Peer closed");
            }
            m_line_size += r;
            if (m_line_size <= 2) continue; // too small
            get_line_finish = pos_next_chunk(0);
        }
        return 0;
    }
    virtual ssize_t read(void *buf, size_t count) override {
        if (m_read_error) {
            errno = m_read_error;
            return -1;
        }
        ssize_t ret = 0;
        while (count > 0 && !m_finish) {
            ret += read_from_line_buf(buf, count);
            //read remain from stream
            if (m_chunked_remain > 0 && count > 0) {
                auto r = read_from_stream(buf, count);
                if (r < 0) return r;
                ret += r;
                if (m_chunked_remain > 0 && r == 0) break;
            }
            // get new chunk header
            if (m_chunked_remain == 0) {
                auto r = get_new_chunk();
                if (r < 0) return r;
            }
        }
        return ret;
    }

protected:
    char *m_get_line_buf;
    size_t m_chunked_remain = 0, m_line_size = 0, m_cursor = 0;
    bool m_finish = false;
};


class BodyWriteStream: public WOStream {
public:
    BodyWriteStream(net::ISocketStream *stream, size_t size): m_stream(stream), m_size(size) {
    }

    virtual ssize_t write(const void *buf, size_t count) override {
        if (m_cnt + count > m_size) LOG_WARN("data size overflow");
        ssize_t wc = std::min(count, m_size - m_cnt);
        if (m_stream->write(buf, wc) != wc) return -1;
        m_cnt += wc;
        return wc;
    }

    virtual ssize_t writev(const struct iovec *iov, int iovcnt) override {
        auto count = iovector_view((struct iovec*)iov, iovcnt).sum();
        if (m_cnt + count > m_size) {
            LOG_WARN("data size overflow");
            ssize_t wc = m_size - m_cnt;
            SmartCloneIOV<32> ciovec(iov, iovcnt);
            iovector_view view(ciovec.ptr, iovcnt);
            view.shrink_to(wc);
            if (m_stream->writev(view.iov, view.iovcnt) != wc) return -1;
            m_cnt += wc;
            return wc;
        }
        if (m_stream->writev(iov, iovcnt) != (ssize_t)count) return -1;
        m_cnt += count;
        return count;
    }

    virtual uint64_t timeout() const override {
        return m_stream ? m_stream->timeout() : -1ULL;
    }
    virtual void timeout(uint64_t timeout) override {
        if (m_stream) m_stream->timeout(timeout);
    }

protected:
    net::ISocketStream *m_stream;
    size_t m_size = 0;
    size_t m_cnt = 0;
};

class ChunkedBodyWriteStream: public WOStream {
public:
    ChunkedBodyWriteStream(net::ISocketStream *stream): m_stream(stream) {
    }
    ~ChunkedBodyWriteStream() {
        close();
    }
    virtual int close() override {
        if (m_finish) return 0;
        if (write(nullptr, 0) == 0) {
            m_finish = true;
            return 0;
        }
        return -1;
    }

    virtual ssize_t write(const void *buf, size_t count) override {
        char chunk_size[20];
        auto size = snprintf(chunk_size, sizeof(chunk_size), "%zx\r\n", count);
        if (size <= 0) return -1;
        struct iovec iov[3] = {{chunk_size, (size_t)size}, {(void*)buf, count}, {&chunk_size[size - 2], 2}};
        ssize_t total = size + count + 2;
        if (m_stream->writev(iov, 3) != total) return -1;
        return count;
    }

    virtual ssize_t writev(const struct iovec *iov, int iovcnt) override {
        char chunk_size[20];
        ssize_t count = iovector_view((struct iovec*)iov, iovcnt).sum();
        auto size = snprintf(chunk_size, sizeof(chunk_size), "%zx\r\n", (size_t)count);
        if (m_stream->write(chunk_size, size) != size) return -1;
        if (m_stream->writev(iov, iovcnt) != count) return -1;
        if (m_stream->write(&chunk_size[size - 2], 2) != 2) return -1;
        return count;
    }

    virtual uint64_t timeout() const override {
        return m_stream ? m_stream->timeout() : -1ULL;
    }
    virtual void timeout(uint64_t timeout) override {
        if (m_stream) m_stream->timeout(timeout);
    }

protected:
    net::ISocketStream *m_stream;
    bool m_finish = false;
};


IStream *new_chunked_body_read_stream(net::ISocketStream *stream, std::string_view body) {
    return new ChunkedBodyReadStream(stream, body);
}

IStream *new_body_read_stream(net::ISocketStream *stream, std::string_view body, size_t body_remain) {
    return new BodyReadStream(stream, body, body_remain);
}

IStream *new_body_write_stream(net::ISocketStream *stream, size_t size) {
    return new BodyWriteStream(stream, size);
}

IStream *new_chunked_body_write_stream(net::ISocketStream *stream) {
    return new ChunkedBodyWriteStream(stream);
}

} // namespace http
} // namespace net
} // namespace photon
