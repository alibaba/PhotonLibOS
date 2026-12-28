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

#include "aligned-file.h"

#include <stdlib.h>
#include <fcntl.h>
#include <sys/stat.h>
<<<<<<< HEAD
=======
#if defined(__linux__)
#include <linux/falloc.h>
// Older kernel headers, e.g. the 3.10 uapi in Enterprise Linux 7 build
// images, predate these flags. Their values are part of the fallocate(2)
// ABI, so defining them here keeps the build host's header version out of
// the picture, the same way localfs.cpp and virtual-file.cpp do.
#ifndef FALLOC_FL_COLLAPSE_RANGE
#define FALLOC_FL_COLLAPSE_RANGE 0x08
#endif
#ifndef FALLOC_FL_INSERT_RANGE
#define FALLOC_FL_INSERT_RANGE 0x20
#endif
#endif
#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <photon/common/callback.h>
>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))
#include <photon/common/iovector.h>
#include "filesystem.h"
#include "forwardfs.h"
#include "range-split.h"
#include "range-split-vi.h"
#include <photon/common/utility.h>
#include <photon/common/alog.h>
#include <photon/common/io-alloc.h>

namespace photon {
namespace fs
{
    static constexpr size_t MAX_TMP_IOVEC_SIZE=32;

<<<<<<< HEAD
=======
    // Locks shared by the handles opened from one fs adaptor, keyed by path;
    // hard links and other aliases of the same file get separate locks.
    // A released lock stays cached until it expires, so a reopen reuses it.
    struct AlignedFileLock
    {
        // a partially aligned write rewrites the whole aligned range, so all
        // write-like ops are serialized by range.
        ::RangeLock range_lock;
        // serializes operations that may change the on-disk file size
        photon::mutex resize_mutex;
        // Protected by resize_mutex; -1 means the cached size is unknown.
        off_t size = -1;

        int refresh_size(IFile* file)
        {
            size = -1;
            struct stat st;
            if (file->fstat(&st) < 0)
                LOG_ERRNO_RETURN(0, -1, "failed to query aligned file size");
            if (st.st_size < 0)
                LOG_ERROR_RETURN(EIO, -1, "invalid file size ", VALUE(st.st_size));
            size = st.st_size;
            return 0;
        }

        int ensure_size(IFile* file)
        {
            return size >= 0 ? 0 : refresh_size(file);
        }
    };
    using AlignedFileLockTable = ::ObjectCache<std::string, AlignedFileLock*>;
    using AlignedFileLockBorrow = AlignedFileLockTable::Borrow;

