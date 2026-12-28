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

#include "cache_store.h"

#include <sys/stat.h>
#include "sys/statvfs.h"
#include <sys/uio.h>
#include <unistd.h>

#include <photon/common/alog.h>
#include <photon/common/alog-audit.h>
#include <photon/fs/fiemap.h>
#include <photon/fs/filesystem.h>
#include <photon/common/iovector.h>
#include "cache_pool.h"

// Alpine 3.14's musl 1.2.2 lacks these; they are stable kernel ABI.
#ifndef SEEK_DATA
#define SEEK_DATA 3
#endif
#ifndef SEEK_HOLE
#define SEEK_HOLE 4
#endif

namespace photon {
namespace fs {

const uint64_t kDiskBlockSize = 512; // stat(2)
constexpr int kFieExtentSize = 1000;
const int kBlockSize = 4 * 1024;

FileCacheStore::FileCacheStore(photon::fs::ICachePool* cachePool, IFile* localFile,
  size_t refillUnit, FileIterator iterator)
    : cachePool_(static_cast<FileCachePool*>(cachePool)),
      localFile_(localFile),
      refillUnit_(refillUnit),
      iterator_(iterator),
      fiemapSupported_(cachePool_->fiemapSupported()) {
  if (!fiemapSupported_) {
    rebuildFilledRanges();
  }
}

FileCacheStore::~FileCacheStore() {
  delete localFile_;  //  will close file
  cachePool_->removeOpenFile(iterator_);
}

ICacheStore::try_preadv_result FileCacheStore::try_preadv2(const struct iovec *iov, int iovcnt,
                                                           off_t offset, int flags) {
  auto seq = evict_seq_.load(std::memory_order_acquire);
  auto rst = this->ICacheStore::try_preadv2(iov, iovcnt, offset, flags);
  if (rst.refill_size == 0) {
    std::atomic_thread_fence(std::memory_order_acquire);
    auto seq_end = evict_seq_.load(std::memory_order_relaxed);
    if ((seq & 1) || seq_end != seq) {
      // The truncation may have zeroed the pages preadv was reading: report a miss.
      rst.refill_size = (size_t)-1;
      rst.refill_offset = -1;
    }
  }
  return rst;
}

ssize_t FileCacheStore::do_preadv2(const struct iovec *iov, int iovcnt, off_t offset, int flags) {
  // TODO(suoshi.yf): maybe a new interface for updating lru is better for avoiding
  // multiple cacheStore preadvs but cacheFile preadv only once
  ssize_t ret = 0;
  auto now = photon::now;
  auto prev = last_lru_touch_.load(std::memory_order_relaxed);
  if (!prev || now >= prev + kReadTouchLruIntervalUs) {
    // Only one reader per interval takes the pool lock.
    if (last_lru_touch_.compare_exchange_strong(prev, now)) {
      cachePool_->updateLru(iterator_);
    }
  }
  SCOPE_AUDIT_THRESHOLD(1ULL * 1000, "file:read", AU_FILEOP("", offset, ret));
  ret = localFile_->preadv(iov, iovcnt, offset);
  return ret;
}

ssize_t FileCacheStore::do_pwritev(const struct iovec *iov, int iovcnt, off_t offset)
{
  ssize_t ret;
  iovector_view view((iovec*)iov, iovcnt);
  auto lruEntry = iterator_->second.get();
  if (!lruEntry->truncate_done) {
    // Must not interleave with writes: a concurrent first writer could otherwise
    // truncate the file after another writer has written, discarding that data.
    ScopedRangeLock lock(rangeLock_, 0, -1ULL);
    if (!lruEntry->truncate_done) {
      // actual_size_ may have been lowered below the file size, so this can zero pages.
      EvictSeqGuard mutating(evict_seq_);
      ret = localFile_->ftruncate(actual_size_);
      if (ret) {
        LOG_ERRNO_RETURN(0, -1, "failed to truncate media file: ", VALUE(ret));
      }
      if (!fiemapSupported_) {
        removeFilledRange(actual_size_, static_cast<size_t>(-1));
      }
      lruEntry->truncate_done = true;
    }
  }
  {
    ScopedRangeLock lock(rangeLock_, offset, view.sum());
    SCOPE_AUDIT_THRESHOLD(10ULL * 1000, "file:write", AU_FILEOP("", offset, ret));
    ret = localFile_->pwritev(iov, iovcnt, offset);
    if (ret > 0 && !fiemapSupported_) addFilledRange(offset, ret);
  }
  return ret;
}

ssize_t FileCacheStore::do_pwritev2(const struct iovec *iov, int iovcnt, off_t offset, int flags) {
  if (offset < 0) {
    LOG_ERROR_RETURN(EINVAL, -1, "negative write offset, ", VALUE(offset));
  }
  const auto bytes = iovector_view((iovec*)iov, iovcnt).sum();
  if (!bytes) return 0;
  if (bytes > static_cast<uint64_t>(INT64_MAX - offset)) {
    LOG_ERROR_RETURN(EINVAL, -1, "invalid write range, ", VALUE(offset), VALUE(bytes));
  }

  // Reserve before taking rangeLock_: recycling may truncate this very file.
  const auto need = align_up(offset % kBlockSize + bytes, kBlockSize);
  auto reservation = cachePool_->reserveSpace(need);
  if (!reservation.held()) return -1;

  auto ret = do_pwritev(iov, iovcnt, offset);
  if (ret > 0) {
    cachePool_->updateLru(iterator_);
    cachePool_->updateSpace(iterator_, localFile_, &reservation);
  } else if (ret < 0 && errno == ENOSPC) {
    cachePool_->forceRecycle();
    errno = ENOSPC;
  }
  return ret;
}

std::pair<off_t, size_t> FileCacheStore::queryRefillRange(off_t offset, size_t size) {
  ScopedRangeLock lock(rangeLock_, offset, size);

  if (!fiemapSupported_) {
    return queryRefillRangeByMap(offset, size);
  }

  off_t alignLeft = align_down(offset, kBlockSize);
  off_t alignRight = align_up(offset + size, kBlockSize);
  ReadRequest request{alignLeft, static_cast<size_t>(alignRight - alignLeft)};

  struct fiemap_t<kFieExtentSize> fie(request.offset, request.size);
  fie.fm_mapped_extents = 0;

  if (request.size > 0) { //  fiemap cannot handle size zero.
    auto ok = localFile_->fiemap(&fie);
    if (ok != 0) {
      LOG_ERRNO_RETURN(0, std::make_pair(-1, 0),
                       "media fiemap failed : `, offset : `, size : `",
                       ok, request.offset, request.size);
    }
    if (fie.fm_mapped_extents >= kFieExtentSize) { //TODO: qisheng.ds
                                                   //it's supposed to be solved by
                                                   //get fie extents twice,
                                                   //but just do not concern much
                                                   //about it rightnow.
      LOG_ERROR_RETURN(EINVAL, std::make_pair(-1, 0),
                       "read size is too big : `", request.size);
    }
  }

  uint64_t holeStart = request.offset;
  uint64_t holeEnd = request.offset + request.size;

  for (ssize_t i = (ssize_t)(fie.fm_mapped_extents) - 1; i >= 0; i--) {
    auto& extent = fie.fm_extents[i];
    if (extent.fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_UNWRITTEN)) continue;
      if (extent.fe_logical < holeEnd){
        if (extent.fe_logical_end() >= holeEnd){
          holeEnd = extent.fe_logical;
        } else break;
      }
  }