    static constexpr uint64_t ALIGNED_FILE_LOCK_LIFESPAN = 60ULL * 1000 * 1000;

>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))
    class AlignedFileAdaptor : public ForwardFile_Ownership
    {
    public:
        uint32_t m_alignment;
        bool m_align_memory;
        IOAlloc m_allocator;

        AlignedFileAdaptor(IFile *underlay_file, uint32_t alignment, bool align_memory,
                           bool ownership, IOAlloc *allocator)
            : ForwardFile_Ownership(underlay_file, ownership)
        {
            // if no allocator specified, initialized by align_memory
            if (allocator == nullptr) {
                // if align_memory, bind to aligned alloc, else use default
                if (align_memory) {
                    m_allocator = AlignedAlloc(alignment);
                }
            } else {
                m_allocator = *allocator;
            }
            m_alignment = alignment;
            m_align_memory = align_memory;
        }
<<<<<<< HEAD
=======
        ~AlignedFileAdaptor() override
        {
            if (!m_borrow)
                delete m_lock;
        }
        // Snapshot the cached size under both locks, querying only on a cache miss.
        // Release the resize lock for in-file writes; size changes are recorded before unlock.
        class ScopedAlignedFileLock
        {
        public:
            ScopedAlignedFileLock(AlignedFileAdaptor* file, uint64_t offset, uint64_t length)
                : m_owner(file), m_resize_lock(file->m_lock->resize_mutex),
                  m_range_lock(file->m_lock->range_lock, offset, length)
            {
                m_error = file->m_lock->ensure_size(file->m_file);
                if (m_error)
                    return;
                m_size = (uint64_t)file->m_lock->size;
                if (offset <= m_size && length <= m_size - offset)
                    m_resize_lock.unlock();
            }
            ~ScopedAlignedFileLock() = default;
            void update_size(off_t size)
            {
                assert(m_resize_lock.locked());
                m_owner->m_lock->size = size;
            }
            ssize_t record_write(uint64_t offset, ssize_t ret)
            {
                if (m_resize_lock.locked()) {
                    if (ret < 0) {
                        update_size(-1);
                    } else if (ret > 0) {
                        auto size = std::max(m_size, offset + (uint64_t)ret);
                        update_size(size <= (uint64_t)std::numeric_limits<off_t>::max() ? (off_t)size : -1);
                    }
                }
                return ret;
            }
            // 0 on success, or -1 with errno set otherwise
            int error() const { return m_error; }
            // file size sampled under the resize lock, valid if error() == 0
            uint64_t filesize() const { return m_size; }

        private:
            AlignedFileAdaptor* m_owner;
            photon::locker<photon::mutex> m_resize_lock;
            ScopedRangeLock m_range_lock;
            uint64_t m_size = 0;
            int m_error = 0;
        };
>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))
        void* mem_alloc(uint64_t size)
        {
            void* ptr = nullptr;
            m_allocator.allocate(IOAlloc::RangeSize{(int)size, (int)size}, &ptr);
            return ptr;
        }
        virtual ssize_t pread(void *buf, size_t count, off_t offset) override
        {
            if (count == 0) return 0;
            range_split_power2 rs(offset, count, m_alignment);
            if (rs.is_aligned() && (!m_align_memory || rs.is_aligned_ptr(buf)))
                return m_file->pread(buf, count, offset);

            auto ptr = mem_alloc(rs.aligned_length());
            if (!ptr)
                LOG_ERROR_RETURN(0, -1, "Failed to allocate memory");
            DEFER(free(ptr));
            ssize_t ret = m_file->pread(ptr, rs.aligned_length(), rs.aligned_begin_offset());
            if (ret < (ssize_t)(rs.begin_remainder)) {
                LOG_ERRNO_RETURN(0, -1, "failed to aligned [`]->pread(buf=`, count=`, offset=`), ret: ` ( < ` )",
                                 m_file, ptr, rs.aligned_length(), rs.aligned_begin_offset(), ret, rs.begin_remainder + count);
            }
            auto actual_read = ret - rs.begin_remainder;
            if (actual_read > count) actual_read = count;
            memcpy(buf, (char*)ptr + rs.begin_remainder, actual_read);
            return actual_read;
        }
        virtual ssize_t pwrite(const void *buf, size_t count, off_t offset) override
        {
            if (count == 0) return 0;
            range_split_power2 rs(offset, count, m_alignment);
            if (rs.is_aligned() && (!m_align_memory || rs.is_aligned_ptr(buf)))
                return m_file->pwrite(buf, count, offset);

            struct stat stat;
            m_file->fstat(&stat);
            ssize_t filesize = stat.st_size;
            auto suppose_filesize = (offset + (ssize_t)count) > filesize ? offset + count: filesize;
            auto ptr = mem_alloc(rs.aligned_length());
            if (!ptr)
                LOG_ERROR_RETURN(0, -1, "Failed to allocate memory");
            DEFER(free(ptr));

            if (rs.begin_remainder > 0)
            {
                ssize_t off = rs.aligned_begin_offset();
                ssize_t ret = m_file->pread(ptr, m_alignment, off);
                if ((ret < 0) || ((off + ret < filesize) && (ret < (ssize_t)m_alignment)))
                    LOG_ERRNO_RETURN(0, -1, "failed to aligned [`]->pread(ptr=`, count=`, offset=`) and patch the first alignment block", m_file, ptr, m_alignment, off);
                if (ret < (ssize_t)m_alignment) {
                    memset((char*)ptr + ret, 0, m_alignment - ret);
                }
            }

            if (!rs.small_note && rs.end_remainder > 0)
            {
                ssize_t off = rs.aligned_end_offset() - m_alignment; // this should never be negative
                if (filesize - off > (ssize_t)(rs.end_remainder)) {
                    // that means there is still parts of data after the rear end of pwrite block
                    auto ptr_ = (char*)ptr + off - rs.aligned_begin_offset();
                    ssize_t ret = m_file->pread(ptr_, m_alignment, off);
                    if ((ret < 0) ||
                        ((ret + off < filesize) && (ret < (ssize_t)m_alignment))) // cannot fetch all data of file, and cannot fillup aligned block
                        LOG_ERRNO_RETURN(0, -1, "failed to aligned [`]->pread(ptr=`, count=`, offset=`) and patch the last alignment block", m_file, ptr_, m_alignment, off);
                }
            }

            memcpy((char*)ptr + rs.begin_remainder, buf, count);
            auto actual_write = m_file->pwrite(ptr, rs.aligned_length(), rs.aligned_begin_offset());
            auto current_tail = rs.aligned_begin_offset() + actual_write;
            if ((ssize_t)current_tail < offset)
                return -1; // failed to write
            auto count_write = current_tail - offset >= count ? count : current_tail - offset;
            if (suppose_filesize < current_tail) { // that means have written more than needs
                m_file->ftruncate(suppose_filesize);
            }
            return count_write;
        }
        virtual ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override {
            IOVector iovec(iov, iovcnt);
            return this->preadv_mutable(iovec.iovec(), iovec.iovcnt(), offset);
        }
        virtual ssize_t preadv_mutable(struct iovec *iov, int iovcnt, off_t offset) override {
            return this->preadv2_mutable(iov, iovcnt, offset, 0);
        }
        virtual ssize_t preadv2(const struct iovec *iov, int iovcnt, off_t offset, int flags) override {
            IOVector iovec(iov, iovcnt);
            return this->preadv2_mutable(iovec.iovec(), iovec.iovcnt(), offset, flags);
        }

        bool iov_align_check(const iovector_view& view) {
            for (auto p : view) {
                if (((uint64_t)p.iov_base & (m_alignment - 1)) || (p.iov_len & (m_alignment - 1)))
                    return false;
            }
            return true;
        }
        virtual ssize_t preadv2_mutable(struct iovec *iov, int iovcnt, off_t offset, int flags) override {
            iovector_view buf(iov, iovcnt);
            auto count = buf.sum();
            if (count == 0) return 0;
            range_split_power2 rs(offset, count, m_alignment);
            if (rs.is_aligned() && (!m_align_memory || iov_align_check(buf)))
                return m_file->preadv2_mutable(iov, iovcnt, offset, flags);

            IOVector rbuf(m_allocator);
            auto ret = rbuf.push_back(rs.aligned_length());
            if (ret < rs.aligned_length())
                LOG_ERROR_RETURN(0, -1, "Failed to allocate");
            ret = m_file->preadv2(rbuf.iovec(), rbuf.iovcnt(), rs.aligned_begin_offset(), flags);
            if (ret < rs.begin_remainder) {
                LOG_ERRNO_RETURN(0, -1, "failed to aligned [`]->preadv2(iov=`, iovcnt=`, offset=`, flags=`), ret: ` ( < ` )",
                                 m_file, rbuf.iovec(), rbuf.iovcnt(), rs.aligned_begin_offset(), flags, ret, rs.begin_remainder + count);
            }
            auto actual_read = ret - rs.begin_remainder;
            if (actual_read > count) actual_read = count;
            if (rs.end_remainder)
                rbuf.extract_back(m_alignment - rs.end_remainder);
            rbuf.extract_front(rs.begin_remainder);
            rbuf.memcpy_to(&buf, actual_read);
            return actual_read;
        }
        virtual ssize_t pwritev(const struct iovec *iov, int iovcnt, off_t offset) override {
            IOVector iovec(iov, iovcnt);
            return this->pwritev_mutable(iovec.iovec(), iovec.iovcnt(), offset);
        }
        virtual ssize_t pwritev_mutable(struct iovec *iov, int iovcnt, off_t offset) override {
            return this->pwritev2_mutable(iov, iovcnt, offset, 0);
        }
        virtual ssize_t pwritev2(const struct iovec *iov, int iovcnt, off_t offset, int flags) override {
            IOVector iovec(iov, iovcnt);
            return this->pwritev2_mutable(iovec.iovec(), iovec.iovcnt(), offset, flags);
        }
        virtual ssize_t pwritev2_mutable(struct iovec *iov, int iovcnt, off_t offset, int flags) override {
            struct iovec tmpiovec[MAX_TMP_IOVEC_SIZE];
            iovector_view view(tmpiovec, MAX_TMP_IOVEC_SIZE);
            iovector_view buf(iov, iovcnt);
            auto count = buf.sum();
            if (count == 0) return 0;
            range_split_power2 rs(offset, count, m_alignment);
<<<<<<< HEAD
            if (rs.is_aligned() && (!m_align_memory || iov_align_check(buf)))
                return m_file->pwritev2_mutable(iov, iovcnt, offset, flags);
=======
            if (rs.is_aligned() && (!m_align_memory || iov_align_check(buf))) {
                ScopedAlignedFileLock guard(this, (uint64_t)offset, (uint64_t)count);
                if (guard.error())
                    return -1;
                auto ret = m_file->pwritev2_mutable(iov, iovcnt, offset, flags);
                return guard.record_write((uint64_t)offset, ret);
            }
>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))

            struct stat stat;
            m_file->fstat(&stat);
            ssize_t filesize = stat.st_size;
            auto suppose_filesize = (offset + (ssize_t)count) > filesize ? offset + count: filesize;
            IOVector wbuf(m_allocator);
            auto ret = wbuf.push_back(rs.aligned_length());
            if (ret < rs.aligned_length())
                LOG_ERROR_RETURN(0, -1, "Failed to allocate memory");

            if (rs.begin_remainder > 0)
            {
                view.iovcnt = MAX_TMP_IOVEC_SIZE;
                ssize_t ret = wbuf.slice(m_alignment, 0, &view);
                assert(ret == m_alignment);
                ssize_t off = rs.aligned_begin_offset();
                ret = m_file->preadv2(view.iov, view.iovcnt, off, flags);
                if ((ret < 0) || ((off + ret < filesize) && (ret < (ssize_t)m_alignment)))
                    LOG_ERRNO_RETURN(0, -1, "failed to aligned [`]->preadv2(iov=`, iovcnt=`, offset=`, flags=`) and patch the first alignment block",
                                     m_file, view.iov, view.iovcnt, off, flags);
                if (ret < (ssize_t)m_alignment) {
                    view.extract_front(ret);
                    for (auto &p : view) {
                        memset(p.iov_base, 0, p.iov_len);
                    }
                }
            }
            if (!rs.small_note && rs.end_remainder > 0)
            {
                ssize_t off = rs.aligned_end_offset() - m_alignment; // this should never be negative
                if (filesize - off > (ssize_t)(rs.end_remainder)) {
                    // that means there is still parts of data after the rear end of pwrite block
                    view.iovcnt = MAX_TMP_IOVEC_SIZE;
                    ssize_t ret = wbuf.slice(m_alignment, wbuf.sum() - m_alignment, &view);
                    assert(ret == m_alignment);
                    ret = m_file->preadv2(view.iov, view.iovcnt, off, flags);
                    if (ret < 0)
                        LOG_ERRNO_RETURN(0, -1, "failed to aligned [`]->preadv2(ptr=`, count=`, offset=`, flags=`)",
                                         m_file, view.iov, view.iovcnt, off, flags);
                    if ((ret + off < filesize) && (ret < (ssize_t)m_alignment)) // cannot fetch all data of file, and cannot fillup aligned block
                        LOG_ERRNO_RETURN(0, -1, "aligned [`]->preadv2(ptr=`, count=`, offset=`, flags=`) partial read",
                                         m_file, view.iov, view.iovcnt, off, flags);
                }
            }
            view.iovcnt = MAX_TMP_IOVEC_SIZE;
            ret = wbuf.slice(count, rs.begin_remainder, &view);
            assert(ret == count);
            ret = view.memcpy_from(&buf, count);