  for (uint32_t i = 0; i < fie.fm_mapped_extents; i++) {
    auto& extent = fie.fm_extents[i];
    if (extent.fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_UNWRITTEN)) continue;
      if (extent.fe_logical_end() > holeStart){
        if (extent.fe_logical <= holeStart){
          holeStart = extent.fe_logical_end();
        } else break;
      }
  }

  if (holeStart >= holeEnd) return std::make_pair(0, 0);
  // CacheMiss
  auto left = align_down(holeStart, refillUnit_);
  auto right = align_up(holeEnd, refillUnit_);
  return std::make_pair(left, right - left);
}

int FileCacheStore::set_quota(size_t quota) {
  errno = ENOSYS;
  return -1;
}

int FileCacheStore::stat(CacheStat* stat) {
  errno = ENOSYS;
  return -1;
}

int FileCacheStore::evict(off_t offset, size_t count, int flags) {
  int ret;
  // Exclude in-flight fiemap queries and writes on the range from the removal.
  ScopedRangeLock lock(rangeLock_, offset, count);
  EvictSeqGuard evicting(evict_seq_);
  if (static_cast<size_t>(-1) == count) {
    ret = localFile_->ftruncate(offset);
  } else {
    #ifndef FALLOC_FL_KEEP_SIZE
    #define FALLOC_FL_KEEP_SIZE     0x01 /* default is extend size */
    #endif
    #ifndef FALLOC_FL_PUNCH_HOLE
    #define FALLOC_FL_PUNCH_HOLE	0x02 /* de-allocates range */
    #endif
    int mode = FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE;
    ret = localFile_->fallocate(mode, offset, count);
  }

  if (ret == 0 && !fiemapSupported_) {
    removeFilledRange(offset, count);
  }
  return ret;
}