<<<<<<< HEAD
            assert(ret == count);
            auto actual_write = m_file->pwritev2_mutable(wbuf.iovec(), wbuf.iovcnt(), rs.aligned_begin_offset(), flags);
=======
            assert(ret == (ssize_t)count);
            ret = m_file->pwritev2_mutable(wbuf.iovec(), wbuf.iovcnt(), rs.aligned_begin_offset(), flags);
            auto actual_write = guard.record_write(rs.aligned_begin_offset(), ret);
            if (actual_write < 0)
                LOG_ERRNO_RETURN(0, -1, "failed to pwritev2 [`], count=`, offset=`)",
                                 m_file, rs.aligned_length(), rs.aligned_begin_offset());
>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))
            auto current_tail = rs.aligned_begin_offset() + actual_write;
            if ((ssize_t)current_tail < offset)
                LOG_ERRNO_RETURN(0, -1, "failed to pwritev2");
            if (suppose_filesize < current_tail) { // that means have written more than needs
<<<<<<< HEAD
                m_file->ftruncate(suppose_filesize);
=======
                auto ret = m_file->ftruncate(suppose_filesize);
                guard.update_size(ret < 0 ? -1 : (off_t)suppose_filesize);
                if (ret < 0)
                    LOG_ERRNO_RETURN(0, -1, "failed to shrink [`] back to `", m_file, suppose_filesize);
>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))
                current_tail = suppose_filesize;
            } else { // means pwrite will not extend file

            }
            auto count_write = current_tail - offset;
            if (count_write > count)
                count_write = count;
            return count_write;