int FileCacheStore::fstat(struct stat *buf) {
  return localFile_->fstat(buf);
}

bool FileCacheStore::cacheIsFull() {
  return cachePool_->isFull();
}

std::pair<off_t, size_t> FileCacheStore::queryRefillRangeByMap(off_t offset, size_t size) {
  std::pair<off_t, off_t> hole;
  {
    SCOPED_LOCK(filledRangesLock_);
    hole = filledRanges_.queryRefillRange(offset, offset + size);
  }
  if (hole.first == 0 && hole.second == 0) return {0, 0};
  auto left = align_down(hole.first, refillUnit_);
  auto right = align_up(hole.second, refillUnit_);
  return {left, right - left};
}

void FileCacheStore::addFilledRange(off_t offset, size_t size) {
  if (size == 0) return;
  SCOPED_LOCK(filledRangesLock_);
  filledRanges_.addRange(offset, offset + size);
}

void FileCacheStore::removeFilledRange(off_t offset, size_t count) {
  SCOPED_LOCK(filledRangesLock_);
  if (count == static_cast<size_t>(-1)) {
    filledRanges_.removeFrom(offset);
  } else {
    filledRanges_.removeRange(offset, offset + count);
  }
}

void FileCacheStore::rebuildFilledRanges() {
  // Note: we only hold filledRangesLock_ around the in-memory map mutations.
  // addFilledRange already takes the lock internally.
  {
    SCOPED_LOCK(filledRangesLock_);
    filledRanges_.clear();
  }
  // Skip rebuild on empty/new files.
  struct stat st = {};
  if (localFile_->fstat(&st) != 0 || st.st_size == 0) return;

  off_t pos = 0;
  while (pos < st.st_size) {
    off_t dataStart = localFile_->lseek(pos, SEEK_DATA);
    if (dataStart < 0) {
      ERRNO e;
      // ENXIO from SEEK_DATA means "no more data past pos".
      if (e.no != ENXIO) {
        LOG_ERRNO_RETURN(0, void(), "SEEK_DATA failed during range rebuild.");
      }
      break;
    }
    off_t holeStart = localFile_->lseek(dataStart, SEEK_HOLE);
    if (holeStart < 0) {
      LOG_ERRNO_RETURN(0, void(), "SEEK_HOLE failed during range rebuild.");
    }
    addFilledRange(dataStart, holeStart - dataStart);
    pos = holeStart;
  }
}

}
}