<<<<<<< HEAD

=======
        }
        virtual int ftruncate(off_t length) override
        {
            if (length < 0)
                LOG_ERROR_RETURN(EINVAL, -1, "invalid length `", length);
            SCOPED_LOCK(m_lock->resize_mutex);
            if (m_lock->ensure_size(m_file) < 0)
                return -1;
            auto begin = std::min(m_lock->size, length);
            auto end = std::max(m_lock->size, length);
            auto invoke = [&] {
                int ret = m_file->ftruncate(length);
                m_lock->size = ret == 0 ? length : -1;
                if (ret < 0)
                    LOG_ERRNO_RETURN(0, ret, "failed to truncate aligned file to `", length);
                return ret;
            };
            if (begin == end)
                return invoke();
            ScopedRangeLock guard(m_lock->range_lock, (uint64_t)begin, (uint64_t)(end - begin));
            return invoke();
        }
        virtual int fallocate(int mode, off_t offset, off_t len) override
        {
            if (offset < 0 || len <= 0)
                LOG_ERROR_RETURN(EINVAL, -1, "invalid range, offset ` length `", offset, len);
#if defined(__linux__)
            bool keep_size = (mode & FALLOC_FL_KEEP_SIZE) != 0;
            bool shifts = (mode & (FALLOC_FL_COLLAPSE_RANGE | FALLOC_FL_INSERT_RANGE)) != 0;
#else
            bool keep_size = false;
            bool shifts = false;
#endif
            if (keep_size && !shifts) {
                ScopedRangeLock guard(m_lock->range_lock, (uint64_t)offset, (uint64_t)len);
                return m_file->fallocate(mode, offset, len);
            }
            SCOPED_LOCK(m_lock->resize_mutex);
            ScopedRangeLock guard(m_lock->range_lock, (uint64_t)offset, shifts ? -1ULL : (uint64_t)len);
            auto ret = m_file->fallocate(mode, offset, len);
            if (ret < 0) {
                m_lock->size = -1;
                LOG_ERRNO_RETURN(0, ret, "failed to fallocate [`], mode ` offset ` length `", m_file, mode, offset, len);
            }
            // An unknown old size stays unknown until the next size query.
            if (m_lock->size >= 0) {
                uint64_t size = std::max((uint64_t)m_lock->size, (uint64_t)offset + (uint64_t)len);
#if defined(__linux__)
                if (mode & FALLOC_FL_COLLAPSE_RANGE)
                    size = (uint64_t)m_lock->size - (uint64_t)len;
                else if (mode & FALLOC_FL_INSERT_RANGE)
                    size = (uint64_t)m_lock->size + (uint64_t)len;
#endif
                m_lock->size = size <= (uint64_t)std::numeric_limits<off_t>::max() ? (off_t)size : -1;
            }
            return ret;
>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))
        }
    };

    class AlignedFSAdaptor: public ForwardFS_Ownership
    {


    public:
        uint32_t m_alignment;
        bool m_align_memory;
        IOAlloc *m_allocator;
        AlignedFSAdaptor(IFileSystem* underlay_fs, uint32_t alignment, bool align_memory, bool ownership, IOAlloc* allocator):
            ForwardFS_Ownership(underlay_fs, ownership),
            m_alignment(alignment),
            m_align_memory(align_memory),
            m_allocator(allocator)
        {
        }
<<<<<<< HEAD
        virtual IFile* open(const char* path, int flags, mode_t mode) override {
            auto file = m_fs->open(path, flags, mode);
            if (file == nullptr)
                return nullptr;
            return new AlignedFileAdaptor(
                file,
                m_alignment,
                m_align_memory,
                true,
                m_allocator
            );
=======
        ~AlignedFSAdaptor() override
        {
            // a handle must not outlive the fs adaptor, its borrow keeps a raw
            // pointer to this table
            assert(m_lock_table->refs() == 0);
        }
        virtual int truncate(const char* path, off_t length) override
        {
            if (length < 0)
                LOG_ERROR_RETURN(EINVAL, -1, "invalid length `", length);
            int flags = O_WRONLY;
#ifdef O_NONBLOCK
            // Do not wait for a reader if the path names a FIFO.
            flags |= O_NONBLOCK;
#endif
            auto file = open(path, flags);
            if (!file)
                return -1;
            DEFER({
                int saved_errno = errno;
                delete file;
                errno = saved_errno;
            });
            return file->ftruncate(length);
        }
        IFile* open_impl(const char* path, bool truncates, TempDelegate<IFile*> op)
        {
            auto borrow = m_lock_table->borrow(path, [] { return new AlignedFileLock(); });
            if (!borrow)
                LOG_ERROR_RETURN(ENOMEM, nullptr, "failed to acquire the lock for `", path);
            SCOPED_LOCK(borrow->resize_mutex);
            auto invoke = [&]() -> IFile* {
                auto file = op();
                if (file == nullptr) {
                    if (truncates)
                        borrow->size = -1;
                    return nullptr;
                }
                // Refresh on reopen rather than reuse the size cached before close.
                int saved_errno = errno;
                borrow->refresh_size(file);
                errno = saved_errno;
                return new AlignedFileAdaptor(file, m_alignment, m_align_memory,
                                              true, m_allocator, std::move(borrow));
            };
            if (!truncates)
                return invoke();
            ScopedRangeLock guard(borrow->range_lock, 0, -1ULL);
            return invoke();
        }
        virtual IFile* open(const char* path, int flags, mode_t mode) override {
            return open_impl(path, (flags & O_TRUNC) != 0,
                [&] { return m_fs->open(path, flags, mode); });
>>>>>>> 83b4bda (perf(fs): cache aligned file size and unify truncate (#1797) (#1879) (#1885))
        }
        virtual IFile* open(const char* path, int flags) override {
            auto file = m_fs->open(path, flags);
            if (file == nullptr)
                return nullptr;
            return new AlignedFileAdaptor(
                file,
                m_alignment,
                m_align_memory,
                true,
                m_allocator
            );
        }
        virtual IFile* creat(const char* path, mode_t mode) override {
            return open_impl(path, true, [&] { return m_fs->creat(path, mode); });
        }
    };

    IFile* new_aligned_file_adaptor(IFile* file, uint32_t alignment, bool align_memory, bool ownership, IOAlloc* alloc)
    {
        if (file == nullptr)
            LOG_ERROR_RETURN(0, nullptr, "cannot open file");

        if (!is_power_of_2(alignment))
            LOG_ERROR_RETURN(EINVAL, nullptr, "alignment must be 2^n");

        return new AlignedFileAdaptor(file, alignment, align_memory, ownership, alloc);
    }

    IFileSystem* new_aligned_fs_adaptor(IFileSystem* fs, uint32_t alignment, bool align_memory, bool ownership, IOAlloc* alloc)
    {
        if (!is_power_of_2(alignment))
            LOG_ERROR_RETURN(EINVAL, nullptr, "alignment must be 2^n");

        return new AlignedFSAdaptor(fs, alignment, align_memory, ownership, alloc);
    }
}
}
